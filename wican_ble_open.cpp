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
 * The open of the Bluetooth LE transport, on the worker thread of
 * wican_ble.cpp. What it does, and why (each line measured on a
 * WiCAN PRO with Windows 11 and an Intel adapter, 2026-11-29):
 *   - The layout is read the way Windows remembers it for the paired
 *     device (BluetoothCacheMode::Cached). Asking the device again
 *     (Uncached) for the service or a characteristic by its UUID is
 *     refused for a paired WiCAN with 0x80070016, every time.
 *   - Windows remembers the layout it saw when the device was paired and
 *     the WiCAN does not tell it of a change. FFF5 and FFF6 exist only
 *     while the J2534 server is on, so a PC that paired before that does
 *     not see them until the pairing is removed and made again. The error
 *     text says so; no rediscovery from here cures it.
 *   - The first operation on a link that is still being set up comes back
 *     "unreachable" or cancelled. So the open waits for the link, and the
 *     subscribe is tried again.
 *   - After a close Windows may keep the link and the service for the
 *     program that had them: under 3 s in one state of the test PC, about
 *     20 s in another (refused at 6, 10 and 15 s, given at 25 s). One
 *     program that closes and opens again is not affected (8 of 8 at
 *     once); a second program inside that time is answered "access
 *     denied", which is what the "another program" text is for.
 *   - The connection interval is left to Windows (37.5 ms with the
 *     WiCAN's own request for 20 to 40 ms: a UDS request is answered in
 *     225 ms). The short interval Windows 11 gives an application on
 *     request (BluetoothLEPreferredConnectionParameters, ThroughputOptimized)
 *     brought 90 ms, 30 requests twice each way. Not taken yet: the 20 s
 *     state above was first seen in the run after it went in, and the PC
 *     could not be brought back to the short state to try it alone.
 *   - Every step and its result go to the driver's log: the last-error
 *     text names the cause, the log shows the step.
 */

#include "wican_ble_priv.h"

namespace ble {

static const char *g_step = "";  /* where the open is, for the log line of a failure */

/* An open that ends here: the text for the application, the link let go. */
static int fail_open(char *err, int err_len, const char *text)
{
    set_ble_err(err, err_len, text);
    release_link();
    rx_kill();
    return 0;
}

/* 1: Bluetooth is there and on. A PC whose radio cannot be asked passes:
 * the open then fails at the step that needs it. */
static int radio_ready(char *err, int err_len)
{
    try {
        auto adapter = BluetoothAdapter::GetDefaultAsync().get();
        if (!adapter || !adapter.IsLowEnergySupported()) {
            say("open: no Bluetooth LE adapter on this PC");
            set_ble_err(err, err_len, ERR_NO_RADIO);
            return 0;
        }
        auto radio = adapter.GetRadioAsync().get();
        if (radio && radio.State() != RadioState::On) {
            say("open: this PC's Bluetooth radio is off (state %d)", (int)radio.State());
            set_ble_err(err, err_len, ERR_RADIO_OFF);
            return 0;
        }
    } catch (winrt::hresult_error const& e) {
        say("open: the radio state could not be read (0x%08X), going on", (unsigned)e.code());
    }
    return 1;
}

static int scan_for_name(const char *name, uint64_t *out, char *err, int err_len)
{
    int nw = MultiByteToWideChar(CP_UTF8, 0, name, -1, NULL, 0);
    if (nw <= 1) {
        set_ble_err(err, err_len, ERR_NO_ADDR);
        return 0;
    }
    std::wstring want((size_t)nw - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name, -1, &want[0], nw);

    /* Shared with the callback: one that is still running when the scan
     * ends keeps the state alive. */
    struct hit_t {
        CRITICAL_SECTION cs;
        HANDLE ev;
        uint64_t addr;
        int got;
        std::wstring want;
        hit_t() : ev(CreateEventA(NULL, TRUE, FALSE, NULL)), addr(0), got(0)
        {
            InitializeCriticalSection(&cs);
        }
        ~hit_t()
        {
            if (ev) CloseHandle(ev);
            DeleteCriticalSection(&cs);
        }
    };
    auto hit = std::make_shared<hit_t>();
    hit->want = want;
    if (!hit->ev) {
        set_ble_err(err, err_len, ERR_WORKER);
        return 0;
    }

    BluetoothLEAdvertisementWatcher watcher;
    watcher.ScanningMode(BluetoothLEScanningMode::Active);
    auto token = watcher.Received([hit](auto const&,
            BluetoothLEAdvertisementReceivedEventArgs const& args) {
        try {
            auto local = args.Advertisement().LocalName();
            if (local.empty()) return;
            if (_wcsicmp(local.c_str(), hit->want.c_str()) != 0) return;
            EnterCriticalSection(&hit->cs);
            if (!hit->got) {
                hit->addr = args.BluetoothAddress();
                hit->got = 1;
                SetEvent(hit->ev);
            }
            LeaveCriticalSection(&hit->cs);
        } catch (...) {
        }
    });

    watcher.Start();    /* Bluetooth off throws here: the worker turns that into its text */
    WaitForSingleObject(hit->ev, BLE_SCAN_MS);
    try { watcher.Stop(); } catch (...) {}
    try { watcher.Received(token); } catch (...) {}

    int ok = 0;
    EnterCriticalSection(&hit->cs);
    if (hit->got) { *out = hit->addr; ok = 1; }
    LeaveCriticalSection(&hit->cs);
    say("open: scan for the name '%s': %s", name, ok ? "seen" : "not seen in 8 s");
    if (!ok) set_ble_err(err, err_len, ERR_NAME_NOT_SEEN);
    return ok;
}

/* The first operation on a link that is still coming up is answered
 * "unreachable" at once, so the open waits for the link itself. */
static int wait_link(void)
{
    DWORD t0 = GetTickCount();
    while (g_device.ConnectionStatus() != BluetoothConnectionStatus::Connected
           && GetTickCount() - t0 < (DWORD)BLE_LINK_MS)
        Sleep(50);
    int up = g_device.ConnectionStatus() == BluetoothConnectionStatus::Connected;
    say("open: link %s after %lu ms", up ? "up" : "NOT up", (unsigned long)(GetTickCount() - t0));
    return up;
}

/* One characteristic of the service, as Windows remembers the layout. */
static int find_chr(GattDeviceService const& service, uint16_t id, GattCharacteristic& out,
                    char *err, int err_len)
{
    auto res = service.GetCharacteristicsForUuidAsync(
        BluetoothUuidHelper::FromShortId(id), BluetoothCacheMode::Cached).get();
    auto st = res.Status();
    unsigned n = st == GattCommunicationStatus::Success ? res.Characteristics().Size() : 0;
    say("open: characteristic %04X: status %d, %u found", id, (int)st, n);
    if (st == GattCommunicationStatus::AccessDenied) return fail_open(err, err_len, ERR_BUSY);
    if (st != GattCommunicationStatus::Success) return fail_open(err, err_len, ERR_NO_LINK);
    if (n == 0) return fail_open(err, err_len, ERR_NO_J2534);
    out = res.Characteristics().GetAt(0);
    return 1;
}

int do_open(const char *address, const char *name, char *err, int err_len)
{
    err[0] = 0;
    release_link();
    rx_kill();

    g_step = "radio";
    if (!radio_ready(err, err_len)) return 0;

    g_step = "address";
    unsigned long long addr = 0;
    if (address && address[0]) {
        if (!wican_ble_parse_address(address, &addr)) {
            set_ble_err(err, err_len, ERR_BAD_ADDR);
            return 0;
        }
    } else if (!name || !name[0]) {
        set_ble_err(err, err_len, ERR_NO_ADDR);
        return 0;
    } else {
        uint64_t seen = 0;
        if (!scan_for_name(name, &seen, err, err_len)) return 0;
        addr = seen;
    }

    g_step = "device";
    g_device = BluetoothLEDevice::FromBluetoothAddressAsync(addr).get();
    int paired = 0;
    if (g_device) paired = g_device.DeviceInformation().Pairing().IsPaired() ? 1 : 0;
    say("open: %012llX: %s", addr,
        !g_device ? "Windows knows no such device" : paired ? "paired" : "known, NOT paired");
    if (!paired) return fail_open(err, err_len, ERR_UNPAIRED);

    g_step = "session";
    g_session = GattSession::FromDeviceIdAsync(g_device.BluetoothDeviceId()).get();
    if (!g_session) return fail_open(err, err_len, ERR_NO_LINK);
    g_session.MaintainConnection(true);

    g_step = "link";
    if (!wait_link()) return fail_open(err, err_len, ERR_NO_LINK);

    g_step = "service";
    auto svc_res = g_device.GetGattServicesForUuidAsync(
        BluetoothUuidHelper::FromShortId(0xFFF0), BluetoothCacheMode::Cached).get();
    auto sst = svc_res.Status();
    unsigned nsvc = sst == GattCommunicationStatus::Success ? svc_res.Services().Size() : 0;
    say("open: service FFF0: status %d, %u found", (int)sst, nsvc);
    if (sst == GattCommunicationStatus::AccessDenied) return fail_open(err, err_len, ERR_BUSY);
    if (sst != GattCommunicationStatus::Success) return fail_open(err, err_len, ERR_NO_LINK);
    if (nsvc == 0) return fail_open(err, err_len, ERR_NO_J2534);
    auto service = svc_res.Services().GetAt(0);

    g_step = "characteristics";
    if (!find_chr(service, 0xFFF5, g_fff5, err, err_len)) return 0;
    if (!find_chr(service, 0xFFF6, g_fff6, err, err_len)) return 0;

    /* The size Windows reports right after the connect is often still the
     * default 23: the event brings the negotiated one. */
    uint16_t pdu = 23;
    try { pdu = g_session.MaxPduSize(); } catch (...) { pdu = 23; }
    InterlockedExchange(&g_chunk, chunk_from_pdu(pdu));
    g_tok_mtu = g_session.MaxPduSizeChanged([](GattSession const& sender, IInspectable const&) {
        try {
            InterlockedExchange(&g_chunk, chunk_from_pdu(sender.MaxPduSize()));
        } catch (...) {
        }
    });

    rx_reset();
    g_tok_rx = g_fff5.ValueChanged([](GattCharacteristic const&,
                                      GattValueChangedEventArgs const& args) {
        rx_push_ibuffer(args.CharacteristicValue());
    });

    /* The subscribe is the first exchange with the device. Windows may
     * still be taking down the link of the application that had the WiCAN
     * a few seconds ago: the write then ends "unreachable" or is cancelled
     * (0x800704C7, six opens in twenty that followed a close by 3 s). The
     * link comes back by itself, so wait for it and ask again. */
    g_step = "subscribe";
    auto cst = GattCommunicationStatus::Unreachable;
    int att_error = -1;
    for (int attempt = 1; attempt <= BLE_SUBSCRIBE_TRIES; attempt++) {
        uint32_t threw = 0;
        att_error = -1;
        try {
            auto wr = g_fff5.WriteClientCharacteristicConfigurationDescriptorWithResultAsync(
                GattClientCharacteristicConfigurationDescriptorValue::Indicate).get();
            cst = wr.Status();
            if (cst == GattCommunicationStatus::ProtocolError && wr.ProtocolError())
                att_error = (int)wr.ProtocolError().Value();
        } catch (winrt::hresult_error const& e) {
            threw = (uint32_t)e.code();
            cst = GattCommunicationStatus::Unreachable;
        }
        say("open: subscribe to FFF5, attempt %d: status %d, ATT error %d, Windows error 0x%08X",
            attempt, (int)cst, att_error, (unsigned)threw);
        if (cst != GattCommunicationStatus::Unreachable) break;
        if (attempt == BLE_SUBSCRIBE_TRIES) {
            if (threw) throw winrt::hresult_error(winrt::hresult((int32_t)threw));
            break;
        }
        Sleep(500);
        if (!wait_link()) break;
    }
    if (cst == GattCommunicationStatus::AccessDenied) return fail_open(err, err_len, ERR_BUSY);
    if (cst == GattCommunicationStatus::ProtocolError) {
        /* 0x05, 0x08, 0x0F: the WiCAN wants the link secured and its side
         * of the pairing is gone. Anything else (0x01, 0x0A: no such
         * attribute): the layout Windows remembers is not the device's any
         * more, the J2534 server was switched off after the pairing. */
        int unsecured = att_error == 0x05 || att_error == 0x08 || att_error == 0x0F;
        return fail_open(err, err_len, unsecured ? ERR_REFUSED : ERR_NO_J2534);
    }
    if (cst != GattCommunicationStatus::Success) return fail_open(err, err_len, ERR_NO_LINK);

    /* Register the drop callback before publishing the link, then look
     * once more. A disconnect that lands in between still takes rx_kill,
     * which sets the dead flag and the wake under the same lock the
     * reader holds across its empty-check and ResetEvent. */
    g_step = "watch";
    InterlockedExchange(&g_link_up, 1);
    g_tok_conn = g_device.ConnectionStatusChanged([](BluetoothLEDevice const& sender,
                                                     IInspectable const&) {
        try {
            if (!InterlockedCompareExchange(&g_link_up, 0, 0)) return;
            if (sender.ConnectionStatus() == BluetoothConnectionStatus::Disconnected) {
                say("the Bluetooth link dropped");
                rx_kill();
            }
        } catch (...) {
        }
    });
    if (g_device.ConnectionStatus() == BluetoothConnectionStatus::Disconnected)
        return fail_open(err, err_len, ERR_NO_LINK);
    g_first_write = 1;
    say("open: ready, %ld bytes a write for now", (long)g_chunk);
    return 1;
}

/* What an exception out of a command means for the open's caller. */
void open_threw(uint32_t code, char *err, int err_len)
{
    say("open: Windows error 0x%08X at the step '%s'", (unsigned)code, g_step);
    if (!err[0]) {
        if (code == E_RADIO_NOT_READY) {
            set_ble_err(err, err_len, ERR_RADIO_OFF);
        } else {
            _snprintf(err, (size_t)err_len - 1,
                      "Bluetooth failed (Windows error 0x%08X at the step '%s'). The driver's log "
                      "has every step.", (unsigned)code, g_step);
            err[err_len - 1] = 0;
        }
    }
    release_link();
    rx_kill();
}

} /* namespace ble */
