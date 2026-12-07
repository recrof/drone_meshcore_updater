/*
 * The transport table. See dfu_transport.h for the interface.
 *
 * A plain array, not a Zephyr iterable section: the order here is the order
 * the runner scans in, and an ordering that matters should be readable in one
 * place rather than assembled by the linker from whatever happens to be
 * compiled in.
 */

#include "dfu_transport.h"

static const struct dfu_transport *const s_transports[] = {
#ifdef CONFIG_APP_BLE_DFU
	/* Off on the LoRa boards, which are GDFU updaters by intent — see
	 * APP_BLE_DFU in updater/Kconfig for what that buys. */
	&dfu_transport_ble,
#endif
#ifdef CONFIG_WIFI
	/* ESP32 builds only — no nRF part has a WiFi radio. Second in the
	 * table and therefore second in the scan order: BLE names arrive in
	 * the advertisement and cost nothing to reject, while identifying a
	 * WiFi target means associating with it first. */
	&dfu_transport_wifi_elegantota,
#endif
#ifdef CONFIG_APP_GDFU
	/* Boards with an SX1262 only. Last, and it does not matter much: it
	 * listens in the background for the whole search (see `arm` in
	 * dfu_transport.h), so its place in the rotation decides only which
	 * of two simultaneously-audible targets wins — and a Bluetooth one is
	 * the faster transfer by a wide margin. */
	&dfu_transport_gdfu,
#endif
};

const struct dfu_transport *const *dfu_transport_list(size_t *count)
{
	*count = ARRAY_SIZE(s_transports);
	return s_transports;
}
