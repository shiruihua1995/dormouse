# WinUI 3 settings trial

On Windows x64, install Visual Studio Build Tools with C++ support, a Windows SDK, CMake 3.21 or newer, and a .NET SDK capable of targeting .NET 8. The native compatibility fixes cover the reported VS2017 Build Tools (MSVC 19.16) and Windows SDK 10.0.17763 errors; the full application build should still be verified on that toolchain. From the repository root, configure the opt-in native build and run its tests:

```powershell
cmake -S . -B build-winui -A x64 -DHIBERNATE_CTL_WINUI_SETTINGS=ON
cmake --build build-winui --config Release --parallel
ctest --test-dir build-winui -C Release --output-on-failure --no-tests=error
```

Build the unpackaged x64 settings application:

```powershell
dotnet build ui/winui3-settings/DormouseSettings.csproj -c Release -p:Platform=x64
```

The project defaults to Windows App SDK `1.8.260921001`. To try another version, pass for example `-p:WindowsAppSDKVersion=2.7.0` to `dotnet build`. Its local `nuget.config` enables nuget.org even when the user-level configuration has no package sources. The app is self-contained and does not require a separately installed .NET 8 runtime.

The ordinary CMake build leaves the trial disabled. The settings application's output and its runtime dependencies must be deployed together beside `hibernate-ctl.exe` when testing the opt-in build.
