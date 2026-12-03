using System.IO.Pipes;
using System.Text;
using System.Text.Json;

namespace WinUI3Settings;

// A single connection and one outstanding request: responses have no request IDs.
internal sealed class SettingsBridge : IDisposable
{
    private readonly NamedPipeClientStream pipe;
    private readonly StreamReader reader;
    private readonly StreamWriter writer;

    private SettingsBridge(NamedPipeClientStream pipe)
    {
        this.pipe = pipe;
        reader = new StreamReader(pipe, new UTF8Encoding(false, true), false, 4096, true);
        writer = new StreamWriter(pipe, new UTF8Encoding(false), 4096, true) { AutoFlush = true, NewLine = "\n" };
    }

    public static async Task<SettingsBridge> ConnectAsync(string? path)
    {
        const string prefix = @"\\.\pipe\";
        if (path is null || !path.StartsWith(prefix, StringComparison.OrdinalIgnoreCase))
            throw new InvalidOperationException("请从正在运行的睡鼠管家打开设置。 ");
        string name = path[prefix.Length..];
        if (!name.StartsWith("DormouseSettings-", StringComparison.Ordinal) || name.Contains('\\') || name.Contains('/'))
            throw new InvalidOperationException("设置连接地址无效。");
        var pipe = new NamedPipeClientStream(".", name, PipeDirection.InOut, PipeOptions.Asynchronous);
        try
        {
            using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(3));
            await pipe.ConnectAsync(timeout.Token);
            return new SettingsBridge(pipe);
        }
        catch { pipe.Dispose(); throw; }
    }

    public async Task<SettingsState> RequestAsync(string op, object? value = null)
    {
        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        string json = value is null ? JsonSerializer.Serialize(new { op }) : JsonSerializer.Serialize(new { op, value });
        await writer.WriteLineAsync(json.AsMemory(), timeout.Token);
        string? line = await reader.ReadLineAsync(timeout.Token);
        if (line is null) throw new IOException("连接已关闭。");
        using var response = JsonDocument.Parse(line);
        var root = response.RootElement;
        if (!root.GetProperty("ok").GetBoolean())
            throw new BridgeCommandException(root.TryGetProperty("error", out var error) ? error.GetString() ?? "操作失败。" : "操作失败。");
        var state = root.GetProperty("state");
        return new SettingsState(state.GetProperty("autostart").GetBoolean(),
            state.GetProperty("minimize_to_tray").GetBoolean(), state.GetProperty("remind").GetBoolean(),
            state.GetProperty("remind_lead").GetInt32(), state.GetProperty("theme").GetString() ?? "system",
            state.GetProperty("poll_interval").GetInt32());
    }

    public void Dispose() { writer.Dispose(); reader.Dispose(); pipe.Dispose(); }
}

internal sealed record SettingsState(bool Autostart, bool MinimizeToTray, bool Remind, int RemindLead, string Theme, int PollInterval);
internal sealed class BridgeCommandException(string message) : Exception(message) { }
