# WinUI 3 settings trial

On Windows x64, install Visual Studio 2022 with the Desktop development with C++ workload, the Windows SDK, CMake 3.21 or newer, and the .NET 8 SDK. From the repository root, configure the opt-in native build and run its tests:

```powershell
cmake -S . -B build-winui -A x64 -DHIBERNATE_CTL_WINUI_SETTINGS=ON
cmake --build build-winui --config Release --parallel
ctest --test-dir build-winui -C Release --output-on-failure --no-tests=error
```

Build the unpackaged x64 settings application:

```powershell
dotnet build ui/winui3-settings/DormouseSettings.csproj -c Release -p:Platform=x64
```

The ordinary CMake build leaves the trial disabled. The settings application's output and its runtime dependencies must be deployed together beside `hibernate-ctl.exe` when testing the opt-in build.
