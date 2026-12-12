# NaikAVPlayer Windows MSI Installer Guide

This guide covers building, customizing, deploying, upgrading, repairing, uninstalling, and troubleshooting the Windows Installer (`.msi`) package for **NaikAVPlayer**.

---

## 1. Prerequisites (Build Machine)

To generate the MSI installer locally or in CI/CD:

| Tool | Requirement | Notes |
| --- | --- | --- |
| **OS** | Windows 10 or Windows 11 (x64) | PowerShell 5.1+ |
| **CMake** | `>= 3.16` | Tested with CMake 3.30.5 |
| **Visual Studio / MSVC** | Visual Studio 2022 (or 2019) with *Desktop development with C++* | Uses static CRT (`/MT`) so no VC++ Redistributable install is needed |
| **Windows 10/11 SDK** | Complete desktop SDK (`um/x64`, `ucrt/x64`, headers) | Auto-selected by `generate_msi.ps1` |
| **Git** | Any recent Git for Windows | Used by CMake `FetchContent` for SDL3, Dear ImGui, and NFD |
| **.NET 8 SDK / WiX Toolset v5** | WiX Toolset `v5.x` (`wix.exe`) | If `wix.exe` is absent, `generate_msi.ps1` auto-installs WiX `5.0.2` locally into `.tools\wix\` via `dotnet tool` and registers `WixToolset.UI.wixext` |
| **Windows SDK `signtool.exe`** *(Optional)* | Required only when signing | Used when `-Sign`, `-CertThumbprint`, or `-CertPfx` is supplied |

---

## 2. Generating & Managing the MSI Installer

### Interactive Menu (`generate_msi.bat`)

Run `generate_msi.bat` without arguments (from Command Prompt, PowerShell, or double-click) to open the interactive management menu:

```text
================================================
       NaikAVPlayer MSI Installer Generator
================================================

 [1] Create MSI Installer
 [2] Clean Previously Generated Installers
 [3] Clean Build Artifacts and Dependencies
 [4] Clean All and Create Fresh MSI Installer
 [5] Validate Build Environment and Dependencies
 [6] Exit
```

- Options **[2]**, **[3]**, and **[4]** request confirmation (`[y/N]`) before deleting files.
- Source code, assets, licenses, and user configurations are never deleted.

### Non-Interactive CLI Usage (CI/CD & Automation)

```bat
generate_msi.bat --build               &rem Reuse valid build artifacts and create MSI installer
generate_msi.bat --clean-installer     &rem Clean previously generated installers, staging, and logs
generate_msi.bat --clean-dependencies  &rem Clean build artifacts and downloaded dependencies
generate_msi.bat --rebuild             &rem Clean all artifacts/deps and build fresh MSI installer
generate_msi.bat --validate            &rem Validate compiler, WiX Toolset, and runtime dependencies
generate_msi.bat --help                &rem Display usage information
```

In PowerShell, prefix with `.\` (e.g., `.\generate_msi.bat --build`). Pass-through flags (such as `-RunTests`, `-VersionOverride 1.0.1`, `-Sign`) are forwarded to `generate_msi.ps1`.

### Direct PowerShell Usage

```powershell
.\generate_msi.ps1
```

If Windows PowerShell blocks script execution (`running scripts is disabled on this system`), run with a process-scoped bypass or allow local scripts for your user account:

```powershell
# Option 1: Single-run bypass (no policy changes)
powershell -NoProfile -ExecutionPolicy Bypass -File .\generate_msi.ps1

# Option 2: Allow for current PowerShell session only, then run .\generate_msi.ps1
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass
.\generate_msi.ps1

# Option 3: Allow local scripts for your Windows user account (one-time)
Set-ExecutionPolicy -Scope CurrentUser -ExecutionPolicy RemoteSigned
```

### Common Script Parameters

```powershell
# Full clean Release build + run CTest suite + generate & validate MSI
.\generate_msi.ps1 -RunTests

# Override package version (e.g., to test upgrading from 1.0.0 to 1.0.1)
.\generate_msi.ps1 -VersionOverride 1.0.1

# Reuse existing build-msi Release binary and re-package/validate only
.\generate_msi.ps1 -SkipClean -SkipBuild

# Clean previous installer artifacts (.msi, .sha256, .wixpdb) before building
.\generate_msi.bat -CleanInstallerArtifacts

# Clean all local build, staging, and installer artifacts without building
.\generate_msi.bat -CleanOnly
# (or with -CleanTools to also remove .tools\wix\)

# Sign both NaikAVPlayer.exe and the MSI with a certificate thumbprint or PFX
.\generate_msi.ps1 -Sign -CertThumbprint "<SHA1_THUMBPRINT>"
.\generate_msi.ps1 -Sign -CertPfx "C:\certs\codesign.pfx" -CertPassword "<PASSWORD>"
```

### Generated Release Artifacts (`dist/installer/`)

- `NaikAVPlayer_<Version>_<Architecture>.msi` (e.g., `NaikAVPlayer_1.0.0_x64.msi`)
- `NaikAVPlayer_<Version>_<Architecture>.msi.sha256`
- `build_and_packaging.log`

---

## 3. Installer Architecture & Features

- **Framework**: WiX Toolset v5 (`installer/Package.wxs`) with `WixUI_FeatureTree` branding (`banner.bmp`, `dialog.bmp`, `License.rtf`, `app_icon.ico`).
- **Install Scope**: Per-machine 64-bit (`C:\Program Files\NaikAVPlayer\` by default, customizable via UI or `INSTALLFOLDER`).
- **Offline Self-Contained Payload**:
  - `NaikAVPlayer.exe` (statically linked `/MT` CRT, Dear ImGui, NFD, embedded icon & manifest)
  - `SDL3.dll` (SDL 3.4.0)
  - FFmpeg n8.1.2 LGPL v3 shared libraries (`avcodec-62.dll`, `avformat-62.dll`, `avutil-60.dll`, `avfilter-11.dll`, `swresample-6.dll`, `swscale-9.dll`)
  - Bundled Noto Sans fonts (`assets/fonts/`) and application icons (`assets/app_icon.*`)
  - License and attribution bundle (`LICENSE`, `licenses/*`)
  - Excluded to minimize size: `ffmpeg.exe`, `ffplay.exe`, `ffprobe.exe`, unused `avdevice-62.dll`, PDBs, `.lib` import libraries, and repository test media.
- **Shortcuts**:
  - Start Menu: `NaikAVPlayer\NaikAVPlayer`
  - Desktop shortcut (optional feature `DesktopShortcut`)
- **Non-Intrusive File Associations (optional feature `FileAssociations`)**:
  - Registers `NaikAVPlayer.Media`, `Applications\NaikAVPlayer.exe`, `OpenWithProgids`, and Windows Default Apps `Capabilities` for `.mp4`, `.mkv`, `.avi`, `.mov`, `.webm`, `.m4a`, `.aac`, `.ac3`, `.mp3`, `.wav`, `.flac`, `.ogg`, `.opus`, `.wma`, and `.mka`.
  - **Never overwrites** existing extension defaults or `UserChoice`.
- **Per-User Data Preservation**:
  - Installed builds detect `installed.flag` (or `Program Files`) and store `player_settings.txt`, `playlist.m3u8`, `imgui.ini`, and `screenshots/` in `%APPDATA%\NaikAVPlayer\`.
  - Upgrades and uninstallation never delete `%APPDATA%\NaikAVPlayer\`.

---

## 4. End-User & Enterprise Deployment Commands

All `msiexec` operations modifying per-machine `Program Files` / `HKLM` require an **Administrator** command prompt or UAC elevation.

### Interactive Installation
Double-click `NaikAVPlayer_1.0.0_x64.msi` or run:
```powershell
msiexec /i dist\installer\NaikAVPlayer_1.0.0_x64.msi
```

### Silent Installation (Default Settings)
```powershell
msiexec /i dist\installer\NaikAVPlayer_1.0.0_x64.msi /qn /norestart /L*v install.log
```

### Silent Installation with Custom Directory & Selective Features
```powershell
# Install to D:\Apps\NaikAVPlayer without Desktop shortcut or File Associations
msiexec /i dist\installer\NaikAVPlayer_1.0.0_x64.msi /qn INSTALLFOLDER="D:\Apps\NaikAVPlayer" REMOVE="DesktopShortcut,FileAssociations" /L*v install.log
```

### Verify Checksum Before Deploying
```powershell
Get-FileHash dist\installer\NaikAVPlayer_1.0.0_x64.msi -Algorithm SHA256
Get-Content dist\installer\NaikAVPlayer_1.0.0_x64.msi.sha256
```

### Upgrade, Repair, and Uninstall
- **Upgrade**: Install a newer version MSI (`NaikAVPlayer_1.0.1_x64.msi`) directly; Windows Installer `MajorUpgrade` automatically replaces the older version while preserving `%APPDATA%\NaikAVPlayer\`. Downgrades are blocked.
- **Repair**:
  ```powershell
  msiexec /fa dist\installer\NaikAVPlayer_1.0.0_x64.msi /qn /L*v repair.log
  ```
- **Silent Uninstall**:
  ```powershell
  msiexec /x dist\installer\NaikAVPlayer_1.0.0_x64.msi /qn /norestart /L*v uninstall.log
  ```

---

## 5. Troubleshooting

| Symptom | Cause | Resolution |
| --- | --- | --- |
| `running scripts is disabled on this system` (`UnauthorizedAccess`) | PowerShell `ExecutionPolicy` is set to `Restricted` | Run `Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass` then `.\generate_msi.ps1`, or run `powershell -NoProfile -ExecutionPolicy Bypass -File .\generate_msi.ps1` |
| `Missing build dependency: WiX Toolset` in offline build | `.tools\wix\wix.exe` not cached and no internet for `dotnet tool install` | Pre-install WiX v5 (`dotnet tool install -g wix --version 5.0.2`) and `wix extension add --global WixToolset.UI.wixext/5.0.2` while online |
| `CVTRES : fatal error CVT1107` or incomplete Windows SDK | A newer Windows SDK version on the machine is partially installed | `generate_msi.ps1` automatically checks `um\<arch>` and `ucrt\<arch>` completeness and selects the newest complete SDK |
| `Error 1925` / Access Denied during silent install | `msiexec /i ... /qn` launched from a non-elevated terminal | Run from an **Administrator** PowerShell/Command Prompt |
| Settings not saved when installed to `Program Files` | Missing `installed.flag` next to `NaikAVPlayer.exe` | Run Repair (`msiexec /fa ...`) so `installed.flag` is restored; installed builds write settings to `%APPDATA%\NaikAVPlayer\` |
| Checking detailed installer failures | Windows Installer error occurred | Inspect the verbose log generated with `/L*v msi_debug.log` or `dist\installer\build_and_packaging.log` |
