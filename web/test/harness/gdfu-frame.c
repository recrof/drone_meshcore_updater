/*
 * Host harness for updater/src/gdfu_frame.c — driven by gdfu.test.mjs.
 *
 * One command per stdin line, one answer per stdout line. The codec carries no
 * Zephyr headers precisely so that the file the firmware links is the file
 * tested here, not a transcription of it.
 *
 *   dec <hex>                          -> rc type profile flags target session seq off len payload
 *   enc <type> <profile> <flags> <target> <session> <seq> <off> <payloadhex|->
 *   start <mode> <sd> <bl> <app>       -> 16 payload bytes, hex
 *   chunk <remaining>                  -> gdfu_data_chunk_len()
 *   startto <image bytes>              -> gdfu_start_ack_timeout_ms()
 *   board <id>                         -> gdfu_board_name() or "-"
 *   name <board> <target>              -> gdfu_target_name()
 *   pin <string>                       -> rc target
 *   pinfmt <target>                    -> gdfu_pin_format()
 *   const                              -> NAME=value lines, then "end"
 */
#include "gdfu_frame.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int unhex(const char *s, uint8_t *out, size_t cap)
{
	size_t n = strlen(s);
	if (n % 2 || n / 2 > cap) return -1;
	for (size_t i = 0; i < n / 2; i++) {
		unsigned v;
		if (sscanf(s + 2 * i, "%2x", &v) != 1) return -1;
		out[i] = (uint8_t)v;
	}
	return (int)(n / 2);
}

static void puthex(const uint8_t *b, size_t n)
{
	for (size_t i = 0; i < n; i++) printf("%02X", b[i]);
	if (n == 0) printf("-");
}

int main(void)
{
	char line[2048];
	while (fgets(line, sizeof(line), stdin)) {
		line[strcspn(line, "\r\n")] = 0;
		char *cmd = strtok(line, " ");
		if (!cmd) continue;

		if (!strcmp(cmd, "dec")) {
			uint8_t buf[512];
			struct gdfu_frame f;
			int n = unhex(strtok(NULL, " "), buf, sizeof(buf));
			memset(&f, 0, sizeof(f));
			int rc = n < 0 ? -100 : gdfu_frame_decode(buf, (size_t)n, &f);
			printf("%d %u %u %u %08" PRIX32 " %016" PRIX64 " %08" PRIX32
			       " %08" PRIX32 " %u ",
			       rc, f.type, f.profile, f.flags, f.target_id, f.session_id,
			       f.sequence, f.offset, f.length);
			puthex(f.payload, rc == 0 ? f.length : 0);
			printf("\n");
		} else if (!strcmp(cmd, "enc")) {
			struct gdfu_frame f;
			memset(&f, 0, sizeof(f));
			f.type       = (uint8_t)strtoul(strtok(NULL, " "), NULL, 0);
			f.profile    = (uint8_t)strtoul(strtok(NULL, " "), NULL, 0);
			f.flags      = (uint8_t)strtoul(strtok(NULL, " "), NULL, 0);
			f.target_id  = (uint32_t)strtoul(strtok(NULL, " "), NULL, 0);
			f.session_id = strtoull(strtok(NULL, " "), NULL, 0);
			f.sequence   = (uint32_t)strtoul(strtok(NULL, " "), NULL, 0);
			f.offset     = (uint32_t)strtoul(strtok(NULL, " "), NULL, 0);
			const char *p = strtok(NULL, " ");
			int n = (p && strcmp(p, "-")) ? unhex(p, f.payload, sizeof(f.payload)) : 0;
			f.length = (uint16_t)(n < 0 ? 0 : n);
			uint8_t out[GDFU_MAX_FRAME_SIZE + 8];
			int len = n < 0 ? -1 : gdfu_frame_encode(&f, out, sizeof(out));
			if (len < 0) printf("ERR %d\n", len);
			else { puthex(out, (size_t)len); printf("\n"); }
		} else if (!strcmp(cmd, "start")) {
			uint8_t out[GDFU_START_PAYLOAD_LEN];
			unsigned long mode = strtoul(strtok(NULL, " "), NULL, 0);
			unsigned long sd = strtoul(strtok(NULL, " "), NULL, 0);
			unsigned long bl = strtoul(strtok(NULL, " "), NULL, 0);
			unsigned long app = strtoul(strtok(NULL, " "), NULL, 0);
			gdfu_start_payload(out, (uint8_t)mode, (uint32_t)sd, (uint32_t)bl,
					   (uint32_t)app);
			puthex(out, sizeof(out));
			printf("\n");
		} else if (!strcmp(cmd, "chunk")) {
			printf("%u\n", gdfu_data_chunk_len(
				(uint32_t)strtoul(strtok(NULL, " "), NULL, 0)));
		} else if (!strcmp(cmd, "startto")) {
			printf("%" PRIu32 "\n", gdfu_start_ack_timeout_ms(
				(uint32_t)strtoul(strtok(NULL, " "), NULL, 0)));
		} else if (!strcmp(cmd, "board")) {
			const char *b = gdfu_board_name(
				(uint8_t)strtoul(strtok(NULL, " "), NULL, 0));
			printf("%s\n", b ? b : "-");
		} else if (!strcmp(cmd, "name")) {
			char out[64];
			uint8_t b = (uint8_t)strtoul(strtok(NULL, " "), NULL, 0);
			uint32_t id = (uint32_t)strtoul(strtok(NULL, " "), NULL, 0);
			gdfu_target_name(out, sizeof(out), b, id);
			printf("%s\n", out);
		} else if (!strcmp(cmd, "pin")) {
			const char *s = strtok(NULL, "");
			uint32_t id = 0;
			int rc = gdfu_pin_parse(s ? s : "", &id);
			printf("%d %08" PRIX32 "\n", rc, id);
		} else if (!strcmp(cmd, "pinfmt")) {
			char out[32];
			gdfu_pin_format(out, sizeof(out),
					(uint32_t)strtoul(strtok(NULL, " "), NULL, 0));
			printf("%s\n", out);
		} else if (!strcmp(cmd, "const")) {
#define C(x) printf(#x "=%lu\n", (unsigned long)(x))
			C(GDFU_PROTOCOL_VERSION); C(GDFU_HEADER_SIZE); C(GDFU_CRC_SIZE);
			C(GDFU_MAX_PAYLOAD); C(GDFU_BEACON_INTERVAL_MS);
			C(GDFU_SESSION_TIMEOUT_MS); C(GDFU_DATA_ACK_TIMEOUT_MS);
			C(GDFU_CONTROL_TIMEOUT_MS); C(GDFU_MAX_RETRIES);
			C(GDFU_TX_POWER_MIN); C(GDFU_TX_POWER_MAX);
			C(GDFU_PKT_BEACON); C(GDFU_PKT_START); C(GDFU_PKT_READY);
			C(GDFU_PKT_DATA); C(GDFU_PKT_ACK); C(GDFU_PKT_NACK);
			C(GDFU_PKT_STATUS); C(GDFU_PKT_FINISH); C(GDFU_PKT_COMPLETE);
			C(GDFU_PKT_ABORT); C(GDFU_PKT_ERROR); C(GDFU_PKT_SET_TX_POWER);
			C(GDFU_NACK_PROFILE); C(GDFU_NACK_SESSION); C(GDFU_NACK_MALFORMED);
			C(GDFU_NACK_SEQUENCE); C(GDFU_NACK_IMAGE_META);
			C(GDFU_NACK_IMAGE_CRC); C(GDFU_NACK_FLASH); C(GDFU_NACK_RADIO);
			C(GDFU_NACK_BUSY);
			C(GDFU_DECODE_OK); C(-GDFU_DECODE_CRC); C(-GDFU_DECODE_MAGIC);
			C(-GDFU_DECODE_VERSION); C(-GDFU_DECODE_FLAGS);
			C(-GDFU_DECODE_LENGTH); C(-GDFU_DECODE_SHORT);
#undef C
			printf("end\n");
		} else {
			printf("?\n");
		}
		fflush(stdout);
	}
	return 0;
}
