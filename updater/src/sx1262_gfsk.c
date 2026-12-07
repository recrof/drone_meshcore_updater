/*
 * SX1262 in GFSK mode, for GDFU — see sx1262_gfsk.h.
 *
 * Command bytes and their argument layouts are from the SX1261/2 datasheet
 * (rev 2.1, chapter 13). The values are the GDFU target's, so the two ends of
 * the link are configured identically by construction.
 */

#include "sx1262_gfsk.h"

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/spi.h>
#include <zephyr/logging/log.h>
#include <errno.h>
#include <string.h>

LOG_MODULE_REGISTER(sx1262_gfsk, LOG_LEVEL_INF);

#define RADIO_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(semtech_sx1262)

BUILD_ASSERT(DT_NODE_EXISTS(RADIO_NODE),
	     "CONFIG_APP_GDFU needs an enabled semtech,sx1262 node");

/* ---- Opcodes ------------------------------------------------------------ */
#define OP_SET_SLEEP              0x84
#define OP_SET_STANDBY            0x80
#define OP_SET_TX                 0x83
#define OP_SET_RX                 0x82
#define OP_SET_REGULATOR_MODE     0x96
#define OP_CALIBRATE              0x89
#define OP_CALIBRATE_IMAGE        0x98
#define OP_SET_PA_CONFIG          0x95
#define OP_SET_DIO_IRQ_PARAMS     0x08
#define OP_GET_IRQ_STATUS         0x12
#define OP_CLEAR_IRQ_STATUS       0x02
#define OP_SET_DIO2_AS_RF_SWITCH  0x9D
#define OP_SET_DIO3_AS_TCXO       0x97
#define OP_SET_RF_FREQUENCY       0x86
#define OP_SET_PACKET_TYPE        0x8A
#define OP_SET_TX_PARAMS          0x8E
#define OP_SET_MODULATION_PARAMS  0x8B
#define OP_SET_PACKET_PARAMS      0x8C
#define OP_SET_BUFFER_BASE_ADDR   0x8F
#define OP_GET_RX_BUFFER_STATUS   0x13
#define OP_GET_PACKET_STATUS      0x14
#define OP_WRITE_REGISTER         0x0D
#define OP_READ_REGISTER          0x1D
#define OP_WRITE_BUFFER           0x0E
#define OP_READ_BUFFER            0x1E

#define IRQ_TX_DONE   BIT(0)
#define IRQ_RX_DONE   BIT(1)
#define IRQ_CRC_ERR   BIT(6)
#define IRQ_TIMEOUT   BIT(9)
#define IRQ_MASK      (IRQ_TX_DONE | IRQ_RX_DONE | IRQ_CRC_ERR | IRQ_TIMEOUT)

#define REG_SYNC_WORD      0x06C0
#define REG_TX_MODULATION  0x0889   /* errata 15.1: bit 2 set for GFSK */
#define REG_RX_GAIN        0x08AC

/* ---- Link parameters (GDFU RF contract) -------------------------------- */
#define XTAL_HZ          32000000ull
#define BITRATE_BPS      80000u
#define DEVIATION_HZ     28000u
#define PULSE_BT_0_5     0x09
#define RX_BW_187_2_KHZ  0x12
#define PREAMBLE_BITS    32u
#define PREAMBLE_DET_16  0x05
#define SYNC_BITS        16u
#define CRC_2_BYTE       0x02
#define WHITENING_ON     0x01

#define BUSY_TIMEOUT_MS  100

/* ---- Devicetree -------------------------------------------------------- */
static const struct spi_dt_spec s_spi =
	SPI_DT_SPEC_GET(RADIO_NODE, SPI_WORD_SET(8) | SPI_TRANSFER_MSB | SPI_OP_MODE_MASTER);
static const struct gpio_dt_spec s_reset = GPIO_DT_SPEC_GET(RADIO_NODE, reset_gpios);
static const struct gpio_dt_spec s_busy  = GPIO_DT_SPEC_GET(RADIO_NODE, busy_gpios);
static const struct gpio_dt_spec s_dio1  = GPIO_DT_SPEC_GET(RADIO_NODE, dio1_gpios);
static const struct gpio_dt_spec s_rxen  = GPIO_DT_SPEC_GET_OR(RADIO_NODE, rx_enable_gpios, {0});
static const struct gpio_dt_spec s_txen  = GPIO_DT_SPEC_GET_OR(RADIO_NODE, tx_enable_gpios, {0});
static const struct gpio_dt_spec s_anten = GPIO_DT_SPEC_GET_OR(RADIO_NODE, antenna_enable_gpios, {0});

#define HAS_DIO2_SWITCH DT_PROP(RADIO_NODE, dio2_tx_enable)
#define HAS_TCXO        DT_NODE_HAS_PROP(RADIO_NODE, dio3_tcxo_voltage)
#define RX_BOOSTED      DT_PROP(RADIO_NODE, rx_boosted)
#define USE_LDO         DT_PROP(RADIO_NODE, regulator_ldo)

static struct gpio_callback s_dio1_cb;
static K_SEM_DEFINE(s_irq, 0, 1);
static atomic_t s_cancel;
static bool s_pins_ready;

static void dio1_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev); ARG_UNUSED(cb); ARG_UNUSED(pins);
	k_sem_give(&s_irq);
}

/* ---- Low level --------------------------------------------------------- */

static int wait_busy(void)
{
	/* BUSY is high while the chip digests a command; after Calibrate it can
	 * stay up for ~3.5 ms, after a reset for longer. A chip that never drops
	 * it is absent or wedged, and either way nothing below will work. */
	int64_t until = k_uptime_get() + BUSY_TIMEOUT_MS;

	while (gpio_pin_get_dt(&s_busy) > 0) {
		if (k_uptime_get() > until) {
			return -EIO;
		}
		k_busy_wait(50);
	}
	return 0;
}

/* Full-duplex: tx and rx are both `len` bytes. rx may be NULL. */
static int xfer(const uint8_t *tx, uint8_t *rx, size_t len)
{
	int rc = wait_busy();

	if (rc) {
		return rc;
	}
	const struct spi_buf tb = { .buf = (void *)tx, .len = len };
	const struct spi_buf_set ts = { .buffers = &tb, .count = 1 };
	struct spi_buf rb = { .buf = rx, .len = len };
	const struct spi_buf_set rs = { .buffers = &rb, .count = 1 };

	rc = rx ? spi_transceive_dt(&s_spi, &ts, &rs) : spi_write_dt(&s_spi, &ts);
	return rc ? -EIO : 0;
}

#define CMD(...) ({ const uint8_t _c[] = { __VA_ARGS__ }; xfer(_c, NULL, sizeof(_c)); })

static int write_reg(uint16_t addr, const uint8_t *val, size_t n)
{
	uint8_t b[3 + 8];

	if (n > 8) {
		return -EINVAL;
	}
	b[0] = OP_WRITE_REGISTER;
	b[1] = (uint8_t)(addr >> 8);
	b[2] = (uint8_t)addr;
	memcpy(&b[3], val, n);
	return xfer(b, NULL, 3 + n);
}

static int read_reg(uint16_t addr, uint8_t *val)
{
	/* opcode, addrH, addrL, status, data */
	uint8_t tx[5] = { OP_READ_REGISTER, (uint8_t)(addr >> 8), (uint8_t)addr, 0, 0 };
	uint8_t rx[5];
	int rc = xfer(tx, rx, sizeof(tx));

	if (rc == 0) {
		*val = rx[4];
	}
	return rc;
}

static uint16_t get_irq(void)
{
	uint8_t tx[4] = { OP_GET_IRQ_STATUS, 0, 0, 0 };
	uint8_t rx[4] = { 0 };

	if (xfer(tx, rx, sizeof(tx))) {
		return 0;
	}
	return (uint16_t)((rx[2] << 8) | rx[3]);
}

static int clear_irq(void)
{
	return CMD(OP_CLEAR_IRQ_STATUS, 0xFF, 0xFF);
}

static int standby(void)
{
	return CMD(OP_SET_STANDBY, 0x00);   /* STDBY_RC */
}

static int packet_params(uint8_t len)
{
	return CMD(OP_SET_PACKET_PARAMS,
		   (uint8_t)(PREAMBLE_BITS >> 8), (uint8_t)PREAMBLE_BITS,
		   PREAMBLE_DET_16,
		   SYNC_BITS,
		   0x00,            /* no address filtering */
		   0x01,            /* variable length */
		   len,
		   CRC_2_BYTE,
		   WHITENING_ON);
}

/* The RF switch, for boards that wire it to GPIOs rather than (or as well as)
 * DIO2. Called with the direction about to be used. */
static void front_end(bool rx, bool tx)
{
	if (s_rxen.port) {
		gpio_pin_set_dt(&s_rxen, rx);
	}
	if (s_txen.port) {
		gpio_pin_set_dt(&s_txen, tx);
	}
}

static int pins_init(void)
{
	if (s_pins_ready) {
		return 0;
	}
	if (!spi_is_ready_dt(&s_spi) || !gpio_is_ready_dt(&s_reset) ||
	    !gpio_is_ready_dt(&s_busy) || !gpio_is_ready_dt(&s_dio1)) {
		return -ENODEV;
	}
	gpio_pin_configure_dt(&s_reset, GPIO_OUTPUT_INACTIVE);
	gpio_pin_configure_dt(&s_busy, GPIO_INPUT);
	gpio_pin_configure_dt(&s_dio1, GPIO_INPUT);
	if (s_rxen.port) {
		gpio_pin_configure_dt(&s_rxen, GPIO_OUTPUT_INACTIVE);
	}
	if (s_txen.port) {
		gpio_pin_configure_dt(&s_txen, GPIO_OUTPUT_INACTIVE);
	}
	if (s_anten.port) {
		gpio_pin_configure_dt(&s_anten, GPIO_OUTPUT_ACTIVE);
	}
	gpio_init_callback(&s_dio1_cb, dio1_isr, BIT(s_dio1.pin));
	if (gpio_add_callback(s_dio1.port, &s_dio1_cb) < 0 ||
	    gpio_pin_interrupt_configure_dt(&s_dio1, GPIO_INT_EDGE_TO_ACTIVE) < 0) {
		return -ENODEV;
	}
	s_pins_ready = true;
	return 0;
}

/* ---- Public ------------------------------------------------------------ */

int sx1262_gfsk_set_tx_power(int8_t dbm)
{
	if (dbm > 22) dbm = 22;
	if (dbm < -9) dbm = -9;
	/* 0x04 = 200 µs ramp, as the target uses. */
	return CMD(OP_SET_TX_PARAMS, (uint8_t)dbm, 0x04);
}

int sx1262_gfsk_init(uint32_t freq_hz, int8_t tx_dbm)
{
	int rc = pins_init();

	if (rc) {
		LOG_ERR("radio pins or SPI bus not ready");
		return rc;
	}

	front_end(false, false);
	gpio_pin_set_dt(&s_reset, 1);
	k_msleep(2);
	gpio_pin_set_dt(&s_reset, 0);
	k_msleep(15);

	if (standby()) {
		/* BUSY never dropped: the most common reason is that the module
		 * is not there — a XIAO without its Wio-SX1262, say. */
		LOG_ERR("SX1262 did not answer after reset — is the radio fitted?");
		return -EIO;
	}

	rc = CMD(OP_SET_REGULATOR_MODE, USE_LDO ? 0x00 : 0x01);

#if HAS_TCXO
	/* Delay in 15.625 µs steps. */
	{
		uint32_t steps = (uint32_t)DT_PROP_OR(RADIO_NODE, tcxo_power_startup_delay_ms, 5) * 64u;

		rc |= CMD(OP_SET_DIO3_AS_TCXO, DT_PROP(RADIO_NODE, dio3_tcxo_voltage),
			  (uint8_t)(steps >> 16), (uint8_t)(steps >> 8), (uint8_t)steps);
	}
#endif
#if HAS_DIO2_SWITCH
	rc |= CMD(OP_SET_DIO2_AS_RF_SWITCH, 0x01);
#endif
	/* Calibrate everything — required again after the TCXO is switched in,
	 * or the PLL calibrates against the RC oscillator. */
	rc |= CMD(OP_CALIBRATE, 0x7F);
	k_msleep(5);

	/* Image calibration for the band — datasheet table 9-2, *not* the
	 * target's values. gdfu-bootloader's HAL sends D7 DB under a
	 * "430–440 MHz" comment and D7 D8 under "863–870"; the datasheet pairs
	 * are 6B 6F and D7 DB. Image calibration only sets image rejection, so
	 * neither end's choice can break the link, and there is no reason to
	 * copy a slip into the end we own. */
	if (freq_hz > 900000000u) {
		rc |= CMD(OP_CALIBRATE_IMAGE, 0xE1, 0xE9);
	} else if (freq_hz > 800000000u) {
		rc |= CMD(OP_CALIBRATE_IMAGE, 0xD7, 0xDB);
	} else {
		rc |= CMD(OP_CALIBRATE_IMAGE, 0x6B, 0x6F);
	}
	k_msleep(5);

	rc |= CMD(OP_SET_PACKET_TYPE, 0x00);   /* GFSK */

	uint32_t frf = (uint32_t)(((uint64_t)freq_hz << 25) / XTAL_HZ);

	rc |= CMD(OP_SET_RF_FREQUENCY, (uint8_t)(frf >> 24), (uint8_t)(frf >> 16),
		  (uint8_t)(frf >> 8), (uint8_t)frf);

	/* SX1262 high-power PA: paDutyCycle 4, hpMax 7, device 0, lut 1. */
	rc |= CMD(OP_SET_PA_CONFIG, 0x04, 0x07, 0x00, 0x01);
	rc |= sx1262_gfsk_set_tx_power(tx_dbm);

	uint32_t br = (uint32_t)((32ull * XTAL_HZ) / BITRATE_BPS);
	uint32_t fdev = (uint32_t)(((uint64_t)DEVIATION_HZ << 25) / XTAL_HZ);

	rc |= CMD(OP_SET_MODULATION_PARAMS,
		  (uint8_t)(br >> 16), (uint8_t)(br >> 8), (uint8_t)br,
		  PULSE_BT_0_5, RX_BW_187_2_KHZ,
		  (uint8_t)(fdev >> 16), (uint8_t)(fdev >> 8), (uint8_t)fdev);
	rc |= packet_params(0xFF);

	static const uint8_t sync[] = { 0x13, 0x37 };

	rc |= write_reg(REG_SYNC_WORD, sync, sizeof(sync));

	/* Errata 15.1: without bit 2 of 0x0889 the GFSK TX is undecodable. */
	uint8_t v = 0;

	rc |= read_reg(REG_TX_MODULATION, &v);
	v |= 0x04;
	rc |= write_reg(REG_TX_MODULATION, &v, 1);

	/* Boosted RX gain on every board, as the target does — devicetree's
	 * rx-boosted is a power trade the target has already made for us, and
	 * the link is only as good as its weaker end. */
	ARG_UNUSED(RX_BOOSTED);
	v = 0x96;
	rc |= write_reg(REG_RX_GAIN, &v, 1);

	rc |= CMD(OP_SET_BUFFER_BASE_ADDR, 0x00, 0x00);
	rc |= CMD(OP_SET_DIO_IRQ_PARAMS,
		  (uint8_t)(IRQ_MASK >> 8), (uint8_t)IRQ_MASK,     /* irq mask */
		  (uint8_t)(IRQ_MASK >> 8), (uint8_t)IRQ_MASK,     /* -> DIO1 */
		  0x00, 0x00, 0x00, 0x00);
	rc |= clear_irq();

	if (rc) {
		LOG_ERR("SX1262 configuration failed");
		return -EIO;
	}
	LOG_INF("SX1262 GFSK ready: %u.%03u MHz, %d dBm", freq_hz / 1000000u,
		(freq_hz / 1000u) % 1000u, tx_dbm);
	return 0;
}

int sx1262_gfsk_send(const uint8_t *buf, size_t len, uint32_t timeout_ms)
{
	uint8_t b[2 + 255];

	if (len == 0 || len > 255) {
		return -EINVAL;
	}
	int rc = standby();

	rc |= packet_params((uint8_t)len);
	rc |= clear_irq();
	b[0] = OP_WRITE_BUFFER;
	b[1] = 0x00;
	memcpy(&b[2], buf, len);
	rc |= xfer(b, NULL, 2 + len);
	if (rc) {
		return -EIO;
	}

	front_end(false, true);
	k_sem_reset(&s_irq);
	if (CMD(OP_SET_TX, 0x00, 0x00, 0x00)) {   /* no chip timeout; ours below */
		front_end(false, false);
		return -EIO;
	}

	int64_t until = k_uptime_get() + timeout_ms;

	for (;;) {
		int64_t left = until - k_uptime_get();

		if (left <= 0) {
			break;
		}
		k_sem_take(&s_irq, K_MSEC(MIN(left, 20)));
		/* Polled as well as interrupted: an edge lost while the line was
		 * already high would otherwise cost the whole timeout. */
		if (gpio_pin_get_dt(&s_dio1) > 0 || (get_irq() & IRQ_TX_DONE)) {
			clear_irq();
			standby();
			front_end(false, false);
			return 0;
		}
	}
	standby();
	front_end(false, false);
	return -ETIMEDOUT;
}

int sx1262_gfsk_recv(uint8_t *buf, size_t cap, uint32_t timeout_ms, int8_t *rssi)
{
	int rc = standby();

	rc |= packet_params(0xFF);
	rc |= clear_irq();
	if (rc) {
		return -EIO;
	}
	front_end(true, false);
	k_sem_reset(&s_irq);
	atomic_clear(&s_cancel);
	/* Continuous RX: after a bad-CRC packet the chip keeps listening, so
	 * dropping one costs nothing but the frame. */
	if (CMD(OP_SET_RX, 0xFF, 0xFF, 0xFF)) {
		front_end(false, false);
		return -EIO;
	}

	int64_t until = k_uptime_get() + timeout_ms;
	int ret = -EAGAIN;

	for (;;) {
		if (atomic_get(&s_cancel)) {
			ret = -ECANCELED;
			break;
		}
		int64_t left = until - k_uptime_get();

		if (left <= 0) {
			break;
		}
		k_sem_take(&s_irq, K_MSEC(MIN(left, 50)));
		if (gpio_pin_get_dt(&s_dio1) <= 0) {
			continue;
		}
		uint16_t irq = get_irq();

		clear_irq();
		if (!(irq & IRQ_RX_DONE) || (irq & IRQ_CRC_ERR)) {
			continue;   /* PHY CRC failed: never a frame */
		}

		uint8_t st_tx[4] = { OP_GET_RX_BUFFER_STATUS, 0, 0, 0 };
		uint8_t st_rx[4] = { 0 };

		if (xfer(st_tx, st_rx, sizeof(st_tx))) {
			ret = -EIO;
			break;
		}
		uint8_t plen = st_rx[2];
		uint8_t start = st_rx[3];

		if (plen == 0 || plen > cap) {
			continue;   /* not a GDFU frame either way */
		}
		if (rssi) {
			uint8_t ps_tx[5] = { OP_GET_PACKET_STATUS, 0, 0, 0, 0 };
			uint8_t ps_rx[5] = { 0 };

			/* GFSK layout: status, RxStatus, RssiSync, RssiAvg. */
			*rssi = xfer(ps_tx, ps_rx, sizeof(ps_tx)) ? 0
				: (int8_t)(-(int)ps_rx[3] / 2);
		}

		static uint8_t rb_tx[3 + 255];
		static uint8_t rb_rx[3 + 255];

		memset(rb_tx, 0, 3u + plen);
		rb_tx[0] = OP_READ_BUFFER;
		rb_tx[1] = start;
		if (xfer(rb_tx, rb_rx, 3u + plen)) {
			ret = -EIO;
			break;
		}
		memcpy(buf, &rb_rx[3], plen);
		ret = plen;
		break;
	}
	standby();
	front_end(false, false);
	return ret;
}

void sx1262_gfsk_cancel(void)
{
	atomic_set(&s_cancel, 1);
	k_sem_give(&s_irq);
}

void sx1262_gfsk_sleep(void)
{
	if (!s_pins_ready) {
		return;
	}
	front_end(false, false);
	(void)CMD(OP_SET_SLEEP, 0x00);   /* cold start: config is not retained */
}
