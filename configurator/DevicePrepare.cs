// SPDX-License-Identifier: GPL-3.0-only

using System.Net.Http;
using System.Text;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace WicanJ2534Configurator;

internal static class DevicePrepare
{
    private static readonly TimeSpan RequestTimeout = TimeSpan.FromSeconds(5);

    /// <summary>What Prepare changes on the WiCAN, in the words the window shows before it does
    /// it. The third line is a setting that other Bluetooth apps feel: it is said, not hidden.</summary>
    public const string WhatChanges =
        "This changes three settings on the WiCAN and restarts it:"
        + "\r\n\r\n  1. Bluetooth is switched on."
        + "\r\n  2. The J2534 server is switched on."
        + "\r\n  3. \"Ask for the pairing at the connect\" is switched off. Windows pairs reliably only "
        + "that way. A phone app then pairs when it first reads or writes, as most do; an app written "
        + "for firmware 4.x that waits for the WiCAN to ask may need the pairing started from the "
        + "phone's Bluetooth settings."
        + "\r\n\r\nAll three can be changed back on the WiCAN's web page.";

    public static async Task<string> EnableBluetoothAsync(string host, CancellationToken token)
    {
        string trimmed = J2534Registry.RequireHost(host);
        using var http = new HttpClient { Timeout = RequestTimeout };
        string root = "http://" + trimmed;

        try
        {
            await PutSettingAsync(http, root + "/api/settings/j2534_server", obj =>
            {
                obj["enabled"] = JsonValue.Create(true);
            }, token).ConfigureAwait(false);

            await PutSettingAsync(http, root + "/api/settings/ble_manager", obj =>
            {
                obj["enabled"] = JsonValue.Create(true);
                obj["security_request"] = JsonValue.Create(false);
            }, token).ConfigureAwait(false);

            (int code, string body) submit = await SendAsync(
                http, HttpMethod.Post, root + "/api/settings/submit", null, token).ConfigureAwait(false);
            if (submit.code is < 200 or > 299)
                throw Fail("POST", root + "/api/settings/submit", submit.code, submit.body);

            if (!SubmittedReboot(submit.body, out bool reboot))
            {
                throw new InvalidOperationException(
                    "POST " + root + "/api/settings/submit returned HTTP " + submit.code
                    + " but the body did not say whether the device will reboot."
                    + Environment.NewLine + Clip(submit.body));
            }

            if (!reboot)
            {
                return "Bluetooth and the J2534 server were already on: the WiCAN did not restart. "
                    + "Now pair it (Pair device).";
            }

            return "The WiCAN is restarting with Bluetooth and its J2534 server on. Wait until it is back "
                + "(about 15 seconds), then pair it (Pair device). A pairing made before this restart does "
                + "not count: pair again.";
        }
        catch (TaskCanceledException) when (!token.IsCancellationRequested)
        {
            throw new InvalidOperationException(NoAnswer(trimmed));
        }
        catch (HttpRequestException ex)
        {
            throw new InvalidOperationException(NoAnswer(trimmed) + Environment.NewLine + ex.Message, ex);
        }
    }

    private static string NoAnswer(string host)
        => "The WiCAN did not answer at http://" + host + "/. Prepare reaches it over Wi-Fi or USB, not "
            + "over Bluetooth: is this PC on the WiCAN's own Wi-Fi (192.168.80.1) or on the same network, "
            + "and is the address right?";

    private static async Task PutSettingAsync(HttpClient http, string url, Action<JsonObject> edit, CancellationToken token)
    {
        (int code, string body) got = await SendAsync(http, HttpMethod.Get, url, null, token).ConfigureAwait(false);
        if (got.code is < 200 or > 299)
            throw Fail("GET", url, got.code, got.body);

        JsonObject obj;
        try
        {
            if (JsonNode.Parse(got.body) is not JsonObject parsed)
            {
                throw new InvalidOperationException(
                    $"GET {url} returned HTTP {got.code} but the body is not a JSON object."
                    + Environment.NewLine + Clip(got.body));
            }

            obj = parsed;
        }
        catch (JsonException ex)
        {
            throw new InvalidOperationException(
                $"GET {url} returned HTTP {got.code} but the body is not JSON."
                + Environment.NewLine + Clip(got.body), ex);
        }

        DropInjected(obj);
        edit(obj);

        string payload = obj.ToJsonString();
        (int putCode, string putBody) = await SendAsync(http, HttpMethod.Put, url, payload, token).ConfigureAwait(false);
        if (putCode is < 200 or > 299)
            throw Fail("PUT", url, putCode, putBody);
    }

    private static async Task<(int Code, string Body)> SendAsync(
        HttpClient http, HttpMethod method, string url, string? json, CancellationToken token)
    {
        using var request = new HttpRequestMessage(method, url);
        if (json != null)
            request.Content = new StringContent(json, Encoding.UTF8, "application/json");

        using HttpResponseMessage response = await http.SendAsync(request, token).ConfigureAwait(false);
        string body = await response.Content.ReadAsStringAsync(token).ConfigureAwait(false);
        return ((int)response.StatusCode, body);
    }

    private static void DropInjected(JsonObject obj)
    {
        var drop = new List<string>();
        foreach (KeyValuePair<string, JsonNode?> prop in obj)
        {
            if (prop.Key.Equals("degraded", StringComparison.OrdinalIgnoreCase) ||
                prop.Key.Equals("pending_reboot", StringComparison.OrdinalIgnoreCase))
            {
                drop.Add(prop.Key);
            }
        }

        foreach (string key in drop)
            obj.Remove(key);
    }

    private static bool SubmittedReboot(string body, out bool reboot)
    {
        reboot = false;
        try
        {
            if (JsonNode.Parse(body) is not JsonObject obj || obj["reboot"] is not JsonValue value)
                return false;
            reboot = value.GetValue<bool>();
            return true;
        }
        catch (JsonException)
        {
            return false;
        }
        catch (InvalidOperationException)
        {
            return false;
        }
    }

    private static InvalidOperationException Fail(string method, string url, int code, string body)
        => new($"{method} {url} failed: HTTP {code}{Environment.NewLine}{Clip(body)}");

    private static string Clip(string body)
    {
        const int max = 4000;
        if (body.Length <= max)
            return body;
        return body[..max] + Environment.NewLine + "...";
    }
}
