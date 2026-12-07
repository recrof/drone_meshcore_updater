#pragma once

/*
 * A raw SX1262 driver for one job: GDFU's GFSK link.
 *
 * Why not Zephyr's LoRa driver: it is LoRa-only — no packet-type switch, no
 * GFSK modulation or sync-word API — and GDFU is GFSK. Why not a port of the
 * proxy's driver: it is Arduino and GPL-3. So this is written from the
 * datasheet, and matches the *target's* command sequence
 * (gdfu-bootloader src/radio/gdfu_radio_hal.c, MIT) value for value, because
 * a mismatch on either end is not an error anybody reports — the other side
 * simply never hears a frame.
 *
 * Pins, TCXO, RF switch and SPI all come from the board's existing
 * `semtech,sx1262` devicetree node — the one a ZephCore build of the same
 * board uses — so a board needs no code to get this, only the node.
 *
 * Link parameters, all fixed by the GDFU RF contract:
 *   GFSK, 80 kbit/s, ±28 kHz deviation, BT 0.5, RX bandwidth 187.2 kHz
 *   32-bit preamble, 16-bit detector, sync word 0x13 0x37
 *   variable length, 2-byte PHY CRC (SX126x defaults), whitening on
 *   TX modulation errata workaround (reg 0x0889 bit 2), RX gain boost
 *
 * Not thread-safe: one caller at a time, which gdfu.c's lock guarantees.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Reset and configure the chip for `freq_hz` at `tx_dbm` (clamped to the
 * SX1262's -9..22). Leaves it in standby. Returns 0, -ENODEV if the bus or a
 * pin is not ready, or -EIO if the chip did not answer — which is also what a
 * missing Wio-SX1262 module looks like. */
int sx1262_gfsk_init(uint32_t freq_hz, int8_t tx_dbm);

/* Change the TX power without a full reinit. */
int sx1262_gfsk_set_tx_power(int8_t dbm);

/* Transmit one packet of `len` bytes (1..255) and wait for TX done. 0, or
 * -ETIMEDOUT / -EIO. */
int sx1262_gfsk_send(const uint8_t *buf, size_t len, uint32_t timeout_ms);

/* Receive one packet into `buf`, waiting up to `timeout_ms`. Returns its
 * length, -EAGAIN when the window closed with nothing, -ECANCELED when
 * sx1262_gfsk_cancel() woke it, or -EIO. A packet failing the PHY CRC is
 * dropped and the wait continues — it was never a frame. `rssi` (may be NULL)
 * receives the sync-word RSSI in dBm. */
int sx1262_gfsk_recv(uint8_t *buf, size_t cap, uint32_t timeout_ms, int8_t *rssi);

/* Wake a sx1262_gfsk_recv() blocked on another thread. Safe at any time. */
void sx1262_gfsk_cancel(void);

/* Cold sleep. The next use must sx1262_gfsk_init() again. */
void sx1262_gfsk_sleep(void);
