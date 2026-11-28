# WiCAN J2534 Configurator

GPL-3.0-only, the same licence as the rest of this repository (`../LICENSE`).

This tool records how the official `wican_j2534.dll` reaches the WiCAN. It does not copy the DLL, it does not register a PassThru device, and it does not write a channel URL. The Inno Setup installer does the registration.

## Use

In this order, because Windows remembers what the WiCAN offered when it was paired, and the
WiCAN offers J2534 over Bluetooth only while its J2534 server is on:

1. **Prepare WiCAN for Bluetooth.** A dialog shows the address the WiCAN is reached at (over
   Wi-Fi or USB, not over Bluetooth) and what will change on it, then the WiCAN restarts.
2. **Pair device.** Scan, select the WiCAN, enter its Bluetooth passkey (123456 unless it was
   changed on the WiCAN). A WiCAN that is paired already is paired anew. The window says so
   when the WiCAN it paired does not offer J2534 over Bluetooth yet (step 1 was left out).
3. **Save settings.** The driver then opens that WiCAN over Bluetooth.

The program asks for administrator rights at its start: it writes below `HKLM`.

## Build

The .NET 10 SDK is required. The program runs on the .NET Desktop Runtime 10 (x64), or on a
later one (.NET 11) when only that is installed (`RollForward` is `Major`). Windows offers the
download when neither is there.

```
dotnet build wican-j2534-configurator.csproj
```

`build.ps1` publishes a framework-dependent single-file executable for win-x64 into `dist\`. `Microsoft.Windows.SDK.NET.dll` and `WinRT.Runtime.dll` stay beside the exe. The manifest requests administrator because the program writes HKLM.

## Registry

`HKLM\SOFTWARE\WiCAN\J2534` is written in both the 32-bit and 64-bit views (the 32-bit DLL reads the 32-bit view). On a 32-bit OS the missing 64-bit view is skipped.

- `Transport` (REG_SZ): `tcp` or `ble`. A `serial` value is left unchanged until Save settings.
- `Host` (REG_SZ) and `Port` (REG_DWORD): Wi-Fi. Empty values are shown as `192.168.80.1` and `6809`.
- `BleAddress` (REG_SZ): paired device, `AA:BB:CC:DD:EE:FF`.
- `BleName` (REG_SZ): optional advertised name.

Prepare WiCAN for Bluetooth uses the Wi-Fi address over HTTP. It GETs each settings object, sets `j2534_server.enabled` = true, `ble_manager.enabled` = true and `ble_manager.security_request` = false, drops the injected `degraded` and `pending_reboot` keys, PUTs the object back, then POSTs `/api/settings/submit`. The device reboots. FFF5 and FFF6 appear only after that reboot.

`security_request` false: the WiCAN no longer asks for the pairing one second after a connect. On the bench (2026-11-29, Windows 11, a WiCAN PRO on 6.0.0-beta.15) Windows paired 6 times of 6 that way and 6 of 8 with the request on, both misses the first try after the WiCAN had restarted. The setting is felt by phone apps too (one written for firmware 4.x may wait for the WiCAN to ask), so the dialog names it before it is changed.

Pairing needs the WiCAN's passkey: without one Windows answers only "Failed". The passkey field starts with 123456, the WiCAN's factory value.

The driver log is `C:\Users\Public\Documents\WiCAN\wican_j2534.log`.
