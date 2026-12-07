#pragma once

/*
 * GDFU v1 — the frame codec, and every protocol constant the updater needs.
 *
 * GDFU is jbrazio's DFU-over-GFSK: a Nordic single-bank update (the same
 * legacy nrfutil package Legacy BLE DFU carries) relayed over an SX1262 in
 * GFSK mode to a target running the GDFU bootloader. The canonical contract
 * is gdfu-bootloader's docs/PROTOCOL_DFU_GFSK.md; this file is a
 * from-the-spec implementation of it, not a port of the proxy's code.
 *
 * **No Zephyr headers, on purpose** — same reason as pin_addr.c. The codec is
 * the part where a wrong byte fails silently (the target drops a frame whose
 * CRC32 does not match and says nothing), so `gdfu.test.mjs` compiles this
 * exact file on the host and holds it to the protocol's own published test
 * vector rather than to numbers this implementation produced.
 *
 * ---- Frame (all multibyte fields big-endian) ----------------------------
 *
 *   off size field
 *    0   4   magic "GDFU"
 *    4   1   protocol version (1)
 *    5   1   packet type
 *    6   1   profile ID
 *    7   1   flags (must be zero)
 *    8   4   target ID
 *   12   8   session ID
 *   20   4   sequence
 *   24   4   offset   (DATA: byte offset; ACK: confirmed offset; NACK: code)
 *   28   2   payload length, 0..192
 *   30   n   payload
 *  30+n  4   CRC32 (IEEE 802.3 / zlib) over everything before it
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GDFU_PROTOCOL_VERSION 1u
#define GDFU_HEADER_SIZE      30u
#define GDFU_CRC_SIZE         4u
#define GDFU_MAX_PAYLOAD      192u
#define GDFU_MIN_FRAME_SIZE   (GDFU_HEADER_SIZE + GDFU_CRC_SIZE)
#define GDFU_MAX_FRAME_SIZE   (GDFU_HEADER_SIZE + GDFU_MAX_PAYLOAD + GDFU_CRC_SIZE)

/* Profiles: one frequency each, all the same modulation. A target accepts a
 * START only on the profile it was *compiled* for, so this is a value the
 * operator has to match, not one we can negotiate. */
#define GDFU_PROFILE_433 1u   /* 433.175 MHz — the only one validated end to end upstream */
#define GDFU_PROFILE_868 2u   /* 864.100 MHz */
#define GDFU_PROFILE_915 3u   /* 915.000 MHz */
#define GDFU_PROFILE_MIN GDFU_PROFILE_433
#define GDFU_PROFILE_MAX GDFU_PROFILE_915

/* The session-bound TX power the target accepts in SET_TX_POWER. Outside this
 * range the target NACKs 5, so the config key is clamped to it as well. */
#define GDFU_TX_POWER_MIN 10
#define GDFU_TX_POWER_MAX 22

/* Timing, from the RF contract. Both ends enforce the session timeout. */
#define GDFU_BEACON_INTERVAL_MS   5000u
#define GDFU_SESSION_TIMEOUT_MS   30000u
#define GDFU_DATA_ACK_TIMEOUT_MS  2000u
#define GDFU_CONTROL_TIMEOUT_MS   10000u
#define GDFU_START_ACK_TIMEOUT_MS 15000u
#define GDFU_FINISH_ACK_TIMEOUT_MS 2000u
#define GDFU_MAX_RETRIES          5u

enum gdfu_packet_type {
	GDFU_PKT_BEACON       = 1,
	GDFU_PKT_START        = 2,
	GDFU_PKT_READY        = 3,   /* reserved */
	GDFU_PKT_DATA         = 4,
	GDFU_PKT_ACK          = 5,
	GDFU_PKT_NACK         = 6,
	GDFU_PKT_STATUS       = 7,   /* reserved */
	GDFU_PKT_FINISH       = 8,
	GDFU_PKT_COMPLETE     = 9,   /* reserved */
	GDFU_PKT_ABORT        = 10,
	GDFU_PKT_ERROR        = 11,  /* reserved */
	GDFU_PKT_SET_TX_POWER = 12,
};

/* NACK codes, carried in the offset field. Only the ones a target sends. */
enum gdfu_nack {
	GDFU_NACK_PROFILE    = 2,
	GDFU_NACK_SESSION    = 4,
	GDFU_NACK_MALFORMED  = 5,
	GDFU_NACK_SEQUENCE   = 6,
	GDFU_NACK_IMAGE_META = 8,
	GDFU_NACK_IMAGE_CRC  = 9,
	GDFU_NACK_FLASH      = 11,
	GDFU_NACK_RADIO      = 13,
	GDFU_NACK_BUSY       = 14,
};

struct gdfu_frame {
	uint8_t  type;
	uint8_t  profile;
	uint8_t  flags;
	uint32_t target_id;
	uint64_t session_id;
	uint32_t sequence;
	uint32_t offset;
	uint16_t length;
	uint8_t  payload[GDFU_MAX_PAYLOAD];
};

/* Why decode refused a buffer. Distinct values so the host test can tell a
 * CRC failure from a length failure — the published vector pair is exactly
 * "valid" and "same bytes, CRC flipped". */
enum gdfu_decode_err {
	GDFU_DECODE_OK       = 0,
	GDFU_DECODE_SHORT    = -1,  /* below 34 bytes */
	GDFU_DECODE_MAGIC    = -2,
	GDFU_DECODE_VERSION  = -3,
	GDFU_DECODE_FLAGS    = -4,
	GDFU_DECODE_LENGTH   = -5,  /* declared > 192, or != actual byte count */
	GDFU_DECODE_CRC      = -6,
};

uint32_t gdfu_crc32(const uint8_t *buf, size_t len);

/* Encode `f` into `out`. Returns the frame length (34..226), or -1 if `out`
 * is too small or the payload is over 192 bytes. */
int gdfu_frame_encode(const struct gdfu_frame *f, uint8_t *out, size_t cap);

/* Decode exactly `len` received bytes. Returns GDFU_DECODE_OK or one of the
 * negative reasons above; `out` is undefined on failure. Trailing bytes are an
 * error, as in the reference decoder: the PHY told us the packet length, and a
 * frame that does not fill it is not a frame. */
int gdfu_frame_decode(const uint8_t *buf, size_t len, struct gdfu_frame *out);

/* The 16-byte START payload: Nordic's dfu_start_packet_t, packed and
 * **little-endian**, unlike the frame around it —
 * [mode:1][pad:3][sd_size:4][bl_size:4][app_size:4]. */
#define GDFU_START_PAYLOAD_LEN 16u
void gdfu_start_payload(uint8_t out[GDFU_START_PAYLOAD_LEN], uint8_t mode,
			uint32_t sd_size, uint32_t bl_size, uint32_t app_size);

/* Payload length the next DATA frame should carry, given how many image
 * bytes remain. Full 192-byte frames until the tail, which is rounded *up* to
 * a multiple of 4 — the target refuses any image chunk that is not — and the
 * sender pads it with 0xFF. Returns 0 when nothing remains. */
uint16_t gdfu_data_chunk_len(uint32_t remaining);

/* Pages the target erases on START, at its measured ~85 ms each, for a
 * deadline that grows with the image instead of the reference proxy's flat
 * 15 s — which its own spec admits is too short for a maximum-size image. */
uint32_t gdfu_start_ack_timeout_ms(uint32_t image_bytes);

/* Board ID carried in a BEACON's one-byte payload -> the GDFU bootloader's
 * own board name, which is what the mapping rules match on. NULL for an ID
 * this table does not know (including 0, "unknown"). The table is append-only
 * upstream ("never reuse an ID"), so an unknown ID is a newer bootloader, not
 * a corrupt one. */
const char *gdfu_board_name(uint8_t board_id);

/* "GDFU <board> <TARGETID>" — the name a GDFU target goes by in the runner,
 * the status banner and the mapping rules. A beacon carries no name of its
 * own, so this is built from the two facts it does carry. Spaces, not ':',
 * because a mapping rule splits on the first ':'. Returns snprintf's value. */
int gdfu_target_name(char *out, size_t cap, uint8_t board_id, uint32_t target_id);

/* "gdfu:1A2B3C4D" <-> target ID. The prefix is what lets this pin share the
 * runner's one opaque pin field with a BLE address and a WiFi BSSID: each
 * transport claims only what it can parse, and a bare 8-digit hex string
 * would otherwise be ambiguous. Exactly eight hex digits, either case, as the
 * formatter writes them. Returns 0, or -1 for anything else (including a zero
 * ID, which the protocol reserves). */
#define GDFU_PIN_PREFIX "gdfu:"
int gdfu_pin_parse(const char *pin, uint32_t *target_id);
int gdfu_pin_format(char *out, size_t cap, uint32_t target_id);

#ifdef __cplusplus
}
#endif
