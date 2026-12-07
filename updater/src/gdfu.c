/*
 * The GDFU radio's owner — see gdfu.h for who wants it and why one listener
 * serves two of them.
 */

#include "gdfu.h"
#include "sx1262_gfsk.h"

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(gdfu, LOG_LEVEL_INF);

/* The listener only moves bytes between SPI and a table, but it logs, and on
 * this firmware a LOG_* can reach littlefs (notes/traps.md): sized for that,
 * not for its own frame. */
#define LISTEN_STACK_SIZE 3072
/* How long one listen call blocks. Short, so parking the listener for a
 * session never waits on a full beacon interval. */
#define LISTEN_SLICE_MS   500
/* As wifi_survey.c, not ble_scanner.c's 6 s: a GDFU target beacons only every
 * 5 s, so a watchdog shorter than two intervals could stop the survey between
 * the client's first poll and the first beacon. */
#define SURVEY_IDLE_MS    12000

static K_MUTEX_DEFINE(s_radio);        /* held by whoever is using the SX1262 */
static K_MUTEX_DEFINE(s_table_lock);
static K_SEM_DEFINE(s_wake, 0, 1);     /* listener: something changed */

static struct gdfu_beacon s_table[GDFU_TABLE_MAX];
static size_t s_rows;

static atomic_t s_find_armed;
static atomic_t s_session;             /* a session holds the radio */
static atomic_t s_cancel;
static int64_t  s_survey_until;        /* 0 = no survey */

/* What the listener configured the radio for, so it re-inits only when the
 * operator changed the profile — or after a session left it in another state. */
static uint8_t s_listen_profile;
static int8_t  s_listen_power;
static bool    s_radio_configured;

/* -1 unknown, 0 absent, 1 present */
static int s_present = -1;

uint32_t gdfu_profile_hz(uint8_t profile)
{
	switch (profile) {
	case GDFU_PROFILE_433: return 433175000u;
	case GDFU_PROFILE_868: return 864100000u;
	case GDFU_PROFILE_915: return 915000000u;
	default:               return 0;
	}
}

bool gdfu_radio_present(void)
{
	if (s_present >= 0) {
		return s_present == 1;
	}
	k_mutex_lock(&s_radio, K_FOREVER);
	if (s_present < 0) {
		int rc = sx1262_gfsk_init(gdfu_profile_hz(GDFU_PROFILE_868),
					  GDFU_TX_POWER_MIN);

		s_present = (rc == 0) ? 1 : 0;
		sx1262_gfsk_sleep();
		s_radio_configured = false;
		if (!s_present) {
			LOG_WRN("no SX1262 answered — GDFU is unavailable on "
				"this unit (rc=%d)", rc);
		}
	}
	k_mutex_unlock(&s_radio);
	return s_present == 1;
}

/* ---- Table ------------------------------------------------------------- */

static void table_note(uint32_t id, uint8_t board, uint8_t profile, int8_t rssi)
{
	int64_t now = k_uptime_get();

	k_mutex_lock(&s_table_lock, K_FOREVER);
	struct gdfu_beacon *b = NULL;

	for (size_t i = 0; i < s_rows; i++) {
		if (s_table[i].target_id == id) {
			b = &s_table[i];
			break;
		}
	}
	if (b == NULL) {
		if (s_rows < GDFU_TABLE_MAX) {
			b = &s_table[s_rows++];
		} else {
			/* Full: the stalest row goes, as in the reference
			 * proxy. Insertion order of the rest is kept, because
			 * the client pages through this by offset. */
			size_t old = 0;

			for (size_t i = 1; i < s_rows; i++) {
				if (s_table[i].last_seen < s_table[old].last_seen) {
					old = i;
				}
			}
			memmove(&s_table[old], &s_table[old + 1],
				(s_rows - old - 1) * sizeof(s_table[0]));
			b = &s_table[s_rows - 1];
		}
		memset(b, 0, sizeof(*b));
		b->target_id = id;
		b->best = rssi;
		LOG_INF("heard GDFU target %08X (board %u, %s) at %d dBm", id,
			board, gdfu_board_name(board) ? gdfu_board_name(board) : "?",
			rssi);
	}
	b->board_id  = board;
	b->profile   = profile;
	b->rssi      = rssi;
	if (rssi > b->best) {
		b->best = rssi;
	}
	if (b->count < UINT16_MAX) {
		b->count++;
	}
	b->last_seen = now;
	k_mutex_unlock(&s_table_lock);
}

void gdfu_table_clear(void)
{
	k_mutex_lock(&s_table_lock, K_FOREVER);
	s_rows = 0;
	k_mutex_unlock(&s_table_lock);
}

void gdfu_table_forget(uint32_t target_id)
{
	k_mutex_lock(&s_table_lock, K_FOREVER);
	for (size_t i = 0; i < s_rows; i++) {
		if (s_table[i].target_id == target_id) {
			memmove(&s_table[i], &s_table[i + 1],
				(s_rows - i - 1) * sizeof(s_table[0]));
			s_rows--;
			break;
		}
	}
	k_mutex_unlock(&s_table_lock);
}

size_t gdfu_table_get(struct gdfu_beacon *out, size_t max, size_t off, size_t *total)
{
	size_t n = 0;

	k_mutex_lock(&s_table_lock, K_FOREVER);
	if (total) {
		*total = s_rows;
	}
	for (size_t i = off; i < s_rows && n < max; i++) {
		out[n++] = s_table[i];
	}
	k_mutex_unlock(&s_table_lock);
	return n;
}

/* ---- Listener ---------------------------------------------------------- */

static bool survey_alive(void)
{
	return s_survey_until != 0 && k_uptime_get() < s_survey_until;
}

static bool want_listen(void)
{
	return !atomic_get(&s_session) &&
	       (atomic_get(&s_find_armed) || survey_alive());
}

static void listen_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	static uint8_t buf[GDFU_MAX_FRAME_SIZE];
	static struct gdfu_frame f;
	int faults = 0;

	for (;;) {
		if (!want_listen()) {
			if (s_survey_until != 0 && !survey_alive()) {
				LOG_INF("survey: no client for %d ms — stopping",
					SURVEY_IDLE_MS);
				s_survey_until = 0;
			}
			/* Nobody wants the radio: sleep it, then this thread. */
			if (!atomic_get(&s_session) &&
			    k_mutex_lock(&s_radio, K_NO_WAIT) == 0) {
				if (s_radio_configured) {
					sx1262_gfsk_sleep();
					s_radio_configured = false;
				}
				k_mutex_unlock(&s_radio);
			}
			k_sem_take(&s_wake, K_SECONDS(1));
			continue;
		}

		const struct app_config *cfg = app_config_current();

		k_mutex_lock(&s_radio, K_FOREVER);
		if (atomic_get(&s_session)) {
			k_mutex_unlock(&s_radio);
			continue;
		}
		if (!s_radio_configured || s_listen_profile != cfg->gdfu_profile ||
		    s_listen_power != cfg->gdfu_tx_power) {
			int rc = sx1262_gfsk_init(gdfu_profile_hz(cfg->gdfu_profile),
						  cfg->gdfu_tx_power);
			if (rc) {
				k_mutex_unlock(&s_radio);
				LOG_ERR("cannot start listening (rc=%d)", rc);
				k_sleep(K_SECONDS(2));
				continue;
			}
			s_radio_configured = true;
			s_listen_profile = cfg->gdfu_profile;
			s_listen_power = cfg->gdfu_tx_power;
		}

		int8_t rssi = 0;
		int n = sx1262_gfsk_recv(buf, sizeof(buf), LISTEN_SLICE_MS, &rssi);

		if (n == -EIO) {
			/* The reference proxy reports a receiver going deaf
			 * after long uptime; a full reinit is its cure and
			 * ours. A few in a row, not one, so a single SPI hiccup
			 * does not cost a recalibration. */
			if (++faults >= 3) {
				LOG_WRN("radio fault while listening — reinitialising");
				s_radio_configured = false;
				faults = 0;
			}
		} else {
			faults = 0;
		}
		k_mutex_unlock(&s_radio);

		if (n <= 0) {
			continue;
		}
		if (gdfu_frame_decode(buf, (size_t)n, &f) != GDFU_DECODE_OK ||
		    f.type != GDFU_PKT_BEACON || f.target_id == 0) {
			continue;
		}
		/* An empty payload is an older bootloader: board 0, unknown.
		 * Extra bytes are ignored, as the contract says. */
		table_note(f.target_id, f.length ? f.payload[0] : 0, f.profile, rssi);
	}
}

/* Probe at boot rather than on first use. The first caller is otherwise the
 * scanner's kinds query on the mcumgr thread — and if a session already holds
 * the radio by then, it would wait out the whole transfer for the lock. */
static int gdfu_probe(void)
{
	(void)gdfu_radio_present();
	return 0;
}
SYS_INIT(gdfu_probe, APPLICATION, 95);

K_THREAD_DEFINE(s_listener, LISTEN_STACK_SIZE, listen_thread, NULL, NULL, NULL,
		K_PRIO_PREEMPT(8), 0, 0);

int gdfu_find_arm(const struct app_config *cfg)
{
	ARG_UNUSED(cfg);
	if (!gdfu_radio_present()) {
		return -ENODEV;
	}
	atomic_set(&s_find_armed, 1);
	k_sem_give(&s_wake);
	return 0;
}

void gdfu_find_disarm(void)
{
	atomic_clear(&s_find_armed);
	k_sem_give(&s_wake);
}

int gdfu_survey_start(void)
{
	if (!gdfu_radio_present()) {
		return -ENODEV;
	}
	s_survey_until = k_uptime_get() + SURVEY_IDLE_MS;
	k_sem_give(&s_wake);
	return 0;
}

void gdfu_survey_stop(void)
{
	s_survey_until = 0;
	k_sem_give(&s_wake);
}

bool gdfu_survey_active(void)
{
	return survey_alive();
}

/* ---- Sessions ---------------------------------------------------------- */

int gdfu_session_begin(const struct app_config *cfg)
{
	uint32_t hz = gdfu_profile_hz(cfg->gdfu_profile);

	if (hz == 0) {
		return -EINVAL;
	}
	atomic_set(&s_session, 1);
	/* Wake a listener blocked in recv so it lets go of the lock now rather
	 * than at the end of its slice. */
	sx1262_gfsk_cancel();
	k_mutex_lock(&s_radio, K_FOREVER);

	/* Always a full init, even if the listener had it configured: the
	 * session should start from a known chip state, and 30 ms is nothing
	 * against a transfer. */
	int rc = sx1262_gfsk_init(hz, cfg->gdfu_tx_power);

	s_radio_configured = false;   /* the listener re-inits after us */
	if (rc) {
		k_mutex_unlock(&s_radio);
		atomic_clear(&s_session);
		k_sem_give(&s_wake);
	}
	return rc;
}

void gdfu_session_end(void)
{
	sx1262_gfsk_sleep();
	s_radio_configured = false;
	k_mutex_unlock(&s_radio);
	atomic_clear(&s_session);
	k_sem_give(&s_wake);
}

int gdfu_send(const struct gdfu_frame *f)
{
	uint8_t raw[GDFU_MAX_FRAME_SIZE];
	int n = gdfu_frame_encode(f, raw, sizeof(raw));

	if (n < 0) {
		return -EINVAL;
	}
	/* Longest frame is 226 B + 9 B of PHY overhead at 80 kbit/s: ~24 ms.
	 * 200 ms is a stuck chip, not a slow one. */
	return sx1262_gfsk_send(raw, (size_t)n, 200);
}

int gdfu_exchange(const struct gdfu_frame *f, uint32_t timeout_ms,
		  struct gdfu_frame *reply)
{
	static uint8_t raw[GDFU_MAX_FRAME_SIZE];

	if (atomic_get(&s_cancel)) {
		return -ECANCELED;
	}
	int rc = gdfu_send(f);

	if (rc) {
		return rc == -ETIMEDOUT ? -EIO : rc;
	}

	int64_t until = k_uptime_get() + timeout_ms;

	for (;;) {
		if (atomic_get(&s_cancel)) {
			return -ECANCELED;
		}
		int64_t left = until - k_uptime_get();

		if (left <= 0) {
			return -ETIMEDOUT;
		}
		/* In short slices, not one wait for the whole window: the
		 * driver's cancel flag is cleared at the start of every receive,
		 * so a stop landing *between* two receives would otherwise be
		 * swallowed and cost up to a START window (15 s+). Re-arming RX
		 * every 200 ms costs nothing — a frame in flight completes
		 * within one slice. */
		int n = sx1262_gfsk_recv(raw, sizeof(raw), (uint32_t)MIN(left, 200), NULL);

		if (n == -EAGAIN || n == -ECANCELED) {
			continue;   /* the loop head decides: deadline or stop */
		}
		if (n < 0) {
			return -EIO;
		}
		if (gdfu_frame_decode(raw, (size_t)n, reply) != GDFU_DECODE_OK) {
			continue;
		}
		/* Not noted into the table even when it is another target's
		 * beacon: this receive does not ask for RSSI (one SPI round trip
		 * per frame, mid-transfer), and a row with a made-up signal
		 * would be the strongest one in a later search. */
		if ((reply->type == GDFU_PKT_ACK || reply->type == GDFU_PKT_NACK) &&
		    reply->target_id == f->target_id &&
		    reply->session_id == f->session_id &&
		    reply->sequence == f->sequence) {
			return 0;
		}
		/* A late answer to an earlier frame, or another session's
		 * traffic: not ours, keep listening. */
	}
}

void gdfu_cancel(void)
{
	atomic_set(&s_cancel, 1);
	sx1262_gfsk_cancel();
}

bool gdfu_cancelled(void)
{
	return atomic_get(&s_cancel) != 0;
}

void gdfu_cancel_clear(void)
{
	atomic_clear(&s_cancel);
}
