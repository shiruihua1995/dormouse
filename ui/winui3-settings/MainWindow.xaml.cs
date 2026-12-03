using Microsoft.UI.Composition.SystemBackdrops;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media;

namespace WinUI3Settings;

public sealed partial class MainWindow : Window
{
    private readonly string? pipePath;
    private SettingsBridge? bridge;
    private bool updating;
    private bool busy;
    private bool closed;

    public MainWindow(string[] args)
    {
        InitializeComponent();
        pipePath = args.Skip(1).FirstOrDefault(a => a.StartsWith("--pipe=", StringComparison.Ordinal))?[7..];
        if (MicaController.IsSupported())
        {
            Root.Background = new SolidColorBrush(Microsoft.UI.Colors.Transparent);
            SystemBackdrop = new MicaBackdrop();
        }
        Activated += Window_Activated;
        Closed += (_, _) => { closed = true; bridge?.Dispose(); bridge = null; };
        _ = ConnectAsync();
    }

    private async Task ConnectAsync()
    {
        if (busy || closed) return;
        busy = true;
        SettingsPanel.IsEnabled = false;
        LegacyButton.IsEnabled = false;
        bridge?.Dispose();
        bridge = null;
        try
        {
            var connection = await SettingsBridge.ConnectAsync(pipePath);
            if (closed) { connection.Dispose(); return; }
            bridge = connection;
            var state = await bridge.RequestAsync("get_state");
            if (closed) return;
            ApplyState(state);
            ShowStatus("已连接睡鼠管家", InfoBarSeverity.Success);
            SettingsPanel.IsEnabled = true;
            LegacyButton.IsEnabled = true;
        }
        catch (Exception ex) { Disconnect(ex); }
        finally { busy = false; }
    }

    private async Task ExecuteAsync(string op, object? value = null)
    {
        if (busy || bridge is null || closed) return;
        busy = true;
        SettingsPanel.IsEnabled = false;
        LegacyButton.IsEnabled = false;
        try
        {
            ApplyState(await bridge.RequestAsync(op, value), op is "set_remind_lead" or "set_poll_interval");
            ShowStatus("已连接睡鼠管家", InfoBarSeverity.Success);
        }
        catch (BridgeCommandException ex)
        {
            try { ApplyState(await bridge.RequestAsync("get_state")); }
            catch (Exception refreshError) { Disconnect(refreshError); return; }
            ShowStatus(ex.Message, InfoBarSeverity.Error);
        }
        catch (Exception ex) { Disconnect(ex); }
        finally
        {
            busy = false;
            SettingsPanel.IsEnabled = bridge is not null && !closed;
            LegacyButton.IsEnabled = bridge is not null && !closed;
        }
    }

    private void ApplyState(SettingsState state, bool refreshInputs = false)
    {
        updating = true;
        try
        {
            Autostart.IsOn = state.Autostart;
            Tray.IsOn = state.MinimizeToTray;
            Remind.IsOn = state.Remind;
            if (refreshInputs || Lead.FocusState == FocusState.Unfocused) Lead.Text = state.RemindLead.ToString();
            if (refreshInputs || Poll.FocusState == FocusState.Unfocused) Poll.Text = state.PollInterval.ToString();
            Theme.SelectedIndex = state.Theme switch { "light" => 0, "dark" => 1, "system" => 2, _ => -1 };
            if (Content is FrameworkElement root)
                root.RequestedTheme = state.Theme switch { "light" => ElementTheme.Light, "dark" => ElementTheme.Dark, _ => ElementTheme.Default };
        }
        finally { updating = false; }
    }

    private void Disconnect(Exception ex)
    {
        bridge?.Dispose();
        bridge = null;
        SettingsPanel.IsEnabled = false;
        LegacyButton.IsEnabled = false;
        ShowStatus("无法连接设置服务：" + ex.Message, InfoBarSeverity.Error);
    }

    private void ShowStatus(string message, InfoBarSeverity severity)
    {
        Status.Title = message;
        Status.Severity = severity;
    }

    private async void Window_Activated(object sender, WindowActivatedEventArgs args)
    {
        if (args.WindowActivationState != WindowActivationState.Deactivated && bridge is not null && !busy)
            await ExecuteAsync("get_state");
    }

    private async void Reconnect_Click(object sender, RoutedEventArgs e) => await ConnectAsync();
    private async void Legacy_Click(object sender, RoutedEventArgs e) => await ExecuteAsync("open_legacy_settings");
    private async void OpenConfig_Click(object sender, RoutedEventArgs e) => await ExecuteAsync("open_program_config");
    private async void CheckUpdate_Click(object sender, RoutedEventArgs e) => await ExecuteAsync("check_update");

    private async void Toggle_Changed(object sender, RoutedEventArgs e)
    {
        if (updating || busy || bridge is null) return;
        if (sender == Autostart) await ExecuteAsync("set_autostart", Autostart.IsOn);
        else if (sender == Tray) await ExecuteAsync("set_minimize_to_tray", Tray.IsOn);
        else if (sender == Remind) await ExecuteAsync("set_remind", Remind.IsOn);
    }

    private async void Theme_Changed(object sender, SelectionChangedEventArgs e)
    {
        if (!updating && !busy && bridge is not null && Theme.SelectedItem is ComboBoxItem item && item.Tag is string theme)
            await ExecuteAsync("set_theme", theme);
    }

    private async void Lead_Click(object sender, RoutedEventArgs e)
    {
        if (!int.TryParse(Lead.Text, out int value) || (value != 0 && (value < 5 || value > 600)))
        { ShowStatus("提醒提前量须为 0 或 5～600 秒。", InfoBarSeverity.Error); return; }
        await ExecuteAsync("set_remind_lead", value);
    }

    private async void Poll_Click(object sender, RoutedEventArgs e)
    {
        if (Poll.Text.Length == 0 || Poll.Text.Any(c => c < '0' || c > '9') ||
            !int.TryParse(Poll.Text, out int value) || value < 10)
        { ShowStatus("请输入不小于 10 的整数秒数。", InfoBarSeverity.Error); return; }
        await ExecuteAsync("set_poll_interval", value);
    }
}
