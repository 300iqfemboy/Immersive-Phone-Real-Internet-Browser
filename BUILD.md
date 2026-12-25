# Build instructions (v0.9.11)

Target: Cyberpunk 2077 v2.50 (Windows x64).

## Native plugin

Requirements:
- Visual Studio 2022 with C++ desktop development and Windows SDK.
- RED4ext.SDK, commit `0f5eba42a4cf3a1161ad3de0b4ed6f1901ec169e`.
- [REDGraph SDK v0.7.3](https://github.com/dimkatet/REDGraph/releases/tag/v0.7.3).

Open the x64 Native Tools Command Prompt for Visual Studio in the repository root. Set the paths to the two SDK include directories and compile:

```cmd
set RED4EXT_INCLUDE=C:\path\to\RED4ext.SDK\include
set REDGRAPH_INCLUDE=C:\path\to\REDGraph-SDK\include

cl /nologo /std:c++20 /EHsc /O2 /MD /LD /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DUNICODE /D_UNICODE /I"%RED4EXT_INCLUDE%" /I"%REDGRAPH_INCLUDE%" src\phone_screen_probe.cpp /link /OUT:ZBrowserPhoneTextureProbe.dll d3d12.lib bcrypt.lib user32.lib gdi32.lib
```

This builds the native plugin from the C++ source in `src/`.

## WebView2 browser host

Requirements: .NET 8 SDK for Windows, x64. NuGet restores WebView2 and Vortice.Direct3D11 automatically from the project file.

```powershell
dotnet publish host/BrowserWebView2Host.csproj -c Release -r win-x64 --self-contained false -o publish
```

This produces `BrowserWebView2Host.exe` and its runtime dependencies.

The compiled release is available under Releases. These commands document the project build configuration; a fresh build may not be byte-for-byte identical to the published binaries.
