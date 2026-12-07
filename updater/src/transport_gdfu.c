/*
 * gdfu — Nordic single-bank DFU over GFSK, to a target running the GDFU
 * bootloader. The third transport, and the first that does not use the
 * Bluetooth radio at all.
 *
 * ---- What a session is --------------------------------------------------
 *
 *   START         16-byte dfu_start_packet_t; the target erases every page
 *                 the image will cover *before* it ACKs — up to ~17 s
 *   SET_TX_POWER  raise the target's side of the link for this session
 *   DATA @0       the init packet (.dat), whole, in one frame
 *   DATA @n       image bytes, 192 per frame, stop-and-wait; offsets run on
 *                 from the init packet's length, they do not restart at 0
 *   FINISH        target checks the CRC16 from the init packet, activates,
 *                 ACKs, reboots into the application
 *
 * Everything is stop-and-wait: one frame in flight, the next sent only when
 * the last is ACKed. A lost ACK is retried with the **same sequence and
 * offset** — that is what the target recognises as a duplicate and re-ACKs
 * without writing; a fresh sequence at the same offset would be NACKed 6.
 *
 * ---- What it shares with ble-legacy-dfu ----------------------------------
 *
 * The payload. GDFU carries the same legacy nrfutil package — init packet
 * plus image, device type 0x52 — so one `.zip` can go to a target by either
 * transport, and firmware_zip.c reads it for both. That is also why both
 * declare DFU_PAYLOAD_ZIP: the file does not choose between them, the target
 * the search finds does.
 *
 * And the failure mode that matters most: single bank, no resume. START
 * erases the application, so a session that dies part-way leaves the target
 * in its bootloader with nothing to boot — still beaconing, so the next
 * attempt finds it and starts again from byte zero. Unlike a BLE target it
 * also gives up on its own after 30 s without valid traffic.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/__assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "dfu_transport.h"
#include "dfu_status.h"
#include "firmware_map.h"
#include "firmware_zip.h"
#include "gdfu.h"
#include "gdfu_frame.h"

LOG_MODULE_REGISTER(transport_gdfu, LOG_LEVEL_INF);

/* How often find() looks at the table the listener keeps. */
#define POLL_MS 100

static bool gdfu_available(const struct app_config *cfg)
{
	ARG_UNUSED(cfg);
	/* A XIAO whose Wio-SX1262 is not fitted builds the same image as one
	 * whose module is. Answering false here keeps that board's search
	 * at Bluetooth's full cadence instead of slicing time to a radio that
	 * is not there. */
	return gdfu_radio_present();
}

static int gdfu_arm(const struct app_config *cfg)
{
	gdfu_cancel_clear();
	return gdfu_find_arm(cfg);
}

static void gdfu_disarm(void)
{
	gdfu_find_disarm();
}

/* Is this beacon the one we are looking for? */
static bool wanted(const struct gdfu_beacon *b, const struct app_config *cfg,
		   bool pinned, uint32_t pin_id, int64_t now)
{
	if (now - b->last_seen > GDFU_BEACON_TTL_MS) {
		return false;
	}
	if (b->profile != cfg->gdfu_profile) {
		/* Heard on our frequency but compiled for another profile —
		 * it will NACK our START with 2. Not a target, however close. */
		return false;
	}
	if (pinned) {
		return b->target_id == pin_id;
	}
	if (b->rssi < cfg->min_rssi) {
		return false;
	}
	/*
	 * The mapping is the filter, because a beacon carries no name for
	 * `ble_name` to match — only a target ID and a board ID. Every GDFU
	 * beacon is a target *in its bootloader*, which is the BLE equivalent
	 * of a peer advertising the DFU service; what stops this from flashing
	 * a stranger's node is that some rule has to name its board.
	 *
	 * An empty mapping accepts any: that only happens on an explicit flash
	 * (auto-flash refuses to start without a mapping), where the operator
	 * has already chosen the file and is looking for somewhere to put it.
	 */
	if (!cfg->ble_firmware_mapping[0]) {
		return true;
	}
	char name[DFU_TARGET_NAME_MAX];

	gdfu_target_name(name, sizeof(name), b->board_id, b->target_id);
	return firmware_map_name_matches(name, cfg->ble_firmware_mapping);
}

static int gdfu_find(struct dfu_target *out, const struct app_config *cfg,
		     uint32_t timeout_ms, const char *pin)
{
	const bool pinned = (pin != NULL && pin[0] != '\0');
	uint32_t pin_id = 0;

	if (pinned && gdfu_pin_parse(pin, &pin_id) < 0) {
		/* A Bluetooth address or a BSSID: not ours. The runner tries
		 * the next transport on -EINVAL. */
		return -EINVAL;
	}
	if (gdfu_profile_hz(cfg->gdfu_profile) == 0) {
		LOG_ERR("gdfu_profile=%u is not a GDFU profile", cfg->gdfu_profile);
		return -EINVAL;
	}
	/* A pinned run never calls `arm`, so this is where its search starts —
	 * and the cancel latch is sticky: gdfu_cancel() sets it on *every* stop,
	 * including a stop of a run that never touched this radio. Left set,
	 * every pinned run after the first Stop of the boot returned -ECANCELED
	 * before listening at all, which the runner reports, accurately and
	 * uselessly, as "stopped by request". Not cleared on the unpinned path:
	 * `arm` did it once for the whole search, and a stop landing between two
	 * slices must still be seen here. */
	if (pinned) {
		gdfu_cancel_clear();
	}

	/* Armed already when the runner is alternating transports; armed here
	 * when this is the only one (a pinned run, or a board where nothing
	 * else could carry the file). Arming twice is harmless. */
	int rc = gdfu_find_arm(cfg);

	if (rc) {
		return rc;
	}

	const bool forever = (timeout_ms == 0);
	int64_t until = k_uptime_get() + timeout_ms;

	for (;;) {
		if (gdfu_cancelled()) {
			return -ECANCELED;
		}

		struct gdfu_beacon rows[4];
		size_t total = 0;
		size_t off = 0;
		int64_t now = k_uptime_get();
		const struct gdfu_beacon *best = NULL;
		static struct gdfu_beacon pick;

		/* Strongest qualifying beacon, not the first: two repeaters in
		 * DFU mode on one mast is a real situation, and the closer one
		 * is the one the transfer is most likely to finish on. */
		for (;;) {
			size_t n = gdfu_table_get(rows, ARRAY_SIZE(rows), off, &total);

			if (n == 0) {
				break;
			}
			for (size_t i = 0; i < n; i++) {
				if (wanted(&rows[i], cfg, pinned, pin_id, now) &&
				    (best == NULL || rows[i].rssi > best->rssi)) {
					pick = rows[i];
					best = &pick;
				}
			}
			off += n;
		}

		if (best != NULL) {
			out->gdfu.target_id = best->target_id;
			out->gdfu.board_id  = best->board_id;
			out->gdfu.rssi      = best->rssi;
			gdfu_target_name(out->name, sizeof(out->name),
					 best->board_id, best->target_id);
			gdfu_pin_format(out->pin, sizeof(out->pin), best->target_id);
			LOG_INF("GDFU target %s at %d dBm", out->name, best->rssi);
			if (!pinned && !gdfu_board_name(best->board_id)) {
				LOG_WRN("its board ID (%u) is newer than this "
					"updater's table; mapping rules can still "
					"match 'board%u'", best->board_id,
					best->board_id);
			}
			return 0;
		}
		if (!forever && k_uptime_get() >= until) {
			return -ETIMEDOUT;
		}
		k_msleep(POLL_MS);
	}
}

/* ---- The session ------------------------------------------------------ */

struct session {
	struct gdfu_frame f;
	struct gdfu_frame reply;
	uint32_t seq;
};

/* How long a DATA frame waits for its ACK before it is sent again — and why
 * it is NOT the contract's 2 s.
 *
 * In a session the bootloader listens in windows of GDFU_DATA_ACK_TIMEOUT_MS,
 * re-arming its radio (standby, packet params, SetRx) each time one expires
 * — and a frame on air across that re-arm is lost. Its window starts when it
 * finishes an ACK; our resend clock starts at the same exchange. With both at
 * 2 s every resend arrives *at the target's window boundary*, the one moment
 * it is guaranteed deaf, and only the few ms per cycle the two clocks differ
 * by walk it clear. On hardware (2026-12-07, Wio Tracker L1 -> RAK3401 at
 * 2 m) that was 24 loss episodes over two runs and **not one single miss**:
 * every first loss — random, ~0.5% of frames — was followed by 1-3 more
 * deterministic ones, 4-8 s each, about a third of the transfer time.
 *
 * A short wait puts resends inside the target's window, at most one of every
 * four near its edge. An ACK comes back in ~20 ms (the target's flash was
 * erased at START, so a DATA write is a few ms), so 450 ms costs nothing in
 * correctness — a resend that overtakes a slow ACK is a duplicate, re-ACKed.
 * The try count keeps the total patience the contract's 5 x 2 s gave. */
#define DATA_RESEND_MS   450u
#define DATA_TRIES       ((GDFU_DATA_ACK_TIMEOUT_MS * GDFU_MAX_RETRIES) / DATA_RESEND_MS + 1u)

/* Send `s->f` until it is answered, `tries` transmissions of `timeout_ms`
 * each. The frame — sequence included — is identical every time, which is
 * what makes a retransmission a duplicate the target re-ACKs rather than a
 * new frame at an old offset.
 *
 * 0 = ACK, >0 = the NACK code, <0 = errno (timeout after every try,
 * cancelled, radio fault). */
static int exchange(struct session *s, uint32_t timeout_ms, unsigned tries)
{
	int rc = -ETIMEDOUT;

	for (unsigned i = 0; i < tries; i++) {
		rc = gdfu_exchange(&s->f, timeout_ms, &s->reply);
		if (rc == 0) {
			if (i > 0) {
				LOG_INF("frame type %u seq %u answered after %u "
					"resend%s", s->f.type, s->f.sequence, i,
					i == 1 ? "" : "s");
			}
			return s->reply.type == GDFU_PKT_ACK ? 0 : (int)s->reply.offset;
		}
		if (rc != -ETIMEDOUT) {
			return rc;
		}
		/* Once per loss, not once per try: at DATA_RESEND_MS a bad
		 * patch is a screenful of identical lines otherwise. */
		if (i == 0 && tries > 1) {
			LOG_WRN("no answer to frame type %u seq %u in %u ms — "
				"resending (up to %u tries)", s->f.type,
				s->f.sequence, timeout_ms, tries);
		}
	}
	return rc;
}

static void frame_init(struct session *s, const struct dfu_target *t,
		       const struct app_config *cfg, uint8_t type)
{
	uint64_t sid = s->f.session_id;

	memset(&s->f, 0, sizeof(s->f));
	s->f.type       = type;
	s->f.profile    = cfg->gdfu_profile;
	s->f.target_id  = t->gdfu.target_id;
	s->f.session_id = sid;
	s->f.sequence   = s->seq++;
}

static const char *nack_str(int code)
{
	switch (code) {
	case GDFU_NACK_PROFILE:    return "profile mismatch — set gdfu_profile to the profile its bootloader was built for";
	case GDFU_NACK_SESSION:    return "wrong or expired session";
	case GDFU_NACK_MALFORMED:  return "malformed frame";
	case GDFU_NACK_SEQUENCE:   return "sequence/offset mismatch";
	case GDFU_NACK_IMAGE_META: return "image metadata, size or board refused";
	case GDFU_NACK_IMAGE_CRC:  return "image CRC check failed";
	case GDFU_NACK_FLASH:      return "flash error on the target";
	case GDFU_NACK_RADIO:      return "target radio fault";
	case GDFU_NACK_BUSY:       return "target busy with another session";
	default:                   return "unknown";
	}
}

/* Best effort, once: put the target back to beaconing now rather than after
 * its 30 s session timeout — which would otherwise turn our own next attempt
 * into a NACK 14 (busy). */
static void send_abort(struct session *s, const struct dfu_target *t,
		       const struct app_config *cfg)
{
	frame_init(s, t, cfg, GDFU_PKT_ABORT);
	gdfu_cancel_clear();   /* a stop is exactly when this should go out */
	(void)gdfu_exchange(&s->f, GDFU_DATA_ACK_TIMEOUT_MS, &s->reply);
}

static enum dfu_result gdfu_run(const struct dfu_target *t,
				const struct dfu_payload *payload,
				const struct app_config *cfg)
{
	__ASSERT(payload->kind == DFU_PAYLOAD_ZIP, "GDFU handed a non-zip payload");
	const struct firmware_bundle *b = &payload->zip;

	/* ---- Refuse what the target would refuse, before erasing anything */
	if ((b->type & FW_TYPE_APPLICATION) &&
	    (b->type & (FW_TYPE_SOFTDEVICE | FW_TYPE_BOOTLOADER))) {
		LOG_ERR("GDFU sends an application or a SoftDevice/bootloader, "
			"never both in one session — this package is both");
		return DFU_REMOTE_ERROR;
	}
	if (b->dat.size == 0 || b->dat.size > GDFU_MAX_PAYLOAD) {
		LOG_ERR("init packet is %u bytes; GDFU carries it in one frame "
			"of at most %u", b->dat.size, GDFU_MAX_PAYLOAD);
		return DFU_REMOTE_ERROR;
	}
	if (b->bin.size == 0 || (b->bin.size & 3u)) {
		/* The target's DFU core requires word-aligned sizes and NACKs 8
		 * otherwise — after the START round trip, so say it now. */
		LOG_ERR("image is %u bytes; GDFU needs a multiple of 4", b->bin.size);
		return DFU_REMOTE_ERROR;
	}

	uint32_t sd = 0, bl = 0, app = 0;

	if (b->type & FW_TYPE_APPLICATION) {
		app = b->bin.size;
	} else if ((b->type & FW_TYPE_SOFTDEVICE) && (b->type & FW_TYPE_BOOTLOADER)) {
		sd = b->sd_size;
		bl = b->bl_size;
	} else if (b->type & FW_TYPE_SOFTDEVICE) {
		sd = b->bin.size;
	} else {
		bl = b->bin.size;
	}

	int rc = gdfu_session_begin(cfg);

	if (rc) {
		LOG_ERR("radio would not come up for the session (rc=%d)", rc);
		return DFU_CONNECT_FAILED;
	}

	static struct session s;
	enum dfu_result result = DFU_REMOTE_ERROR;
	bool started = false;

	memset(&s, 0, sizeof(s));
	do {
		sys_rand_get(&s.f.session_id, sizeof(s.f.session_id));
	} while (s.f.session_id == 0);

	/* ---- START */
	dfu_status_set_state(DFU_STATUS_STARTING);
	frame_init(&s, t, cfg, GDFU_PKT_START);
	gdfu_start_payload(s.f.payload, b->type, sd, bl, app);
	s.f.length = GDFU_START_PAYLOAD_LEN;

	uint32_t start_ms = gdfu_start_ack_timeout_ms(b->bin.size);

	LOG_INF("START to %s: mode 0x%02x, %u bytes — the target erases "
		"before it answers, allowing %u ms", t->name, b->type,
		b->bin.size, start_ms);

	int64_t busy_until = k_uptime_get() + GDFU_SESSION_TIMEOUT_MS + 5000;

	for (;;) {
		rc = exchange(&s, start_ms, GDFU_MAX_RETRIES);
		if (rc != GDFU_NACK_BUSY || k_uptime_get() > busy_until) {
			break;
		}
		/* An earlier session of ours (or someone's) is still open
		 * there and clears on its own after 30 s. Waiting it out is
		 * cheaper than failing the attempt into a cooldown. */
		LOG_WRN("target is busy with a previous session — waiting for "
			"it to time out");
		if (gdfu_cancelled()) {
			rc = -ECANCELED;
			break;
		}
		k_sleep(K_SECONDS(5));
	}
	if (rc < 0) {
		LOG_ERR("no answer to START (rc=%d)", rc);
		result = (rc == -ECANCELED) ? DFU_DISCONNECTED_EARLY
		       : (rc == -EIO) ? DFU_REMOTE_ERROR : DFU_CONNECT_FAILED;
		goto out;
	}
	if (rc > 0) {
		LOG_ERR("START refused: NACK %d (%s)", rc, nack_str(rc));
		goto out;   /* nothing was erased: no ABORT needed */
	}
	started = true;

	/* ---- SET_TX_POWER — only after this ACK is the link symmetric */
	frame_init(&s, t, cfg, GDFU_PKT_SET_TX_POWER);
	s.f.payload[0] = (uint8_t)cfg->gdfu_tx_power;
	s.f.length = 1;
	rc = exchange(&s, GDFU_CONTROL_TIMEOUT_MS, GDFU_MAX_RETRIES);
	if (rc != 0) {
		LOG_ERR("SET_TX_POWER %d dBm: %s", cfg->gdfu_tx_power,
			rc > 0 ? nack_str(rc) : "no answer");
		result = rc > 0 ? DFU_REMOTE_ERROR : DFU_TIMEOUT;
		goto out;
	}

	/* ---- Init packet, whole, at offset 0 */
	dfu_status_set_state(DFU_STATUS_UPLOADING);
	frame_init(&s, t, cfg, GDFU_PKT_DATA);
	if (firmware_zip_read(&b->dat, 0, s.f.payload, b->dat.size) != (int)b->dat.size) {
		result = DFU_FS_ERROR;
		goto out;
	}
	s.f.length = (uint16_t)b->dat.size;
	s.f.offset = 0;
	rc = exchange(&s, DATA_RESEND_MS, DATA_TRIES);
	if (rc != 0 || s.reply.offset != b->dat.size) {
		LOG_ERR("init packet: %s", rc > 0 ? nack_str(rc) :
			rc < 0 ? "no answer" : "target confirmed the wrong offset");
		result = rc < 0 ? DFU_TIMEOUT : DFU_REMOTE_ERROR;
		goto out;
	}

	/* ---- Image */
	const uint32_t total = b->bin.size;
	uint32_t sent = 0;
	uint8_t last_pct = 0xFF;
	int64_t t0 = k_uptime_get();

	dfu_status_progress(0, 0, total);
	while (sent < total) {
		uint32_t remaining = total - sent;
		uint16_t len = gdfu_data_chunk_len(remaining);
		uint32_t take = MIN((uint32_t)len, remaining);

		frame_init(&s, t, cfg, GDFU_PKT_DATA);
		if (firmware_zip_read(&b->bin, sent, s.f.payload, take) != (int)take) {
			result = DFU_FS_ERROR;
			goto out;
		}
		/* The image is word-aligned (checked above), so this pads
		 * nothing in practice; it is here because the contract says
		 * the sender pads, and a zip with a ragged image is not one
		 * this transport should send garbage after. */
		memset(&s.f.payload[take], 0xFF, len - take);
		s.f.length = len;
		s.f.offset = b->dat.size + sent;

		rc = exchange(&s, DATA_RESEND_MS, DATA_TRIES);
		if (rc != 0) {
			LOG_ERR("image @%u: %s", sent, rc > 0 ? nack_str(rc) :
				rc == -ECANCELED ? "stopped" : "no answer after "
				"every retry");
			result = rc == -ECANCELED ? DFU_DISCONNECTED_EARLY
			       : rc < 0 ? DFU_TIMEOUT : DFU_REMOTE_ERROR;
			goto out;
		}
		if (s.reply.offset != s.f.offset + len) {
			LOG_ERR("target confirmed offset %u, expected %u",
				s.reply.offset, s.f.offset + len);
			goto out;
		}
		sent += take;

		uint8_t pct = (uint8_t)((uint64_t)sent * 100u / total);

		if (pct != last_pct) {
			last_pct = pct;
			dfu_status_progress(pct, sent, total);
			if (pct % 10 == 0) {
				int64_t ms = k_uptime_get() - t0;

				LOG_INF("%u%% (%u/%u) %u B/s", pct, sent, total,
					ms > 0 ? (unsigned)((uint64_t)sent * 1000u / ms) : 0);
			}
		}
	}

	/* ---- FINISH */
	dfu_status_set_state(DFU_STATUS_VALIDATING);
	frame_init(&s, t, cfg, GDFU_PKT_FINISH);
	rc = exchange(&s, GDFU_FINISH_ACK_TIMEOUT_MS, GDFU_MAX_RETRIES);
	if (rc == 0) {
		LOG_INF("FINISH acknowledged — %s is booting the new image", t->name);
		started = false;   /* nothing to abort: the target has rebooted */
		result = DFU_OK;
		/* Its pre-flash beacon is not evidence of anything now, and
		 * a bootloader-chain pass must wait for a *fresh* one. */
		gdfu_table_forget(t->gdfu.target_id);
		goto out;
	}
	if (rc == GDFU_NACK_IMAGE_CRC) {
		LOG_ERR("the target received every byte and its CRC check "
			"failed — retrying from the start");
		started = false;   /* the target has already recovered */
		result = DFU_TARGET_REJECTED;
		goto out;
	}
	if (rc == GDFU_NACK_IMAGE_META) {
		LOG_ERR("FINISH refused: %s. For a bootloader package this means "
			"it is not a GDFU build for this board and profile — the "
			"target refuses one that would cost it its radio DFU",
			nack_str(rc));
		started = false;
		goto out;
	}
	LOG_ERR("FINISH: %s", rc > 0 ? nack_str(rc) : "no answer");
	result = rc > 0 ? DFU_REMOTE_ERROR : DFU_TIMEOUT;

out:
	if (started) {
		send_abort(&s, t, cfg);
	}
	gdfu_session_end();
	return result;
}

static void gdfu_abort(void)
{
	gdfu_cancel();
}

static void gdfu_release(struct dfu_target *t)
{
	ARG_UNUSED(t);
	/* run() owns and returns the radio on every path; find() leaves only
	 * the listener armed, which the runner's disarm() — or this, on a
	 * pinned run that never armed — puts away. */
	gdfu_find_disarm();
}

const struct dfu_transport dfu_transport_gdfu = {
	.name = "gdfu",
	.available = gdfu_available,
	.find = gdfu_find,
	.run = gdfu_run,
	.payload_kind = DFU_PAYLOAD_ZIP,
	/* No verify(): unlike a Legacy DFU peer, a GDFU target checks the
	 * CRC *before* it answers FINISH and NACKs 9 on a mismatch, so an ACK
	 * already means "validated and activated". There is nothing left that
	 * a second look could overturn. */
	.verify = NULL,
	.abort = gdfu_abort,
	.release = gdfu_release,
	.arm = gdfu_arm,
	.disarm = gdfu_disarm,
};
