using Microsoft.UI.Xaml;

namespace WinUI3Settings;

public partial class App : Application
{
    private Window? window;

    public App() => InitializeComponent();

    protected override void OnLaunched(LaunchActivatedEventArgs args)
    {
        window = new MainWindow(Environment.GetCommandLineArgs());
        window.Activate();
    }
}
