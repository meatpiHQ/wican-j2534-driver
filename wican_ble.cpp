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
 * Bluetooth LE transport. One worker thread owns every WinRT object and
 * calls init_apartment(multi_threaded) once. PassThruOpen and the write
 * path post a command and wait. Indications copy bytes into a ring and
 * wake wican_ble_read; the callback does not touch any other WinRT
 * object. A dropped link makes the next read return 0, the same as a
 * TCP close. The open itself is in wican_ble_open.cpp.
 *
 * Nothing here waits for the worker without an end: a command gives up
 * when the worker is gone (the process is ending) and, but for a write,
 * after its time. An application that left without PassThruClose used to
 * stay in the task list for ever with the WiCAN's link in its hand.
 */

#include "wican_ble_priv.h"

namespace ble {

enum {
    CMD_NONE = 0,
    CMD_OPEN,
    CMD_WRITE,
    CMD_CLOSE
};

CRITICAL_SECTION g_rx_cs;
CRITICAL_SECTION g_cmd_cs;
CRITICAL_SECTION g_post_cs;
HANDLE g_rx_ev;          /* manual-reset: bytes are waiting, or the link is dead */
HANDLE g_cmd_ev;         /* auto-reset: the worker has a command */
HANDLE g_done_ev;        /* manual-reset: the command of g_cmd_seq finished */
HANDLE g_init_ev;        /* manual-reset: the worker finished init_apartment */
HANDLE g_worker;
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
volatile LONG g_apt_ok;
volatile LONG g_inited;
volatile LONG g_exiting; /* the process is ending: no worker, nothing to wait for */

unsigned char g_rx[BLE_RX_CAP];
int g_rx_r, g_rx_w, g_rx_n;
volatile LONG g_dead = 1;
volatile LONG g_link_up;
volatile LONG g_chunk = BLE_CHUNK_MIN;

BluetoothLEDevice g_device{ nullptr };
GattSession g_session{ nullptr };
GattCharacteristic g_fff5{ nullptr };
GattCharacteristic g_fff6{ nullptr };
winrt::event_token g_tok_rx{};
winrt::event_token g_tok_conn{};
winrt::event_token g_tok_mtu{};

int g_cmd;
unsigned g_cmd_seq;      /* the command a wait is for; a late result of an older one is dropped */
int g_cmd_result;
char g_cmd_err[256];
char g_cmd_addr[32];
char g_cmd_name[128];
const unsigned char *g_cmd_wptr;
int g_cmd_wlen;

void (*g_log)(const char *text);
int g_first_write;

void say(const char *fmt, ...)
{
    char line[320];
    va_list ap;
    void (*log)(const char *) = g_log;
    if (!log) return;
    va_start(ap, fmt);
    _vsnprintf(line, sizeof(line) - 1, fmt, ap);
    va_end(ap);
    line[sizeof(line) - 1] = 0;
    log(line);
}

void set_ble_err(char *err, int err_len, const char *msg)
{
    if (!err || err_len <= 0) return;
    strncpy(err, msg, (size_t)err_len - 1);
    err[err_len - 1] = 0;
}

void rx_kill(void)
{
    /* Set the flag and the event under the same lock the reader holds
     * across its empty-check and ResetEvent. Otherwise a shutdown can
     * clear the wake and leave the read blocked. */
    if (!g_inited || !g_rx_ev) {
        InterlockedExchange(&g_dead, 1);
        return;
    }
    EnterCriticalSection(&g_rx_cs);
    InterlockedExchange(&g_dead, 1);
    SetEvent(g_rx_ev);
    LeaveCriticalSection(&g_rx_cs);
}

void rx_reset(void)
{
    EnterCriticalSection(&g_rx_cs);
    g_rx_r = g_rx_w = g_rx_n = 0;
    InterlockedExchange(&g_dead, 0);
    ResetEvent(g_rx_ev);
    LeaveCriticalSection(&g_rx_cs);
}

void rx_push(const uint8_t *p, int n)
{
    if (n <= 0 || !p) return;
    EnterCriticalSection(&g_rx_cs);
    if (g_dead || n > BLE_RX_CAP - g_rx_n) {
        InterlockedExchange(&g_dead, 1);
        SetEvent(g_rx_ev);
        LeaveCriticalSection(&g_rx_cs);
        return;
    }
    int first = BLE_RX_CAP - g_rx_w;
    if (first > n) first = n;
    memcpy(g_rx + g_rx_w, p, (size_t)first);
    if (n > first) memcpy(g_rx, p + first, (size_t)(n - first));
    g_rx_w = (g_rx_w + n) % BLE_RX_CAP;
    g_rx_n += n;
    SetEvent(g_rx_ev);
    LeaveCriticalSection(&g_rx_cs);
}

/* The indication buffer itself. IBufferByteAccess is that buffer's byte
 * pointer, not a second WinRT object. */
void rx_push_ibuffer(winrt::Windows::Storage::Streams::IBuffer const& buffer)
{
    uint32_t len = 0;
    uint8_t *data = nullptr;
    try {
        len = buffer.Length();
        if (len == 0) return;
        winrt::com_ptr<winrt::impl::IBufferByteAccess> access;
        HRESULT hr = reinterpret_cast<IUnknown *>(winrt::get_abi(buffer))->QueryInterface(
            winrt::guid_of<winrt::impl::IBufferByteAccess>(), access.put_void());
        if (hr < 0 || !access) return;
        if (access->Buffer(&data) < 0 || !data) return;
    } catch (...) {
        return;
    }
    rx_push(data, (int)len);
}

LONG chunk_from_pdu(uint16_t pdu)
{
    int att = (int)pdu - 3;
    if (att < BLE_CHUNK_MIN) att = BLE_CHUNK_MIN;
    if (att > BLE_CHUNK_MAX) att = BLE_CHUNK_MAX;
    return (LONG)att;
}

void release_link(void)
{
    InterlockedExchange(&g_link_up, 0);
    try {
        if (g_fff5 && g_tok_rx.value) {
            g_fff5.ValueChanged(g_tok_rx);
            g_tok_rx = {};
        }
        if (g_device && g_tok_conn.value) {
            g_device.ConnectionStatusChanged(g_tok_conn);
            g_tok_conn = {};
        }
        if (g_session && g_tok_mtu.value) {
            g_session.MaxPduSizeChanged(g_tok_mtu);
            g_tok_mtu = {};
        }
    } catch (...) {
    }
    g_fff5 = nullptr;
    g_fff6 = nullptr;
    g_session = nullptr;
    g_device = nullptr;
}

int do_write(const unsigned char *b, int n)
{
    if (n < 0) return 0;
    if (n == 0) return 1;
    if (!g_fff6 || InterlockedCompareExchange(&g_dead, 0, 0)) return 0;
    int off = 0;
    while (off < n) {
        if (InterlockedCompareExchange(&g_dead, 0, 0)) return 0;
        int chunk = (int)InterlockedCompareExchange(&g_chunk, 0, 0);
        if (chunk < BLE_CHUNK_MIN) chunk = BLE_CHUNK_MIN;
        if (chunk > BLE_CHUNK_MAX) chunk = BLE_CHUNK_MAX;
        if (g_first_write) {
            g_first_write = 0;
            say("first write: %d bytes at most a piece", chunk);
        }
        int take = n - off;
        if (take > chunk) take = chunk;
        DataWriter writer;
        winrt::array_view<uint8_t const> view(
            reinterpret_cast<uint8_t const *>(b + off), (uint32_t)take);
        writer.WriteBytes(view);
        auto st = g_fff6.WriteValueAsync(
            writer.DetachBuffer(), GattWriteOption::WriteWithResponse).get();
        if (st != GattCommunicationStatus::Success) {
            say("write: status %d at byte %d of %d: the link is given up", (int)st, off, n);
            rx_kill();
            return 0;
        }
        off += take;
    }
    return 1;
}

DWORD WINAPI ble_worker(LPVOID)
{
    int apt = 0;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        apt = 1;
    } catch (...) {
        apt = 0;
    }
    InterlockedExchange(&g_apt_ok, apt);
    SetEvent(g_init_ev);
    if (!apt) return 0;

    for (;;) {
        WaitForSingleObject(g_cmd_ev, INFINITE);

        char addr[32], name[128], err[256];
        EnterCriticalSection(&g_cmd_cs);
        int cmd = g_cmd;
        unsigned seq = g_cmd_seq;
        g_cmd = CMD_NONE;
        strncpy(addr, g_cmd_addr, sizeof(addr) - 1);
        addr[sizeof(addr) - 1] = 0;
        strncpy(name, g_cmd_name, sizeof(name) - 1);
        name[sizeof(name) - 1] = 0;
        const unsigned char *wptr = g_cmd_wptr;
        int wlen = g_cmd_wlen;
        LeaveCriticalSection(&g_cmd_cs);
        if (cmd == CMD_NONE) continue;

        err[0] = 0;
        int result = 0;
        uint32_t threw = 0;
        try {
            if (cmd == CMD_OPEN) result = do_open(addr, name, err, (int)sizeof(err));
            else if (cmd == CMD_WRITE) result = do_write(wptr, wlen);
            else if (cmd == CMD_CLOSE) { release_link(); rx_kill(); result = 1; }
        } catch (winrt::hresult_error const& e) {
            threw = (uint32_t)e.code();
        } catch (...) {
            threw = 0x80004005;     /* E_FAIL: not a Windows Runtime error */
        }
        if (threw) {
            result = 0;
            if (cmd == CMD_OPEN) {
                open_threw(threw, err, (int)sizeof(err));
            } else if (cmd == CMD_WRITE) {
                say("write: Windows error 0x%08X: the link is given up", (unsigned)threw);
                rx_kill();
            }
        }

        EnterCriticalSection(&g_cmd_cs);
        if (seq == g_cmd_seq) {     /* else: nobody waits for this one any more */
            g_cmd_result = result;
            strncpy(g_cmd_err, err, sizeof(g_cmd_err) - 1);
            g_cmd_err[sizeof(g_cmd_err) - 1] = 0;
            SetEvent(g_done_ev);
        }
        LeaveCriticalSection(&g_cmd_cs);
    }
}

BOOL CALLBACK once_init(PINIT_ONCE, PVOID, PVOID *)
{
    InitializeCriticalSection(&g_rx_cs);
    InitializeCriticalSection(&g_cmd_cs);
    InitializeCriticalSection(&g_post_cs);
    g_rx_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_cmd_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_done_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_init_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
    /* The worker lives as long as the process and runs this DLL's code:
     * the DLL must not be unmapped under it, so it stays loaded once
     * Bluetooth was used (a FreeLibrary of the application then leaves it
     * in place). */
    HMODULE self = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                       (LPCWSTR)&ble_worker, &self);
    /* Critical sections are live. Returning FALSE would make InitOnce
     * call this again and initialize them twice. */
    g_worker = (g_rx_ev && g_cmd_ev && g_done_ev && g_init_ev)
        ? CreateThread(NULL, 0, ble_worker, NULL, 0, NULL) : NULL;
    if (g_worker) WaitForSingleObject(g_init_ev, 5000);
    InterlockedExchange(&g_inited, 1);
    return TRUE;
}

int ensure_worker(char *err, int err_len)
{
    if (!InitOnceExecuteOnce(&g_once, once_init, NULL, NULL)) {
        set_ble_err(err, err_len, ERR_WORKER);
        return 0;
    }
    if (!g_apt_ok || !g_worker) {
        set_ble_err(err, err_len, ERR_WORKER);
        return 0;
    }
    return 1;
}

/* g_post_cs is held by the caller for the whole command, so the inputs
 * the worker snapshots cannot change under it. Returns 0 also when the
 * worker is gone (the process is ending) or did not finish within wait_ms:
 * no caller waits for ever on a thread that will not answer. */
int submit(int cmd, DWORD wait_ms, char *err, int err_len)
{
    if (InterlockedCompareExchange(&g_exiting, 0, 0)) return 0;
    EnterCriticalSection(&g_cmd_cs);
    g_cmd_err[0] = 0;
    g_cmd_result = 0;
    g_cmd = cmd;
    g_cmd_seq++;
    ResetEvent(g_done_ev);
    LeaveCriticalSection(&g_cmd_cs);
    SetEvent(g_cmd_ev);

    HANDLE both[2] = { g_done_ev, g_worker };
    DWORD w = WaitForMultipleObjects(2, both, FALSE, wait_ms);

    EnterCriticalSection(&g_cmd_cs);
    int result = 0;
    if (w == WAIT_OBJECT_0) {
        result = g_cmd_result;
        if (err && err_len > 0) set_ble_err(err, err_len, g_cmd_err);
    } else {
        g_cmd_seq++;                /* a late result is not for anybody */
        if (err && err_len > 0) set_ble_err(err, err_len, ERR_NO_ANSWER);
    }
    LeaveCriticalSection(&g_cmd_cs);
    if (w != WAIT_OBJECT_0) {
        say("command %d: %s", cmd, w == WAIT_TIMEOUT ? "no answer in time" : "the worker is gone");
        rx_kill();
    }
    return result;
}

extern "C" void wican_ble_set_log(void (*line)(const char *text))
{
    g_log = line;
}

extern "C" int wican_ble_open(const char *address, const char *name, char *err, int err_len)
{
    if (err && err_len > 0) err[0] = 0;
    if (!ensure_worker(err, err_len)) return 0;
    EnterCriticalSection(&g_post_cs);
    strncpy(g_cmd_addr, address ? address : "", sizeof(g_cmd_addr) - 1);
    g_cmd_addr[sizeof(g_cmd_addr) - 1] = 0;
    strncpy(g_cmd_name, name ? name : "", sizeof(g_cmd_name) - 1);
    g_cmd_name[sizeof(g_cmd_name) - 1] = 0;
    int result = submit(CMD_OPEN, BLE_OPEN_WAIT_MS, err, err_len);
    LeaveCriticalSection(&g_post_cs);
    return result;
}

extern "C" void wican_ble_shutdown(void)
{
    rx_kill();
}

extern "C" void wican_ble_close(void)
{
    if (!g_inited || !g_apt_ok || InterlockedCompareExchange(&g_exiting, 0, 0)) return;
    EnterCriticalSection(&g_post_cs);
    submit(CMD_CLOSE, BLE_CLOSE_WAIT_MS, NULL, 0);
    LeaveCriticalSection(&g_post_cs);
}

/* DLL_PROCESS_DETACH while the process ends. Windows has already ended
 * every other thread, the worker among them: a wait for it would never
 * return (the application then stays in the task list for ever and keeps
 * the WiCAN's Bluetooth link), and the WinRT objects cannot be released in
 * order. They are let go without a Release: their destructors would run
 * after this, under the loader lock. Windows drops the link with the
 * process, and the WiCAN ends the session on that. */
extern "C" void wican_ble_process_exit(void)
{
    InterlockedExchange(&g_exiting, 1);
    InterlockedExchange(&g_dead, 1);
    InterlockedExchange(&g_link_up, 0);
    winrt::detach_abi(g_fff5);
    winrt::detach_abi(g_fff6);
    winrt::detach_abi(g_session);
    winrt::detach_abi(g_device);
}

extern "C" int wican_ble_read(unsigned char *b, int n)
{
    if (n <= 0) return 1;
    if (!b || !g_inited || !g_rx_ev) return 0;
    int got = 0;
    while (got < n) {
        EnterCriticalSection(&g_rx_cs);
        if (g_rx_n > 0) {
            int take = n - got;
            if (take > g_rx_n) take = g_rx_n;
            int first = BLE_RX_CAP - g_rx_r;
            if (first > take) first = take;
            memcpy(b + got, g_rx + g_rx_r, (size_t)first);
            if (take > first) memcpy(b + got + first, g_rx, (size_t)(take - first));
            g_rx_r = (g_rx_r + take) % BLE_RX_CAP;
            g_rx_n -= take;
            got += take;
            if (g_rx_n == 0 && !g_dead) ResetEvent(g_rx_ev);
            LeaveCriticalSection(&g_rx_cs);
            continue;
        }
        if (g_dead) {
            LeaveCriticalSection(&g_rx_cs);
            return 0;
        }
        ResetEvent(g_rx_ev);
        LeaveCriticalSection(&g_rx_cs);
        WaitForSingleObject(g_rx_ev, INFINITE);
    }
    return 1;
}

/* No time limit but the worker's life: the bytes are the caller's, and a
 * write of Windows ends by itself (the ATT transaction's 30 s at most). */
extern "C" int wican_ble_write(const unsigned char *b, int n)
{
    if (n < 0) return 0;
    if (n == 0) return 1;
    if (!b || !g_inited || !g_apt_ok) return 0;
    if (InterlockedCompareExchange(&g_dead, 0, 0)) return 0;
    EnterCriticalSection(&g_post_cs);
    g_cmd_wptr = b;
    g_cmd_wlen = n;
    int result = submit(CMD_WRITE, INFINITE, NULL, 0);
    LeaveCriticalSection(&g_post_cs);
    return result;
}

} /* namespace ble */
