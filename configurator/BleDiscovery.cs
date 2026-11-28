// SPDX-License-Identifier: GPL-3.0-only

using System.Globalization;
using Windows.Devices.Bluetooth;
using Windows.Devices.Bluetooth.Advertisement;
using Windows.Devices.Bluetooth.GenericAttributeProfile;
using Windows.Devices.Enumeration;
using Windows.Devices.Radios;

namespace WicanJ2534Configurator;

internal sealed record BleDevice(string Address, string Name, ulong BluetoothAddress);

/// <summary>What a pairing left behind. J2534Ready: Windows sees the two J2534 characteristics
/// (FFF5 and FFF6) in the layout it has just learned; Renewed: an older pairing was removed
/// first.</summary>
internal sealed record PairResult(bool J2534Ready, bool Renewed);

internal static class BleDiscovery
{
    /// <summary>The WiCAN's Bluetooth passkey as it leaves the factory (its `passkey` setting).</summary>
    public const string DefaultPasskey = "123456";

    private const string RadioOff =
        "Bluetooth is switched off on this PC. Switch it on in the Windows settings, then try again.";
    private const string NoRadio = "This PC has no Bluetooth adapter that Windows can use for Bluetooth LE.";

    // what Windows throws from a scan while Bluetooth is off, with an empty message
    private const int ErrorNotReady = unchecked((int)0x800710DF);

    public static async Task<IReadOnlyList<BleDevice>> ScanAsync(TimeSpan timeout, CancellationToken token)
    {
        await RequireRadioAsync().ConfigureAwait(false);

        var found = new Dictionary<ulong, BleDevice>();
        var watcher = new BluetoothLEAdvertisementWatcher
        {
            ScanningMode = BluetoothLEScanningMode.Active
        };

        watcher.Received += (_, args) =>
        {
            string name = args.Advertisement.LocalName ?? "";
            if (!IsWicanName(name))
                return;

            string address = FormatAddress(args.BluetoothAddress);
            lock (found)
            {
                found[args.BluetoothAddress] = new BleDevice(address, name, args.BluetoothAddress);
            }
        };

        try
        {
            watcher.Start();
        }
        catch (Exception ex) when (ex.HResult == ErrorNotReady)
        {
            throw new InvalidOperationException(RadioOff, ex);
        }

        try
        {
            await Task.Delay(timeout, token).ConfigureAwait(false);
        }
        catch (OperationCanceledException)
        {
            // return what we have
        }
        finally
        {
            watcher.Stop();
        }

        lock (found)
        {
            return found.Values
                .OrderBy(d => d.Name)
                .ThenBy(d => d.Address)
                .ToList();
        }
    }

    /// <summary>
    /// Pairs the WiCAN with Windows, always anew. Windows remembers the layout a device had when
    /// it was paired and the WiCAN does not tell it of a change, and the J2534 characteristics
    /// exist only while the WiCAN's J2534 server is on: a pairing made before that never shows
    /// them. So a pairing that is already there is removed and made again.
    /// </summary>
    public static async Task<PairResult> PairAsync(ulong bluetoothAddress, string passkey, CancellationToken token)
    {
        await RequireRadioAsync().ConfigureAwait(false);

        bool renewed = false;
        using (BluetoothLEDevice? known = await BluetoothLEDevice.FromBluetoothAddressAsync(bluetoothAddress))
        {
            if (known?.DeviceInformation?.Pairing.IsPaired == true)
            {
                await known.DeviceInformation.Pairing.UnpairAsync();
                renewed = true;
            }
        }

        if (renewed)
        {
            // Windows has to see the WiCAN advertise again before it can open it unpaired
            await ScanAsync(TimeSpan.FromSeconds(3), token).ConfigureAwait(false);
        }

        // The first try after the WiCAN restarted fails at once now and then and the second
        // goes through (2 of 14 pairings on the bench, 2026-11-29).
        DevicePairingResultStatus status = DevicePairingResultStatus.Failed;
        for (int attempt = 1; attempt <= 2; attempt++)
        {
            token.ThrowIfCancellationRequested();
            status = await PairOnceAsync(bluetoothAddress, passkey).ConfigureAwait(false);
            if (status is DevicePairingResultStatus.Paired or DevicePairingResultStatus.AlreadyPaired)
                break;
            if (attempt == 1)
                await Task.Delay(TimeSpan.FromSeconds(2), token).ConfigureAwait(false);
        }

        if (status is not DevicePairingResultStatus.Paired and not DevicePairingResultStatus.AlreadyPaired)
        {
            throw new InvalidOperationException(
                $"Windows could not pair the WiCAN ({status}). Check the passkey (it is the WiCAN's Bluetooth "
                + $"passkey, {DefaultPasskey} unless you changed it), keep the WiCAN in range and not connected "
                + "to a phone, then try again.");
        }

        return new PairResult(await HasJ2534Async(bluetoothAddress).ConfigureAwait(false), renewed);
    }

    private static async Task<DevicePairingResultStatus> PairOnceAsync(ulong bluetoothAddress, string passkey)
    {
        using BluetoothLEDevice device = await BluetoothLEDevice.FromBluetoothAddressAsync(bluetoothAddress)
            ?? throw new InvalidOperationException(
                "Windows does not see this WiCAN. Scan again with the WiCAN in range, then pair.");

        DeviceInformation info = device.DeviceInformation
            ?? throw new InvalidOperationException("BLE device information is unavailable.");
        if (info.Pairing.IsPaired)
            return DevicePairingResultStatus.AlreadyPaired;
        if (!info.Pairing.CanPair)
            throw new InvalidOperationException("Windows reports that this adapter cannot be paired.");

        DeviceInformationCustomPairing custom = info.Pairing.Custom;
        void OnRequested(DeviceInformationCustomPairing sender, DevicePairingRequestedEventArgs args)
        {
            // the WiCAN shows nothing and has a fixed passkey: Windows asks for it (ProvidePin)
            if (args.PairingKind == DevicePairingKinds.ProvidePin)
                args.Accept(passkey);
            else
                args.Accept();
        }

        custom.PairingRequested += OnRequested;
        try
        {
            DevicePairingResult result = await custom.PairAsync(
                DevicePairingKinds.ConfirmOnly | DevicePairingKinds.ProvidePin
                    | DevicePairingKinds.DisplayPin | DevicePairingKinds.ConfirmPinMatch,
                DevicePairingProtectionLevel.EncryptionAndAuthentication);
            return result.Status;
        }
        finally
        {
            custom.PairingRequested -= OnRequested;
        }
    }

    /// <summary>Does the layout Windows remembers for the paired WiCAN hold FFF5 and FFF6? The
    /// driver reads the same remembered layout, so this is what it will find.</summary>
    private static async Task<bool> HasJ2534Async(ulong bluetoothAddress)
    {
        try
        {
            using BluetoothLEDevice? device = await BluetoothLEDevice.FromBluetoothAddressAsync(bluetoothAddress);
            if (device == null)
                return false;

            GattDeviceServicesResult services = await device.GetGattServicesForUuidAsync(
                BluetoothUuidHelper.FromShortId(0xFFF0), BluetoothCacheMode.Cached);
            if (services.Status != GattCommunicationStatus.Success || services.Services.Count == 0)
                return false;

            bool both = true;
            using (GattDeviceService service = services.Services[0])
            {
                foreach (ushort id in new ushort[] { 0xFFF5, 0xFFF6 })
                {
                    GattCharacteristicsResult found = await service.GetCharacteristicsForUuidAsync(
                        BluetoothUuidHelper.FromShortId(id), BluetoothCacheMode.Cached);
                    if (found.Status != GattCommunicationStatus.Success || found.Characteristics.Count == 0)
                        both = false;
                }
            }

            return both;
        }
        catch (Exception ex) when (ex is not OperationCanceledException)
        {
            return false;
        }
    }

    private static async Task RequireRadioAsync()
    {
        BluetoothAdapter? adapter;
        Radio? radio;
        try
        {
            adapter = await BluetoothAdapter.GetDefaultAsync();
            if (adapter == null || !adapter.IsLowEnergySupported)
                throw new InvalidOperationException(NoRadio);
            radio = await adapter.GetRadioAsync();
        }
        catch (Exception ex) when (ex is not InvalidOperationException)
        {
            return; // the radio cannot be asked: the scan or the pairing says what is wrong
        }

        if (radio != null && radio.State != RadioState.On)
            throw new InvalidOperationException(RadioOff);
    }

    public static bool IsWicanName(string? name)
    {
        if (string.IsNullOrWhiteSpace(name))
            return false;
        string lower = name.Trim().ToLowerInvariant();
        return lower.StartsWith("wic_", StringComparison.Ordinal) ||
               lower.StartsWith("wican", StringComparison.Ordinal);
    }

    public static string FormatAddress(ulong address)
    {
        var bytes = new byte[6];
        for (int i = 5; i >= 0; i--)
        {
            bytes[i] = (byte)(address & 0xFF);
            address >>= 8;
        }

        return string.Join(':', bytes.Select(b => b.ToString("X2", CultureInfo.InvariantCulture)));
    }

    public static ulong ParseAddress(string text)
    {
        string[] parts = text.Split([':', '-'], StringSplitOptions.RemoveEmptyEntries);
        if (parts.Length != 6)
            throw new FormatException($"Invalid BLE address: {text}");

        ulong value = 0;
        foreach (string part in parts)
        {
            if (!byte.TryParse(part, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out byte b))
                throw new FormatException($"Invalid BLE address: {text}");
            value = (value << 8) | b;
        }

        return value;
    }

    public static bool TryNormalizeAddress(string text, out string normalized)
    {
        try
        {
            normalized = FormatAddress(ParseAddress(text));
            return true;
        }
        catch (FormatException)
        {
            normalized = "";
            return false;
        }
    }
}
