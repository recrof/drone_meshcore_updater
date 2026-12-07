#pragma once

/*
 * The GDFU radio's owner: one lock, one background listener, one beacon table.
 *
 * Three callers want the SX1262 for different reasons, from different threads:
 *
 *   the scanner   (mcumgr thread)  "what GDFU targets can you hear?"
 *   find()        (runner thread)  "tell me when *this* target beacons"
 *   run()         (runner thread)  "give me the radio, I am mid-transfer"
 *
 * The first two only ever *listen*, and want the same thing — beacons, decoded
 * into a table — so they share one listener thread rather than each owning
 * the radio in turn. The third needs it exclusively: a GDFU session is
 * stop-and-wait, and a listener draining the FIFO between our DATA and the
 * target's ACK would eat the ACK. gdfu_session_begin() parks the listener and
 * hands the radio over; gdfu_session_end() gives it back.
 *
 * **Why the listener runs in the background during a search at all.** The
 * runner alternates transports in slices (dfu_runner.c find_target()), and a
 * GDFU target speaks once every 5 s. Listening only during GDFU's own slice
 * would mean Bluetooth gets half the search time and a beacon falls between
 * slices half the time. The SX1262 is a separate radio from the BLE one, so
 * nothing stops it listening the whole time: gdfu_find_arm() starts it for
 * the whole search, and GDFU's own find() slice can then be short — it only
 * has to look at what the listener already heard.
 *
 * Survey rule (survey.h) still applies: a survey is one kind at a time, and a
 * DFU beats a survey. The radio being separate makes that rule cheaper here,
 * not wrong, and one rule stated once is worth more than an exception.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "config.h"
#include "gdfu_frame.h"

#define GDFU_TABLE_MAX 16
/* A beacon older than this is not evidence the target is still waiting. The
 * reference proxy uses the same 15 s — three beacon intervals. */
#define GDFU_BEACON_TTL_MS 15000

struct gdfu_beacon {
	uint32_t target_id;
	uint8_t  board_id;
	uint8_t  profile;
	int8_t   rssi;        /* last */
	int8_t   best;        /* strongest since the table was cleared */
	uint16_t count;
	int64_t  last_seen;   /* k_uptime_get() */
};

/* The frequency a profile runs on, 0 for a profile the contract does not
 * define. */
uint32_t gdfu_profile_hz(uint8_t profile);

/* Is there a working SX1262? Probed once (reset + configure + sleep) and
 * remembered, so a XIAO whose Wio-SX1262 is not fitted reports false instead
 * of making every search wait on a radio that will never answer. */
bool gdfu_radio_present(void);

/* ---- Listening ------------------------------------------------------- */

/* The search's half. Arm before a search, disarm after; the listener runs
 * while either a search or a survey wants it. */
int  gdfu_find_arm(const struct app_config *cfg);
void gdfu_find_disarm(void);

/* The scanner's half: same listener, plus an idle watchdog — a survey nobody
 * polls for SURVEY_IDLE_MS stops itself, as the BLE and WiFi ones do. Repeat
 * calls refresh the watchdog. */
int  gdfu_survey_start(void);
void gdfu_survey_stop(void);
bool gdfu_survey_active(void);

/* Forget everything heard so far (a manual Refresh, or a new search). */
void gdfu_table_clear(void);

/* Forget one target — after it has been flashed, so its pre-flash beacon
 * cannot be mistaken for it coming back. */
void gdfu_table_forget(uint32_t target_id);

/* Copy rows in insertion order. Returns the number copied. */
size_t gdfu_table_get(struct gdfu_beacon *out, size_t max, size_t off, size_t *total);

/* ---- Sessions -------------------------------------------------------- */

/* Park the listener and take the radio, configured for `cfg`'s profile and
 * power. 0, or a negative errno if the radio would not come up. */
int  gdfu_session_begin(const struct app_config *cfg);
void gdfu_session_end(void);

/* Send `f` and wait for the target's ACK or NACK to it: same target, same
 * session, same sequence. Anything else heard in the window — another
 * target's beacon, a stale ACK — is ignored, not an error.
 *
 * Returns 0 with `*reply` filled (type ACK or NACK), -ETIMEDOUT if nothing
 * answered, -ECANCELED if gdfu_cancel() fired, -EIO on a radio fault. */
int gdfu_exchange(const struct gdfu_frame *f, uint32_t timeout_ms,
		  struct gdfu_frame *reply);

/* Send without waiting for anything (a best-effort ABORT). */
int gdfu_send(const struct gdfu_frame *f);

/* Make any blocked find or exchange give up. Safe from any thread. */
void gdfu_cancel(void);
bool gdfu_cancelled(void);
void gdfu_cancel_clear(void);
