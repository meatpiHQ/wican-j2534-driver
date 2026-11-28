/*
 * SPDX-License-Identifier: GPL-3.0-only
 * Copyright (C) 2026 MeatPi Electronics
 *
 * This file is part of the WiCAN J2534 PassThru driver, free software
 * under the GNU General Public License, version 3: see LICENSE.
 * It comes with NO WARRANTY and is used AT YOUR OWN RISK. The warranty
 * and liability terms in DISCLAIMER.txt are part of the licence
 * (additional terms, GPL section 7).
 */

/*
 * wican_ble_priv.h: what the two files of the Bluetooth LE transport
 * share. wican_ble.cpp has the worker thread, the receive ring and the
 * calls of wican_ble.h; wican_ble_open.cpp has the open (the radio, the
 * paired device, the link, the layout, the subscribe) and its texts.
 * Every function declared here runs on the worker thread, but say() and
 * rx_kill(), which any thread may call.
 */
#ifndef WICAN_BLE_PRIV_H
#define WICAN_BLE_PRIV_H

#define NOMINMAX
#include "wican_ble.h"

#include <windows.h>

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>

#include <memory>
#include <string>

namespace ble {

using namespace winrt::Windows::Devices::Bluetooth;
using namespace winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementWatcher;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEScanningMode;
using winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementReceivedEventArgs;
using winrt::Windows::Devices::Radios::RadioState;
using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::Storage::Streams::DataWriter;

constexpr int BLE_RX_CAP = 256 * 1024;
constexpr int BLE_SCAN_MS = 8000;
constexpr int BLE_LINK_MS = 8000;        /* the link of a paired device in range: 0.6 to 1.5 s */
constexpr int BLE_SUBSCRIBE_TRIES = 6;   /* of 20 opens, 2 needed the 3rd */
constexpr int BLE_CHUNK_MIN = 20;
constexpr int BLE_CHUNK_MAX = 490;
constexpr DWORD BLE_OPEN_WAIT_MS = 60000; /* longer than the open's own waits added up */
constexpr DWORD BLE_CLOSE_WAIT_MS = 5000;
constexpr uint32_t E_RADIO_NOT_READY = 0x800710DF;   /* Bluetooth is switched off */

/* PassThruGetLastError texts: 255 characters at most (the DLL's buffer). */
constexpr char ERR_NO_ADDR[] =
    "Bluetooth address is not set (registry BleAddress or WICAN_J2534_BLE)";
constexpr char ERR_BAD_ADDR[] =
    "Bluetooth address must look like AA:BB:CC:DD:EE:FF";
constexpr char ERR_RADIO_OFF[] =
    "Bluetooth is switched off on this PC. Switch it on in the Windows settings, then open again.";
constexpr char ERR_NO_RADIO[] =
    "This PC has no Bluetooth adapter that Windows can use for Bluetooth LE.";
constexpr char ERR_NAME_NOT_SEEN[] =
    "No WiCAN with that Bluetooth name answered within 8 seconds. Is it in range, with Bluetooth "
    "on, and not connected to a phone?";
constexpr char ERR_UNPAIRED[] =
    "The WiCAN is not paired with this PC. Pair it with the WiCAN J2534 Configurator, then open "
    "again.";
constexpr char ERR_NO_LINK[] =
    "The WiCAN is paired but does not answer: out of range, without power, Bluetooth off on the "
    "WiCAN, or connected to another device (a phone?).";
constexpr char ERR_BUSY[] =
    "Another program on this PC holds the WiCAN's Bluetooth connection: a J2534 tool that is "
    "still running, or one that closed in the last 20 seconds (Windows keeps the link that "
    "long). Close it or wait, then open again.";
constexpr char ERR_NO_J2534[] =
    "The WiCAN does not offer J2534 over Bluetooth. Switch its J2534 server on (it restarts). If "
    "it is on: this PC was paired before that, so remove the WiCAN from the Bluetooth devices of "
    "Windows and pair it again.";
constexpr char ERR_REFUSED[] =
    "The WiCAN refused the paired link (was it reset to factory settings since?). Remove the "
    "WiCAN from the Bluetooth devices of Windows and pair it again.";
constexpr char ERR_WORKER[] =
    "BLE transport failed to start its worker thread";
constexpr char ERR_NO_ANSWER[] =
    "Bluetooth did not answer in time. Open again; if it repeats, switch this PC's Bluetooth off "
    "and on.";

/* the link and what hangs on it (wican_ble.cpp) */
extern volatile LONG g_link_up;
extern volatile LONG g_chunk;
extern BluetoothLEDevice g_device;
extern GattSession g_session;
extern GattCharacteristic g_fff5;
extern GattCharacteristic g_fff6;
extern winrt::event_token g_tok_rx;
extern winrt::event_token g_tok_conn;
extern winrt::event_token g_tok_mtu;
extern int g_first_write;

void say(const char *fmt, ...);
void set_ble_err(char *err, int err_len, const char *msg);
void rx_kill(void);
void rx_reset(void);
void rx_push_ibuffer(winrt::Windows::Storage::Streams::IBuffer const& buffer);
LONG chunk_from_pdu(uint16_t pdu);
void release_link(void);

/* the open (wican_ble_open.cpp). open_threw: what an exception out of
 * do_open means for the caller. */
int do_open(const char *address, const char *name, char *err, int err_len);
void open_threw(uint32_t code, char *err, int err_len);

} /* namespace ble */

#endif /* WICAN_BLE_PRIV_H */
