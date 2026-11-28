// SPDX-License-Identifier: GPL-3.0-only

namespace WicanJ2534Configurator;

internal sealed class PairingForm : Form
{
    private readonly TextBox _passkey = new()
    {
        Width = 100,
        MaxLength = 6,
        Text = BleDiscovery.DefaultPasskey
    };
    private readonly ListBox _scanList = new() { Width = 460, Height = 180 };
    private readonly NumericUpDown _scanSeconds = new()
    {
        Minimum = 2,
        Maximum = 30,
        Value = 5,
        Width = 60,
        Height = 32
    };
    private readonly Label _status = new()
    {
        AutoSize = true,
        MaximumSize = new Size(480, 0)
    };
    private readonly List<BleDevice> _devices = [];
    private readonly CancellationTokenSource _lifetime = new();
    private bool _busy;

    public string? PairedAddress { get; private set; }
    public string? PairedName { get; private set; }

    public PairingForm()
    {
        Text = "Pair WiCAN";
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        MinimizeBox = false;
        StartPosition = FormStartPosition.CenterParent;
        // as high as its content: a fixed 520 x 400 lost the two buttons below the lower edge
        // at 150 % display scaling
        AutoSize = true;
        AutoSizeMode = AutoSizeMode.GrowAndShrink;
        Font = new Font("Segoe UI", 9F);
        ShowInTaskbar = false;

        var scan = ActionButton("Scan", 100);
        scan.Click += async (_, _) => await RunSafeAsync(ScanBle);

        var pair = ActionButton("Pair selected", 120);
        pair.Click += async (_, _) => await RunSafeAsync(PairSelected);

        var close = ActionButton("Close", 90);
        close.DialogResult = DialogResult.Cancel;
        CancelButton = close;

        var scanRow = new FlowLayoutPanel
        {
            FlowDirection = FlowDirection.LeftToRight,
            AutoSize = true,
            AutoSizeMode = AutoSizeMode.GrowAndShrink,
            WrapContents = false,
            Padding = new Padding(0, 4, 0, 8)
        };
        scanRow.Controls.Add(scan);
        scanRow.Controls.Add(new Label { Text = "Seconds", AutoSize = true, Padding = new Padding(8, 8, 0, 0) });
        scanRow.Controls.Add(_scanSeconds);

        var pinRow = new FlowLayoutPanel
        {
            FlowDirection = FlowDirection.LeftToRight,
            AutoSize = true,
            WrapContents = false
        };
        pinRow.Controls.Add(new Label { Text = "WiCAN passkey", AutoSize = true, Padding = new Padding(0, 6, 8, 0) });
        pinRow.Controls.Add(_passkey);

        // the action buttons at the right, Close outermost
        var buttons = new FlowLayoutPanel
        {
            FlowDirection = FlowDirection.RightToLeft,
            AutoSize = true,
            AutoSizeMode = AutoSizeMode.GrowAndShrink,
            WrapContents = false,
            Dock = DockStyle.Fill,
            Padding = new Padding(0, 8, 0, 8)
        };
        buttons.Controls.Add(close);
        buttons.Controls.Add(pair);

        var layout = new TableLayoutPanel
        {
            AutoSize = true,
            AutoSizeMode = AutoSizeMode.GrowAndShrink,
            ColumnCount = 1,
            Padding = new Padding(16)
        };
        layout.Controls.Add(new Label
        {
            Text = "Scan for the WiCAN, then pair it with Windows. Pair after the WiCAN was prepared for "
                + "Bluetooth: Windows remembers what the WiCAN offered at the pairing. A WiCAN that is paired "
                + $"already is paired anew. The passkey is the WiCAN's own, {BleDiscovery.DefaultPasskey} unless "
                + "you changed it on the WiCAN.",
            AutoSize = true,
            MaximumSize = new Size(480, 0)
        });
        layout.Controls.Add(scanRow);
        layout.Controls.Add(_scanList);
        layout.Controls.Add(pinRow);
        layout.Controls.Add(buttons);
        layout.Controls.Add(_status);
        Controls.Add(layout);

        _status.Text = "Ready.";
        Shown += async (_, _) => await RunSafeAsync(ScanBle);
        FormClosed += (_, _) => _lifetime.Cancel();
    }

    private async Task ScanBle()
    {
        _status.Text = "Scanning for WiCAN Bluetooth devices...";
        IReadOnlyList<BleDevice> devices = await BleDiscovery.ScanAsync(
            TimeSpan.FromSeconds((double)_scanSeconds.Value),
            _lifetime.Token);
        if (IsDisposed)
            return;

        _devices.Clear();
        _devices.AddRange(devices);
        _scanList.Items.Clear();
        foreach (BleDevice device in devices)
            _scanList.Items.Add($"{device.Address}    {device.Name}");

        _status.Text = devices.Count == 0
            ? "No WiCAN was seen. Its Bluetooth must be on (Prepare WiCAN for Bluetooth, then wait for the "
                + "restart), and no phone may be connected to it. Then scan again."
            : $"Found {devices.Count} device(s). Select one and click Pair selected.";
        if (_scanList.Items.Count > 0)
            _scanList.SelectedIndex = 0;
    }

    private async Task PairSelected()
    {
        if (_scanList.SelectedIndex is < 0 || _scanList.SelectedIndex >= _devices.Count)
            throw new InvalidOperationException("Select a device from the scan list.");

        string passkey = _passkey.Text.Trim();
        if (passkey.Length != 6 || !passkey.All(char.IsAsciiDigit))
        {
            throw new InvalidOperationException(
                "Enter the WiCAN's Bluetooth passkey: six digits, "
                + $"{BleDiscovery.DefaultPasskey} unless you changed it on the WiCAN.");
        }

        BleDevice device = _devices[_scanList.SelectedIndex];
        _status.Text = $"Pairing {device.Name} ({device.Address})...";
        PairResult result = await BleDiscovery.PairAsync(device.BluetoothAddress, passkey, _lifetime.Token);
        if (IsDisposed)
            return;

        PairedAddress = device.Address;
        PairedName = device.Name;
        if (!result.J2534Ready)
        {
            string notReady = $"Paired {device.Name}, but it does not offer J2534 over Bluetooth yet: its J2534 "
                + "server is off. Close this window, use Prepare WiCAN for Bluetooth, wait for the restart, "
                + "then pair again.";
            _status.Text = notReady;
            MessageBox.Show(this, notReady, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            return;
        }

        _status.Text = $"Paired {device.Name} ({device.Address}).";
        MessageBox.Show(this, $"Paired {device.Name}. Click Save settings in the main window to record it.", Text,
            MessageBoxButtons.OK, MessageBoxIcon.Information);
    }

    private async Task RunSafeAsync(Func<Task> action)
    {
        if (_busy)
            return;
        _busy = true;
        try
        {
            await action();
        }
        catch (Exception ex) when (IsDisposed || _lifetime.IsCancellationRequested)
        {
            _ = ex;
        }
        catch (Exception ex)
        {
            _status.Text = ex.Message;
            MessageBox.Show(this, ex.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Error);
        }
        finally
        {
            _busy = false;
        }
    }

    // At least as wide as asked for, wider when the text needs it: at 150 % display scaling
    // a fixed 230 pixels cut "Prepare WiCAN for Bluetooth" down to "Prepare WiCAN for".
    private static Button ActionButton(string text, int width) => new()
    {
        Text = text,
        MinimumSize = new Size(width, 32),
        AutoSize = true,
        AutoSizeMode = AutoSizeMode.GrowAndShrink,
        Margin = new Padding(0, 0, 8, 4),
        UseVisualStyleBackColor = true
    };
}
