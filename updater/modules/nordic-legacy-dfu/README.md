# Nordic Legacy DFU client for Zephyr

A C++ client for Nordic's **Legacy DFU** protocol (nRF5 SDK 4.3–11), ported
from the Android DFU Library. It sends the same op-code sequence as the
Android library. It also uses the same fallback chain and the same failure
handling. The [deviations](#deviations-from-the-android-library) are listed
below.

- **Implemented:** Legacy DFU, and the Legacy buttonless jump (`[01 04]` on
  the legacy control point).
- **Not implemented:** Secure DFU, the SDK 12+ buttonless services, and ZIP
  or Intel HEX parsing.
- **Your application handles** scanning, connecting and reconnecting. Pass
  in a connected `bt_conn`.

## Using it

```cpp
#include "nordic_dfu/legacy_dfu.hpp"
using namespace nordic::dfu;

MemoryStream image(fw_bytes, fw_len);
MemoryStream init_packet(dat_bytes, dat_len);   // the .dat from the package

Firmware firmware;
firmware.type        = IMAGE_APPLICATION;
firmware.image       = &image;
firmware.init_packet = &init_packet;

Parameters params;            // defaults mirror Android's DfuServiceInitiator
LegacyDfuClient client;
Report report = client.run(conn, firmware, params);
```

- `run()` blocks for the whole transfer. Call it from your own thread, never
  from the Bluetooth RX thread or a GATT callback.
- `abort()` from another thread ends the run with `Result::Aborted`.
- `detect()` discovers the service and reports the peer's mode
  (`ApplicationButtonless`, `Bootloader` or `Unsupported`) without starting
  a transfer. `run()` does the same itself.
- `set_observer()` reports state changes and progress.

### What to do with the result

A complete update can take more than one connection. After some results you
must reconnect and call `run()` again:

| `Result` | what to do |
|---|---|
| `Success` | Done. The target is rebooting into the new image. |
| `JumpedToBootloader` | The peer was an application and is now rebooting into its bootloader. Rescan, reconnect and call `run()` again. If `Report::address_may_change` is set, look for the bootloader at address + 1. SDK 6.1 targets do this. |
| `ApplicationPending` | The SoftDevice/bootloader part was delivered, but the target would not take the application in the same connection. Reconnect and call `run()` with `IMAGE_APPLICATION` only. |
| `RestartRequired` | The target reported `INVALID STATE` because an earlier upload was interrupted. A Reset was sent. Reconnect and call `run()` again. |
| anything else | This attempt failed. For `RemoteError`, `Report::remote` holds the target's status byte. |

### Firmware sources

- `Stream` is the byte source.
  - `MemoryStream` covers RAM and memory-mapped flash.
  - For a file or an external chip, implement `Stream` yourself. The updater
    reads straight from a ZIP on LittleFS this way.
- `ConcatStream` presents a SoftDevice and a bootloader as one image. Give
  their sizes separately:

```cpp
ConcatStream combined(&softdevice, &bootloader);
firmware.type             = IMAGE_SOFT_DEVICE_BOOTLOADER | IMAGE_APPLICATION;
firmware.image            = &combined;
firmware.softdevice_size  = softdevice.size();
firmware.bootloader_size  = bootloader.size();
firmware.application_size = 0;
```

## The protocol

The Control Point is `0x1531`, the Packet characteristic `0x1532` and DFU
Version `0x1534`.

```
                    Control Point                 Packet
  discover, read DFU Version, exchange MTU, enable notifications

  version 1, or version 0 with more than 3 services (an application):
      [01 04] ─────────────────────────►          (target reboots)

  otherwise (bootloader):
      [01 <type>] ─────────────────────►
                                                  sd/bl/app sizes, 3 × u32le ──►
      ◄────────────────────── [10 01 <status>]
      [02 00] ─────────────────────────►
                                                  init packet ──►
      [02 01] ─────────────────────────►
      ◄────────────────────── [10 02 <status>]
      [08 <prn u16le>] ────────────────►          (no response)
      [03] ────────────────────────────►
                                                  firmware, MTU-sized ──►
      ◄────────────────────── [11 <received u32le>]   every <prn> packets
      ◄────────────────────── [10 03 <status>]
      [04] ────────────────────────────►          validate
      ◄────────────────────── [10 04 <status>]
      [05] ────────────────────────────►          activate and reset
```

### Flow control, and why there is no resume

- One packet write is outstanding at a time. The next one goes when the host
  reports the previous one sent, or when a due receipt arrives.
- "Sent" means the controller took the buffer, not that the peer received
  it. With Data Length Extension, several packets can leave in one
  connection event.
- A receipt is checked **before** end-of-image, so a last packet that lands
  on a receipt boundary is acknowledged before the upload counts as
  complete. The Java does the same.
- **There is no retransmit or resume.** Data packets carry no offset, so a
  gap mid-burst looks the same as a gap at the end. Resuming from the
  receipt's byte count writes good data after bad.
  - A lost packet shows up as `OPERATION FAILED` or a validation failure.
  - The fix is to resend the whole image, with slower pacing.

### Pacing

Legacy bootloaders erase a 4 KB page lazily, on the first write into it.
They buffer arrivals in an **8-slot ring** during the ~85–100 ms erase. A
fast Zephyr central overruns that ring, which Android's slower stack never
did. These `Parameters` fields control pacing; all default to 0 (off), as in
the Java:

| field | effect |
|---|---|
| `packet_interval_us` | minimum gap between Packet writes |
| `erase_page_size` | the target's page size (4096 on nRF51/52). When set, the client pauses after the packet that enters a new page, instead of pacing every packet as if it were that one |
| `erase_pause_us` | how long that pause is; it should cover the erase (~100000 on nRF52) |
| `erase_inflight_packets` | packets sent into the erase before pausing. Use 2–3 at most; 6 fails, because the ring is not empty when the next erase starts |

- Measured on a RAK4631, page-aware pacing gives ~23 KB/s, against ~12 KB/s
  for uniform pacing.
- The values the updater ships, per SoC, are in `updater/src/dfu_tuning.h`.

The other `Parameters`:

| field | default | notes |
|---|---|---|
| `packets_before_notification` | 12 | PRN interval, 0 = off. Forced on and clamped to 10 for pre-SDK-7 bootloaders, as Android does. A receipt is sent when the target buffers a packet, so PRN is not flow control |
| `mtu` | 517 | 0 skips the exchange. Payload is `min(ATT_MTU - 3, CONFIG_NORDIC_LEGACY_DFU_MAX_PACKET_SIZE)` |
| `assume_dfu_mode` | false | Android's `setForceDfu()` |
| `operation_timeout_ms` | 0 | 0 waits forever, as the Java does. Set it on a headless device |

## Deviations from the Android library

1. **No exceptions.** Zephyr builds with `-fno-exceptions`, so each step
   returns a `Failure` and the driver stops at the first one. The control
   flow is the same.
2. **`-ENOMEM` on a packet write is retried.** Zephyr refuses a write when no
   TX buffer is free; Android never does. The client retries
   `CONFIG_NORDIC_LEGACY_DFU_TX_RETRY_COUNT` times, `..._DELAY_MS` apart.
3. **MTU.** `bt_gatt_exchange_mtu()` offers `CONFIG_BT_L2CAP_TX_MTU`; you
   cannot ask for a specific value. `Parameters::mtu` only switches the
   exchange on or off.
4. **Timeouts.** GATT operations (discovery, subscribe, read, a single write)
   time out after `CONFIG_NORDIC_LEGACY_DFU_GATT_TIMEOUT_MS`. Protocol
   responses wait forever unless `operation_timeout_ms` is set.
5. **Reset on a file error.** The Java sends no Reset when reading the file
   fails; its next attempt then gets `INVALID STATE` and recovers. This
   client sends the Reset at once and reaches the same state one connection
   sooner.
6. **Image size when the application is dropped.** If a target refuses a
   combined (SD/BL)+App update, the Java stops yielding the application but
   never shrinks its image size, so the upload stalls until the link drops.
   This client truncates the image to `softdevice_size + bootloader_size`.

Everything else follows the Java:

- the order of operations;
- the `NOT SUPPORTED` fallback chain;
- the DFU v1 downgrade;
- the PRN clamp;
- the `INVALID STATE` reset;
- the version-5 init packet requirement;
- the Reset before terminating;
- not disconnecting after Activate.

## Rules for changing it

- **Every structure handed to the Bluetooth host must outlive the
  connection,** by up to ATT's 30 s timeout. This covers the subscribe,
  discover, read, write and MTU params. They live in `GattLink`, which has
  **static storage** (`Session::link_`). Never put them in a stack frame, and
  never `memset` params the host may still hold. Both mistakes crashed the
  updater with `pc=0` in `BT RX WQ` (Traps 17 and 17b in the updater's
  notes).
- **Subscribe with `BT_GATT_SUBSCRIBE_FLAG_VOLATILE`.** Without it, once the
  peer is bonded Zephyr keeps the subscription after disconnect, and the next
  subscribe fails with `-EBUSY` until reboot (Trap 18).
- `web/test/dfu-loop.test.mjs` (repo root) checks both rules.

## Configuration

| Kconfig | default | |
|---|---|---|
| `NORDIC_LEGACY_DFU` | n | Enable the client. Needs `BT_CENTRAL` and `BT_GATT_CLIENT` |
| `NORDIC_LEGACY_DFU_MAX_PACKET_SIZE` | 20 | Upper bound on a Packet write, and the size of the static buffer. 20 suits every legacy bootloader (MTU 23 before SDK 14.1). The updater raises it to 244 |
| `NORDIC_LEGACY_DFU_GATT_TIMEOUT_MS` | 15000 | GATT operation timeout |
| `NORDIC_LEGACY_DFU_TX_RETRY_COUNT` | 200 | retries when no TX buffer is free |
| `NORDIC_LEGACY_DFU_TX_RETRY_DELAY_MS` | 5 | delay between those retries |
| `NORDIC_LEGACY_DFU_LOG_LEVEL` | INF | log module `nordic_dfu` |

## Building

In the updater:

- The updater adds this module in `updater/CMakeLists.txt`:

  ```cmake
  list(APPEND ZEPHYR_EXTRA_MODULES ${CMAKE_CURRENT_SOURCE_DIR}/modules/nordic-legacy-dfu)
  ```

- `prj.conf` enables it with `CONFIG_NORDIC_LEGACY_DFU=y`, along with
  `CONFIG_CPP`.
- The app's `project()` needs `CXX` in `LANGUAGES`.

The sample in `samples/legacy_dfu` builds on its own:

```
west build -b <board> updater/modules/nordic-legacy-dfu/samples/legacy_dfu -- \
    -DZEPHYR_EXTRA_MODULES=$PWD/updater/modules/nordic-legacy-dfu
```

It scans for a peer advertising the Legacy DFU service, connects, and
handles all four continuation results.

- **Language:** C++11 or later. The library needs no exceptions, RTTI, heap
  or standard library.
- **Size:** about 9 KB of text on Cortex-M4 at `-Os`.
- **Stack:** `MAX_PACKET_SIZE` bytes for the session buffer.
