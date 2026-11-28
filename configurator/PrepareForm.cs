// SPDX-License-Identifier: GPL-3.0-only

namespace WicanJ2534Configurator;

/// <summary>
/// Asked before "Prepare WiCAN for Bluetooth" touches the WiCAN: the address it is reached at
/// (the Wi-Fi fields are hidden while Bluetooth is selected, so it is shown here), and what
/// will change on the device.
/// </summary>
internal sealed class PrepareForm : Form
{
    private readonly TextBox _host = new() { Width = 220 };

    public string Host => _host.Text.Trim();

    public PrepareForm(string host)
    {
        Text = "Prepare WiCAN for Bluetooth";
        FormBorderStyle = FormBorderStyle.FixedDialog;
        MaximizeBox = false;
        MinimizeBox = false;
        StartPosition = FormStartPosition.CenterParent;
        AutoSize = true;
        AutoSizeMode = AutoSizeMode.GrowAndShrink;
        Font = new Font("Segoe UI", 9F);
        ShowInTaskbar = false;

        _host.Text = host;

        var prepare = new Button
        {
            Text = "Prepare",
            Width = 100,
            Height = 32,
            DialogResult = DialogResult.OK,
            UseVisualStyleBackColor = true
        };
        var cancel = new Button
        {
            Text = "Cancel",
            Width = 100,
            Height = 32,
            DialogResult = DialogResult.Cancel,
            Margin = new Padding(8, 3, 0, 3),
            UseVisualStyleBackColor = true
        };
        AcceptButton = prepare;
        CancelButton = cancel;

        var hostRow = new FlowLayoutPanel
        {
            FlowDirection = FlowDirection.LeftToRight,
            AutoSize = true,
            AutoSizeMode = AutoSizeMode.GrowAndShrink,
            WrapContents = false,
            Padding = new Padding(0, 8, 0, 8)
        };
        hostRow.Controls.Add(new Label
        {
            Text = "WiCAN's address on Wi-Fi or USB",
            AutoSize = true,
            Padding = new Padding(0, 6, 8, 0)
        });
        hostRow.Controls.Add(_host);

        var buttons = new FlowLayoutPanel
        {
            FlowDirection = FlowDirection.RightToLeft,
            AutoSize = true,
            AutoSizeMode = AutoSizeMode.GrowAndShrink,
            WrapContents = false,
            Dock = DockStyle.Fill,
            Padding = new Padding(0, 8, 0, 0)
        };
        buttons.Controls.Add(cancel);
        buttons.Controls.Add(prepare);

        var layout = new TableLayoutPanel
        {
            AutoSize = true,
            AutoSizeMode = AutoSizeMode.GrowAndShrink,
            ColumnCount = 1,
            Padding = new Padding(16)
        };
        layout.Controls.Add(new Label
        {
            Text = "The WiCAN is reached over Wi-Fi or USB for this, not over Bluetooth: this PC has to be "
                + "on the WiCAN's own Wi-Fi or on the same network.",
            AutoSize = true,
            MaximumSize = new Size(480, 0)
        });
        layout.Controls.Add(hostRow);
        layout.Controls.Add(new Label
        {
            Text = DevicePrepare.WhatChanges,
            AutoSize = true,
            MaximumSize = new Size(480, 0)
        });
        layout.Controls.Add(buttons);
        Controls.Add(layout);
    }
}
