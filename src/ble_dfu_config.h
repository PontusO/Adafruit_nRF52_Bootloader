#ifndef BLE_DFU_CONFIG_H_
#define BLE_DFU_CONFIG_H_

//--------------------------------------------------------------------+
// BLE DFU transport tuning knobs.
//
// Both src/main.c (SoftDevice / BLE stack configuration) and
// lib/sdk11/components/libraries/bootloader_dfu/dfu_transport_ble.c
// (the DFU service implementation and MTU exchange handler) include
// this header so that the two sides stay in sync. Previously each
// file kept its own private #define and a comment reminding the
// reader to update both -- which is exactly the kind of thing you
// forget until the symptom is half the throughput you expect.
//
// Any value can be overridden at compile time by predefining the
// macro through CFLAGS (e.g. in a board.mk) before this header is
// reached.
//--------------------------------------------------------------------+

// Maximum ATT MTU the bootloader will negotiate with the DFU host.
//
// The legacy value is 23 (smallest ATT MTU, 20-byte payload). The
// S132 / S140 SoftDevices accept up to 247. Raising this is the
// single largest throughput win available for BLE DFU, but to
// actually benefit:
//   - The host must request a larger MTU after connecting
//     (sd_ble_gattc_exchange_mtu_request on a central, or
//     BleClient.requestMtu(...) on Android).
//   - Data Length Extension (DLE) needs to be enabled on the link,
//     otherwise the larger ATT PDU is fragmented into 27-byte LL
//     PDUs and most of the gain is lost.
//   - The SoftDevice's RAM footprint grows with the MTU. sd_ble_enable
//     reports the new minimum via its in/out ram_start argument; the
//     linker script's RAM_START / RAM_SIZE must already accommodate
//     it or the SD silently runs with stale config.
#ifndef BLEGATT_ATT_MTU_MAX
#define BLEGATT_ATT_MTU_MAX             247
#endif

// Maximum ATT write payload at the negotiated MTU. ATT_WRITE_REQ /
// WRITE_CMD carry a 3-byte header, so the body is MTU - 3. Used as the
// max_len of the DFU GATT characteristics in ble_dfu.c; without lifting
// it in lockstep with BLEGATT_ATT_MTU_MAX the SoftDevice rejects any
// larger write even after a successful MTU exchange.
#define BLE_DFU_ATT_PAYLOAD_MAX         (BLEGATT_ATT_MTU_MAX - 3)

// Connection event length, in 1.25 ms slots. Caps how long the radio
// is allowed to transmit/receive within a single connection event
// before it has to release the link. The Nordic default of 6 (7.5 ms)
// barely fits three of the new MTU-247 / DLE-251 PDUs (~2.1 ms each
// at 1M PHY), so most of the throughput win from the larger MTU is
// lost to inter-event gaps. 24 (30 ms) leaves room for ~14 PDUs per
// event, which is the regime CLAUDE.md and Nordic recommend for DFU.
//
// This is safe to keep large in the bootloader: only one connection
// is ever active (the DFU host), and nothing else is contending for
// the radio while DFU is in progress.
#ifndef BLEGAP_EVENT_LENGTH
#define BLEGAP_EVENT_LENGTH             24
#endif

#endif // BLE_DFU_CONFIG_H_
