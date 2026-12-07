/*
 * GDFU v1 frame codec — see gdfu_frame.h. No Zephyr headers: the host test
 * compiles this file as it is.
 */

#include "gdfu_frame.h"

#include <stdio.h>
#include <string.h>

uint32_t gdfu_crc32(const uint8_t *buf, size_t len)
{
	/* Bitwise rather than table-driven: 192 bytes per frame at most, a few
	 * dozen frames a second, and 1 KB of table would be the larger cost on
	 * a part already at 94% of its slot. */
	uint32_t crc = 0xFFFFFFFFu;

	for (size_t i = 0; i < len; i++) {
		crc ^= buf[i];
		for (int b = 0; b < 8; b++) {
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static void put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static uint16_t get_be16(const uint8_t *p)
{
	return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

int gdfu_frame_encode(const struct gdfu_frame *f, uint8_t *out, size_t cap)
{
	if (f->length > GDFU_MAX_PAYLOAD) {
		return -1;
	}
	size_t total = GDFU_HEADER_SIZE + f->length + GDFU_CRC_SIZE;

	if (cap < total) {
		return -1;
	}

	out[0] = 'G';
	out[1] = 'D';
	out[2] = 'F';
	out[3] = 'U';
	out[4] = GDFU_PROTOCOL_VERSION;
	out[5] = f->type;
	out[6] = f->profile;
	out[7] = 0;   /* flags: the decoder rejects anything else */
	put_be32(&out[8], f->target_id);
	put_be32(&out[12], (uint32_t)(f->session_id >> 32));
	put_be32(&out[16], (uint32_t)f->session_id);
	put_be32(&out[20], f->sequence);
	put_be32(&out[24], f->offset);
	put_be16(&out[28], f->length);
	if (f->length) {
		memcpy(&out[GDFU_HEADER_SIZE], f->payload, f->length);
	}
	put_be32(&out[GDFU_HEADER_SIZE + f->length],
		 gdfu_crc32(out, GDFU_HEADER_SIZE + f->length));
	return (int)total;
}

int gdfu_frame_decode(const uint8_t *buf, size_t len, struct gdfu_frame *out)
{
	if (len < GDFU_MIN_FRAME_SIZE) {
		return GDFU_DECODE_SHORT;
	}
	if (buf[0] != 'G' || buf[1] != 'D' || buf[2] != 'F' || buf[3] != 'U') {
		return GDFU_DECODE_MAGIC;
	}
	if (buf[4] != GDFU_PROTOCOL_VERSION) {
		return GDFU_DECODE_VERSION;
	}
	if (buf[7] != 0) {
		return GDFU_DECODE_FLAGS;
	}
	uint16_t plen = get_be16(&buf[28]);

	if (plen > GDFU_MAX_PAYLOAD ||
	    len != (size_t)GDFU_HEADER_SIZE + plen + GDFU_CRC_SIZE) {
		return GDFU_DECODE_LENGTH;
	}
	if (get_be32(&buf[GDFU_HEADER_SIZE + plen]) !=
	    gdfu_crc32(buf, GDFU_HEADER_SIZE + plen)) {
		return GDFU_DECODE_CRC;
	}

	out->type       = buf[5];
	out->profile    = buf[6];
	out->flags      = buf[7];
	out->target_id  = get_be32(&buf[8]);
	out->session_id = ((uint64_t)get_be32(&buf[12]) << 32) | get_be32(&buf[16]);
	out->sequence   = get_be32(&buf[20]);
	out->offset     = get_be32(&buf[24]);
	out->length     = plen;
	if (plen) {
		memcpy(out->payload, &buf[GDFU_HEADER_SIZE], plen);
	}
	return GDFU_DECODE_OK;
}

void gdfu_start_payload(uint8_t out[GDFU_START_PAYLOAD_LEN], uint8_t mode,
			uint32_t sd_size, uint32_t bl_size, uint32_t app_size)
{
	out[0] = mode;
	out[1] = out[2] = out[3] = 0;
	put_le32(&out[4], sd_size);
	put_le32(&out[8], bl_size);
	put_le32(&out[12], app_size);
}

uint16_t gdfu_data_chunk_len(uint32_t remaining)
{
	if (remaining >= GDFU_MAX_PAYLOAD) {
		return GDFU_MAX_PAYLOAD;
	}
	return (uint16_t)((remaining + 3u) & ~3u);
}

uint32_t gdfu_start_ack_timeout_ms(uint32_t image_bytes)
{
	/* 4 KiB pages at the target's ~85 ms each (BOOTLOADER_SPECS.md), plus
	 * 3 s for the radio turnaround and a margin, floored at the reference
	 * 15 s so a small image never gets less than the proxy would give it.
	 * A maximum 0xC4000 image is 196 pages, ~16.7 s of erase: the flat 15 s
	 * window cannot cover it, which upstream records as a known gap. */
	uint32_t pages = (image_bytes + 4095u) / 4096u;
	uint32_t ms = pages * 100u + 3000u;

	return ms > GDFU_START_ACK_TIMEOUT_MS ? ms : GDFU_START_ACK_TIMEOUT_MS;
}

/* From gdfu-bootloader's PROTOCOL_DFU_GFSK.md "Board IDs". Append-only there,
 * so append-only here; the index is the ID. */
static const char *const s_boards[] = {
	NULL,                        /* 0: unknown / empty payload */
	"heltec_t114",               /* 1 */
	"promicro_nrf52840",         /* 2 */
	"sensecap_solar_p1",         /* 3 */
	"wiscore_rak3401",           /* 4 */
	"wiscore_rak4631_board",     /* 5 */
	"xiao_nrf52840_ble",         /* 6 */
	"xiao_nrf52840_ble_sense",   /* 7 */
};

const char *gdfu_board_name(uint8_t board_id)
{
	if (board_id >= sizeof(s_boards) / sizeof(s_boards[0])) {
		return NULL;
	}
	return s_boards[board_id];
}

int gdfu_target_name(char *out, size_t cap, uint8_t board_id, uint32_t target_id)
{
	const char *b = gdfu_board_name(board_id);

	if (b != NULL) {
		return snprintf(out, cap, "GDFU %s %08X", b, (unsigned)target_id);
	}
	/* Spelled out rather than left blank: "board 9" tells an operator the
	 * bootloader is newer than this table, which "GDFU  1A2B3C4D" does not. */
	return snprintf(out, cap, "GDFU board%u %08X", (unsigned)board_id,
			(unsigned)target_id);
}

int gdfu_pin_parse(const char *pin, uint32_t *target_id)
{
	const size_t plen = sizeof(GDFU_PIN_PREFIX) - 1;

	if (pin == NULL || strncmp(pin, GDFU_PIN_PREFIX, plen) != 0) {
		return -1;
	}
	const char *p = pin + plen;
	uint32_t v = 0;
	int digits = 0;

	for (; *p; p++, digits++) {
		char c = *p;
		uint32_t d;

		if (c >= '0' && c <= '9') {
			d = (uint32_t)(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			d = (uint32_t)(c - 'a' + 10);
		} else if (c >= 'A' && c <= 'F') {
			d = (uint32_t)(c - 'A' + 10);
		} else {
			return -1;
		}
		if (digits >= 8) {
			return -1;
		}
		v = (v << 4) | d;
	}
	/* Exactly the eight digits gdfu_pin_format() writes. A shorter string
	 * is not a shorthand: "gdfu:1A2B3C4" would parse as 0x01A2B3C4, which
	 * is a different device, so a truncated paste must fail rather than
	 * aim the run somewhere the operator did not point. */
	if (digits != 8 || v == 0) {
		return -1;
	}
	*target_id = v;
	return 0;
}

int gdfu_pin_format(char *out, size_t cap, uint32_t target_id)
{
	return snprintf(out, cap, GDFU_PIN_PREFIX "%08X", (unsigned)target_id);
}
