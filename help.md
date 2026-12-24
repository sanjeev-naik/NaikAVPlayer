# NaikAVPlayer Build, Usage & Architecture Guide

This document describes how to configure, compile, install, run, profile, and troubleshoot NaikAVPlayer across supported platforms.

---

## 1. Linux Binary Compatibility Limitation & Prerequisites

> [!IMPORTANT]
> **Linux Binary Compatibility Limitation:**
> Linux executables built in the CI environment (on modern Ubuntu runners) are **not uploaded to official GitHub Release artifacts**. 
> 
> Because CI binaries depend on modern C runtime symbol versions (`glibc` requirements such as `GLIBC_2.34`+), C++ standard library runtimes (`libstdc++.so.6`), and dynamic system libraries (e.g., GTK3), binaries compiled in CI may fail to run on older Linux distributions (such as Ubuntu 20.04/22.04 LTS or older Debian/RHEL systems).
> 
> **Linux users should build NaikAVPlayer from source directly on their target operating system.** This ensures the resulting binary matches the target environment's local library versions and GLIBC ABI.
> 
> **Future Portable Builds Roadmap:**
> Linux release artifact uploads will be resumed once a portable, universally compatible packaging workflow (such as an older baseline toolchain container build, AppImage bundle, or Flatpak package) is established.

### Host Platform Prerequisites & Toolchain Setup

NaikAVPlayer requires a C++17 compliant compiler and CMake 3.16+.

#### Linux (Ubuntu / Debian, including Raspberry Pi OS)
```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential \
  cmake \
  pkg-config \
  libavcodec-dev \
  libavformat-dev \
  libavutil-dev \
  libswscale-dev \
  libswresample-dev \
  libavfilter-dev \
  libgtk-3-dev \
  libxss-dev \
  libasound2-dev \
  libpipewire-0.3-dev \
  ccache
```

> [!IMPORTANT]
> `libasound2-dev` and `libpipewire-0.3-dev` (or `libpulse-dev` as an alternative to either) are **required**, not optional. SDL3 detects audio backends via `pkg-config` at CMake configure time; without at least one of these, it silently builds with only its `dummy`/`disk` drivers, and NaikAVPlayer fails at launch with `Could not initialize SDL3: No available audio device`. This only affects Linux — Windows audio (WASAPI) ships in the OS SDK, so there's no equivalent package to miss. See [Section 9: Troubleshooting](#9-troubleshooting) for the configure-time check that now guards against this.

#### Linux (Fedora / RHEL)
```bash
sudo dnf install -y \
  gcc-c++ \
  cmake \
  pkg-config \
  ffmpeg-free-devel \
  gtk3-devel \
  libXScrnSaver-devel \
  alsa-lib-devel \
  pipewire-devel \
  ccache
```

#### Linux (Arch Linux)
```bash
sudo pacman -S --needed \
  base-devel \
  cmake \
  pkgconf \
  ffmpeg \
  gtk3 \
  alsa-lib \
  libpipewire \
  ccache
```

#### Windows (Native MSVC / Ninja / MinGW-w64)
- **CMake (version 3.16+)**: Build generator.
- **MSVC (Visual Studio 2019/2022) or MinGW-w64 GCC / Clang**: C++17 compiler toolchain (with Ninja optional for single-config MSVC builds).
- **FFmpeg**: Prebuilt shared libraries are automatically downloaded into `thirdparty/ffmpeg/` during CMake configure.
- **SDL3, Dear ImGui, nativefiledialog-extended (NFD)**: Automatically fetched and built from source via CMake `FetchContent`.

---

## 2. Compilation & Local Cross-Compilation Guide

NaikAVPlayer supports native builds on your local system as well as local cross-compilation across architectures.

---

### Workflow 1: Development Build (`Debug`)

Intended for active daily development, debugging with GDB/LLDB, and running unit tests (note: single-config generators default `CMAKE_BUILD_TYPE` to `Release` if omitted, so pass `-DCMAKE_BUILD_TYPE=Debug` explicitly):

```bash
# 1. Configure for local development (Debug mode)
cmake -B build-debug -DCMAKE_BUILD_TYPE=Debug -DPLATFORM=LINUX

# 2. Build executable & unit test runner
cmake --build build-debug -j$(nproc)

# 3. Run unit tests (headless SDL drivers optional for CI/SSH)
ctest --test-dir build-debug --output-on-failure
```

*Windows (MinGW):*
```powershell
cmake -B build-debug -G "MinGW Makefiles" -DPLATFORM=WINDOWS -DCMAKE_BUILD_TYPE=Debug
cmake --build build-debug -j
ctest --test-dir build-debug --output-on-failure
```

---

### Workflow 2: Production Release Build (`Release`)

Generates optimized release binaries (`-O3` / `/O2`) configured specifically for your host system:

```bash
# 1. Configure for production release (Release is the default on single-config generators)
cmake -B build -DCMAKE_BUILD_TYPE=Release -DPLATFORM=LINUX

# 2. Compile release binary & test suite
cmake --build build -j$(nproc)

# 3. Run unit tests
ctest --test-dir build --output-on-failure
```

*Windows (MSVC Native — Visual Studio 2022 multi-config):*
```cmd
cmake -B build -G "Visual Studio 17 2022" -A x64 -DPLATFORM=WINDOWS
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```
*(Produces `build\Release\NaikAVPlayer.exe`.)*

*Windows (MSVC + Ninja single-config — from a VS 2022 x64 Developer Command Prompt):*
```cmd
cmake -B build -G Ninja -DPLATFORM=WINDOWS -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```
*(Produces `build\NaikAVPlayer.exe`. If multiple Windows SDK versions are installed and the newest is incomplete, initialize the prompt with a complete SDK version via `VsDevCmd.bat -arch=x64 -winsdk=10.0.22621.0`, or run `generate_msi.bat` which auto-selects a complete SDK — see [Section 9](#9-troubleshooting).)*

*Windows (MinGW):*
```powershell
cmake -B build -G "MinGW Makefiles" -DPLATFORM=WINDOWS -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

---

### Workflow 3: Sanitizers & Coverage (Linux)

```bash
# AddressSanitizer + UndefinedBehaviorSanitizer (Debug)
cmake -B build-sanitizers -DCMAKE_BUILD_TYPE=Debug -DENABLE_SANITIZERS=ON -DPLATFORM=LINUX
cmake --build build-sanitizers -j$(nproc)
ASAN_OPTIONS=detect_leaks=1 LSAN_OPTIONS="suppressions=$PWD/tests/lsan.supp" \
  SDL_AUDIO_DRIVER=dummy SDL_VIDEODRIVER=offscreen \
  ctest --test-dir build-sanitizers --output-on-failure

# ThreadSanitizer (Debug; coverage is automatically disabled)
cmake -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DENABLE_TSAN=ON -DPLATFORM=LINUX
cmake --build build-tsan -j$(nproc)
TSAN_OPTIONS="halt_on_error=1 history_size=7 suppressions=$PWD/tests/tsan.supp" \
  SDL_AUDIO_DRIVER=dummy SDL_VIDEODRIVER=offscreen \
  ctest --test-dir build-tsan --output-on-failure

# Capture & filter gcov/lcov coverage from a Release build (GCC 15 / lcov 2.x compatible)
lcov --directory build --capture --output-file coverage.info --ignore-errors negative,unused,gcov,inconsistent,inconsistent
lcov --remove coverage.info '/usr/*' '*/thirdparty/*' '*/tests/*' --output-file coverage.info --ignore-errors negative,unused,gcov,inconsistent,inconsistent
lcov --list coverage.info --ignore-errors negative,unused,gcov,inconsistent,inconsistent
```

---

### Local Cross-Compilation Guides

#### A. Cross-Compiling for ARM64 / Raspberry Pi (`aarch64-linux-gnu`)

To build binaries for ARM64 target platforms (e.g., Raspberry Pi 4/5) from an x86_64 Linux host machine:

1. Install cross-compiler on host:
   ```bash
   sudo apt-get install -y gcc-aarch64-linux-gnu g++-aarch64-linux-gnu
   ```
2. Configure and cross-compile:
   ```bash
   cmake -B build-arm64 \
     -DCMAKE_SYSTEM_NAME=Linux \
     -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
     -DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc \
     -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
     -DPLATFORM=LINUX \
     -DNAIKAV_FORCE_BUNDLED_FFMPEG=OFF
   cmake --build build-arm64 -j$(nproc)
   ```


> [!IMPORTANT]
> **ARM64 is the one configuration that links the system FFmpeg.** Everywhere
> else — Windows and Linux x86_64 — CMake downloads a current bundled build.
> On `aarch64` it deliberately does not, because the distro's FFmpeg is what
> carries the V4L2 M2M hardware decoding a Raspberry Pi needs. That means the
> ARM64 build compiles against whatever version the target ships, which can be
> several major releases behind: Pi OS Bookworm is FFmpeg 5.1, Ubuntu 22.04 is
> 4.4, while the bundled build is 8.x.
>
> Every version-sensitive API therefore goes through `src/core/FFmpegCompat.hpp`,
> which is the single place any threshold is stated and which degrades each
> feature to its pre-existing behaviour rather than failing to build. The tree
> compiles cleanly against FFmpeg 4.4 through 8.x. Two consequences worth
> knowing on a Pi: the HDR unpack runs single-threaded (the threaded swscale API
> is FFmpeg 7.1+), and HDR10+/Dolby Vision per-frame metadata needs 7.0+, so
> older systems tone map statically. Neither is an error; both are reported
> honestly in the HDR panel.
>
> Passing `-DNAIKAV_FORCE_BUNDLED_FFMPEG=ON` overrides this and downloads the
> bundled build on ARM64 too — which gets the newer features but **breaks V4L2
> M2M hardware decoding**, so it is the wrong default for a Pi.

#### B. Cross-Compiling for Windows on Linux (MinGW-w64)

To build Windows 64-bit executables from a Linux development machine:

1. Install MinGW cross-toolchain:
   ```bash
   sudo apt-get install -y mingw-w64
   ```
2. Configure and cross-compile:
   ```bash
   cmake -B build-windows \
     -DPLATFORM=WINDOWS \
     -DCMAKE_SYSTEM_NAME=Windows \
     -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
     -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++
   cmake --build build-windows -j$(nproc)
   ```

### Advanced Build Options

All are supported across configurations:

| Option | Default | Purpose |
|---|---|---|
| `-DENABLE_SANITIZERS=ON` | `OFF` | AddressSanitizer + UndefinedBehaviorSanitizer |
| `-DENABLE_TSAN=ON` | `OFF` | ThreadSanitizer |
| `-DTREAT_WARNINGS_AS_ERRORS=OFF` | `ON` | Disable `-Werror` |
| `-DENABLE_COVERAGE=OFF` | `ON` | gcov/lcov coverage instrumentation |
| `-DNAIKAV_FORCE_BUNDLED_FFMPEG=ON` | `OFF` | Force downloading the bundled BtbN FFmpeg archive even on Linux ARM64 (where system FFmpeg via `pkg-config` is used by default; breaks V4L2 M2M on Raspberry Pi) |
| `-DPLATFORM=LINUX\|WINDOWS` | autodetected | Target platform selection |

The `RelWithDebInfo` and `MinSizeRel` build types are also supported.

---

### Install & Uninstall

**Windows MSI Installer:**
Generate a self-contained Windows x64 MSI installer (`dist/installer/NaikAVPlayer_<Version>_x64.msi`) via `generate_msi.bat` (or `.\generate_msi.ps1`, including `-Offline` mode). The WiX v5 installer maintains a constant `UpgradeCode`, avoids duplicate Windows Installed Apps entries across same-version rebuilds and upgrades, displays `ExistingInstallDlg` (`Upgrade`, `Repair`, `Reinstall`, `Uninstall`, `Cancel`, with downgrade blocking and corrupted-install detection), and stores user settings (`player_settings.txt`), playlists (`playlist.m3u8`), ImGui state (`imgui.ini`), and screenshots (`screenshots/`) under `%APPDATA%\NaikAVPlayer\`. See [README_INSTALLER.md](README_INSTALLER.md) for full details.

**Linux Debian/Ubuntu `.deb` Installer (Recommended):**
Build a self-contained `.deb` package (`dist/linux/naikavplayer_<Version>_<arch>.deb`) installed under `/opt/naikavplayer/` with a `/usr/bin/naikavplayer` symlink, desktop launcher (with `%U` and `MimeType=`), icon, and documentation/licenses:
```bash
./generate_deb.sh
# Options: --build-dir <dir> | --output-dir <dir> | --skip-build

sudo apt install ./dist/linux/naikavplayer_1.0.0_amd64.deb
naikavplayer
sudo apt remove naikavplayer
```
The script verifies with `readelf`/`ldd` that `RUNPATH` is `$ORIGIN/lib` with no build-tree path leaks or missing shared libraries before packing, and emits a matching `.sha256` checksum.

**Linux (`/usr/local/` via `cmake --install`):**
```bash
sudo cmake --install build
```
Installs `NaikAVPlayer`, `libSDL3.so*` (with SONAME symlink), bundled FFmpeg `.so*` (preserving symlinks), `assets/app_icon.bmp`, and `assets/fonts/` into `<bindir>/lib` and `<bindir>/assets` so `INSTALL_RPATH ($ORIGIN/lib)` resolves without the build tree.

**Linux Uninstall (`cmake --install` builds):**
```bash
sudo cmake --build build --target uninstall
```
*(Do not rename a CMake build directory after configuring — `install_manifest.txt` and `cmake_uninstall.cmake` record the configured build path.)*

---

## 3. Running the Player

**Windows (PowerShell — MSVC Visual Studio generator):**
```powershell
.\build\Release\NaikAVPlayer.exe
```

**Windows (PowerShell — Ninja or MinGW single-config):**
```powershell
.\build\NaikAVPlayer.exe
```

**Linux:**
```bash
./build/NaikAVPlayer
```

**Opening a media file via CLI:**
```bash
./build/NaikAVPlayer "/path/to/video.mp4"
```

**Running with Pipeline Diagnostics & Profiling Overlay:**
```bash
./build/NaikAVPlayer --metrics "/path/to/video.mp4"
```

**Viewing console log output (Windows):**
```powershell
.\build\Release\NaikAVPlayer.exe --console "C:\path\to\video.mp4"   # MSVC VS generator
.\build\NaikAVPlayer.exe --console "C:\path\to\video.mp4"           # Ninja / MinGW
```
The Windows build is a GUI-subsystem executable, so it has no console of its
own and its log output (file open, decode, DSP, playback-state messages) is
discarded by default. `--console` attaches the app to the terminal that
launched it and routes that output there. It does nothing when the app is
started by double-click (no parent console) and is ignored on Linux, where
the same output already goes to the terminal.

> [!NOTE]
> Console attachment is opt-in rather than automatic. A GUI-subsystem process
> that silently attaches to its parent console at startup matches a known
> console-hiding pattern used by malware, and generic antivirus heuristics
> score it accordingly — the same class of false positive that already moved
> the Windows release build from MinGW to MSVC. Requiring the flag keeps the
> diagnostics without the unprompted startup behavior.

---

## 4. UI Controls & Shortcuts

The user interface uses Dear ImGui with frosted translucency overlay, high-DPI font rendering, and animated on-screen Toast notifications.

### Media Selection & Batch Drag-and-Drop
- **Single File Drag-and-Drop**: Drag a single video or audio file onto the application window to open and play it immediately, replacing whatever playlist was previously active.
- **Batch Multi-File Drag-and-Drop**: Dropping *more than one* file onto the window collects and appends all dropped media files into the playlist in a batch, starting playback from the first newly added item.
- **Native File Dialog**: Click "Open Media File" or the folder icon in the controls dock to launch the platform-native file selector (automatically pauses background playback during file browsing).

### Fullscreen Mode, Mouse Gestures & Cursor Auto-Hide
- **Fullscreen Mode**: Toggle borderless fullscreen using `F11` or `Alt+Enter`.
- **Canvas Double-Click**: Double-clicking anywhere on the video canvas toggles fullscreen mode instantly.
- **Cursor & Controls Auto-Hide**: During active video playback, the mouse cursor and the ImGui controls dock automatically fade out after **2.5 seconds** of mouse/keyboard inactivity. Moving the mouse, scrolling, clicking, or pressing any key immediately restores visibility.
- **Exit Fullscreen / Application**: Pressing `Escape` exits fullscreen mode if active; if already in windowed mode, it cleanly exits the application.

### Volume & Audio Mute Controls
- **Dock Volume Slider**: Interactive volume slider with smooth linear software attenuation and instantaneous memcpy/memset bypasses for 0% and 100% states.
- **Volume Hotkeys**: Press `Up Arrow` to increase volume by +5%, and `Down Arrow` to decrease volume by -5%.
- **Mouse Wheel Adjustment**: Scrolling the mouse wheel over the video canvas adjusts volume up or down in 5% increments.
- **Mute / Unmute**: Click the speaker icon button in the controls dock or press `M` to toggle audio mute on/off with on-screen Toast feedback.

### Video Frame Screenshot Export (PNG)
- **Hotkey `S`**: Capture the current video frame as a lossless full-resolution PNG image (during Linux VA-API zero-copy playback, performs a one-time on-demand hardware-to-CPU frame transfer).
- **Output Directory**: Saved directly to the `screenshots/` directory relative to the executable/working directory.
- **Filename Formatting**: Automatically formatted as `NaikAVPlayer_<basename>_<YYYYMMDD_HHMMSS>_<time>.png` (e.g. `NaikAVPlayer_sample_20260820_212500_01m23s.png`).
- **Toast Notifications**: Surfaces an on-screen toast displaying the saved filepath on success, or an error description if capture fails.

### Audio Track Selection & External Audio
- **Controls Dock Audio Button (`[Audio]`)**: Click the headphone icon button in the controls dock bar to open the audio tracks popup menu.
  - **Embedded Audio Streams**: Lists all audio streams present in the container with language tags, titles, codecs (e.g. AAC, Opus, FLAC, AC3, DTS, TrueHD), channel layouts (Stereo, 5.1, 7.1), and sample rates.
  - **External Audio Tracks**: Select and play loaded external audio tracks with auto-synced A/V clock pacing.
  - **Load External Audio File**: Native file picker to load standalone audio files (`.m4a`, `.aac`, `.ac3`, `.mp3`, `.wav`, `.flac`, `.ogg`, `.opus`, `.wma`, `.mka`).
  - **Remove External Audio**: Unloads external audio and automatically restores the default embedded track.
  - **Disable Audio (Mute Stream)**: Turns off audio decoding and routes silent frames.
- **Hotkey `B`**: Press `B` to cycle sequentially through available audio streams (Off -> Embedded -> External -> Off) with on-screen Toast feedback.

### Subtitle Selection, External Files & Timing Delay
- **Controls Dock Subtitle Button (`[CC]`)**: Click the closed-caption icon button to open the subtitle track selection popup menu:
  - Select `Off`, embedded container subtitle streams (SRT, ASS/SSA, WebVTT, MOV Text), or external subtitle files.
  - **Load External Subtitle File**: Native file picker to load standalone subtitle files (`.srt`, `.vtt`, `.ass`, `.ssa`, `.sub`).
  - **Automatic Sidecar Detection**: External subtitle files adjacent to the media file with matching names are automatically detected and loaded on open.
  - **Delay Offset Adjustment**: Fine-tune subtitle sync in 50ms steps (`-50ms` / `+50ms` / `Reset`).
- **Hotkey `V`**: Cycle through available subtitle tracks (Off -> Embedded -> External -> Off).
- **Hotkeys `G` / `H`**: Decrease or increase subtitle presentation timing delay by 50ms (-0.05s / +0.05s) with on-screen Toast notification.
- **High-Contrast Backdrop**: Subtitles are rendered against a dark rounded translucent background box (`rgba(5, 5, 8, 0.78)`) with high-contrast white text for crisp readability across both bright and dark scenes.

### Playback Speed Control (0.25x – 2.0x)
- **Controls Dock Speed Button (`[Speed]`)**: Click the dedicated Speedometer icon button next to Resolution in the dock bar to open the speed popup:
  - Continuous slider (`0.25x` to `2.0x`).
  - One-click preset buttons (`0.25x`, `0.5x`, `0.75x`, `1.0x (Normal)`, `1.25x`, `1.5x`, `1.75x`, `2.0x`) with active checkmarks.
  - Fine-tuning step buttons (`-0.1x`, `Reset 1.0x`, `+0.1x`).
- **Hotkeys**: Press `[` to decrease speed by 0.25x, `]` to increase speed by 0.25x, and `Backspace` to reset to normal (1.0x).
- **Real-Time Resampling**: Uses SDL3 dynamic audio stream frequency resampling (`SDL_SetAudioStreamFrequencyRatio`) synchronized with master audio/video clock pacing for pitch-preserving speed changes.

### Loop Playback Mode
- **Controls Dock Loop Button (`[Loop]`)**: Click the loop icon button in the transport group (`[<<] [Play/Pause] [Stop] [>>] [Loop]`) to toggle continuous playback. The button lights up with a cyan accent glow when active.
- **Hotkey `L`**: Press `L` to toggle continuous loop mode on/off with on-screen Toast feedback.

### Playlist Panel & Auto-Advance
- **Controls Dock Playlist Button**: Click the list icon button next to Subtitles in the controls dock to open the Playlist panel.
  - **Add Files...**: Native multi-select file picker to append one or more media files.
  - **Add Folder...**: Native folder picker; appends every supported media file found directly in that folder (not subfolders), sorted alphabetically.
  - **Reorder**: Drag any row to a new position in the list using ImGui drag-and-drop.
  - **Remove**: Click a row's `x` button, or select a row and press `Delete`.
  - **Double-click** a row to jump straight to playing it.
  - **Repeat mode**: `Off` / `All` / `One`, and a **Shuffle** toggle -- both apply once playback naturally reaches end-of-file, independently of the transport `[Loop]` button (which always just repeats the current file and takes priority over the playlist while it's on).
- **Hotkey `P`**: Press `P` to toggle the Playlist panel.
- **Persistence**: Playlist contents save as `playlist.m3u8` and settings (`playlist_current_index`, `playlist_repeat_mode`, `playlist_shuffle`) persist in `player_settings.txt`.

### Real-Time Audio Visualizer (Modes & Palettes)
- **Automatic Audio-Only Mode**: Activates when loading audio-only files (MP3, AAC, FLAC, OGG, WAV, etc.), excluding embedded album art from video pipelines.
- **4 Visualizer Modes**:
  1. **Neon Equalizer Bars (Default)**: 64 logarithmic frequency bands covering ~20 Hz to 20 kHz, smoothed with fast attack and exponential decay, gravity-falling peak cap indicators, floor reflections, and bass-reactive central ambient glow.
  2. **Smooth Waveform**: Continuous oscillating audio oscilloscope ribbon with multi-layer glow and gradient fill.
  3. **Radial Audio Disc**: 360-degree circular visualizer with rotating vinyl disc aesthetics, pulsating center bass ring, and radiating frequency spikes.
  4. **Mirrored Stereo Spectrum**: Symmetrical top-and-bottom frequency equalizer bars meeting at a glowing horizon line.
- **4 Color Palettes**: `Cyberpunk` (Cyan/Magenta), `Sunset Fire` (Amber/Hot Pink), `Mint Emerald` (Mint/Emerald), and `Electric Violet` (Aqua/Purple).

### Diagnostics HUD & Telemetry Metrics
- **Hotkey `D`** or CLI flag `--metrics`: Toggles real-time HUD displaying player states, playback clock drift, hardware/software decoder details, queue depths, frame pacing, and HDR/Colorimetry characteristics. The HDR section is read-only here -- it reports the tone mapping state and whether the picture adjustment is active; the controls that change them live in the HDR panel (`C`) and the picture adjustment panel (`Shift+C`).
- **The overlay does not cost frames.** The five video properties it reads every frame are fetched with `try_lock` against the decoder mutex, falling back to the last known value when the video thread is mid-conversion. Before that, those reads blocked the render thread for a median of 80 ms per frame against a 16.7 ms budget -- turning the HUD on measurably slowed playback, which defeats the point of a diagnostic. A displayed value may therefore be one frame stale under load; these are properties that change rarely or never during playback.

### Audio Processing & DSP Panel
- **Hotkey `A`** or Dock `[EQ]` Button: Toggles the dedicated Audio Processing overlay for parametric 5-band EQ, noise gate, compressors, limiter, crossover, EBU R128 loudness, 3D surround, stereo widener, balance, channel routing, and live FFT spectrum visualizer.

### HDR Tone Mapping Panel
- **Hotkey `C`** or Dock `[HDR]` Button: Toggles the HDR -> SDR tone mapping panel. (`C` for *color*; `H` is already taken by the subtitle-delay increment.)
- **Source / Status**: Reports the file's HDR standard and whether the pipeline is actually tone mapping it, including the source and display peak luminances it resolved, and marks the line `[dynamic]` when a per-frame curve is genuinely in use.
- **HDR -> SDR tone mapping**: Master on/off. Off shows the raw HDR signal, which a non-HDR display renders dark and desaturated -- useful for comparing the two side by side.
- **Display peak**: Peak brightness of your display, 50-1000 nits. 100 nits is the SDR reference; raise it only for a brighter panel.
- **Override source peak**: Off by default, in which case the peak the content was graded for is read from the file. Tick it to force a value (100-10000 nits, logarithmic) for files whose metadata is wrong. Seeded from whatever the automatic choice arrived at, so ticking the box does not itself change the picture. Too high and the picture comes out dim; too low and highlights clip.
- **Follow HDR10+ / Dolby Vision metadata**: On by default. Maps each frame from the peak that frame actually reaches instead of mapping the whole file from one static peak. Only does anything for files that carry per-frame metadata — and a hardware decoder may strip it, in which case the status line will not say `[dynamic]` and the panel says so explicitly rather than looking broken.
- **Adapt resolution to keep frame rate**: On by default. Tone maps at a smaller size when the machine cannot keep up and returns to full size when it can, showing the size currently in use. Costs sharpness under load; turning it off means late and dropped frames instead, which on heavy content looks like flashing.
- Settings apply to the next decoded frame (no seek or reopen needed) and persist in `player_settings.txt` as `hdr_tone_map_enabled`, `hdr_target_peak_nits`, `hdr_source_peak_nits`, `hdr_dynamic_metadata` and `hdr_adaptive_resolution`. The two sliders apply live while dragging and only write to disk once released, so a drag does not re-seek the pipeline dozens of times a second. All remain adjustable while an SDR file is playing, in which case they apply to the next HDR file opened.

### Picture Adjustment Panel
- **Hotkey `Shift+C`** or Dock `[Color]` Button: Toggles the picture adjustment panel — brightness, contrast, saturation and white balance. Shares the `C` mnemonic with the HDR panel because the two are the colour pair; every plain letter that would have read as *picture* was already bound.
- **Applies to every source, HDR and SDR alike.** This is the difference between this panel and the HDR one next door: the tone mapper's controls are peak-luminance figures for a curve that only exists on a PQ or HLG source, so on an SDR file they correctly read *not applicable*. These act on the encoded picture, so they mean the same thing on every file the player can open.
- **Status**: `Neutral`, `Pending` (settings are off neutral but no converted frame has carried them yet), or `Active` — marked `[folded into tone mapping]` when the frame is also being tone mapped, or `[hardware accelerated]` when white balance & tint are applied on the GPU.
- **Brightness** (-100 to +100): Additive offset in 8-bit code units. Lifts or crushes black along with everything else; for opening up a dark picture, contrast is usually the better control.
- **Contrast** (0.25 to 3.0): Multiplier about mid grey. Mid grey is the pivot and survives any setting; above 1 clips both ends.
- **Saturation** (0.0 to 3.0): Distance of each pixel from its own BT.709 luma. 0 is monochrome.
- **Temperature** (3000 K to 12000 K, logarithmic): The white point to render as white. **Lower is warmer, higher is cooler** — the same direction as a camera's white-balance dial, which is the opposite of what a hotter number suggests. 6500 K is neutral. These are real white-point gains derived from the Planckian locus (Kim et al. cubic fit), not a cosmetic tint, so the ends of the range are genuinely strong. Logarithmic because a linear kelvin slider would spend two thirds of its travel above neutral.
- **Tint** (-100 to +100): The green-magenta axis, at right angles to temperature. Negative green, positive magenta.
- **Reset to neutral**: Back to the identity, which also puts the pipeline back on its cheaper path.
- **Cost & Acceleration Tiers**:
  - **Neutral**: An exact no-op — frames take the same path they would with the panel closed, byte for byte.
  - **Folded into Tone Mapping**: On an HDR source being tone mapped, the adjustment is **free**: white balance, brightness, and contrast fold directly into the tone mapper's existing output lookup table, and saturation runs inside the existing tone mapping loop.
  - **Hardware Accelerated on GPU (White Balance & Tint)**: When adjusting temperature or tint alone while brightness, contrast, and saturation remain neutral, the video pipeline **stays on the zero-copy native hardware path** (`useNative = true`) in planar YUV. Linear per-channel gains are applied directly on the GPU during texture presentation via SDL3's `SDL_SetTextureColorModFloat`. CPU overhead is **~0%**, allowing high-framerate 4K and smooth playback even on low-power devices like Raspberry Pi. The panel displays: *"Hardware accelerated: white balance & tint applied on GPU with zero CPU overhead."*
  - **Software CPU Conversion (Non-Linear Controls)**: Adjusting brightness, contrast, or saturation requires pixel-level manipulation that cannot be handled via a single texture multiplier. This falls back to the multi-threaded CPU conversion pass (`ColorAdjuster`).
- **Resolution while active**: When software CPU conversion is active, the adjusted path converts at no more than the size the window can actually show (`capToDisplaySize`), because the cost is strictly per output pixel and the letterbox blit discards the rest. So an active adjustment can hand back fewer pixels than the resolution selector asked for — the plain YUV path never does this. On a 4K source with saturation off neutral that is the difference between 42 ms and roughly a quarter of that into a 1080p window. The Diagnostics HUD reports the size really produced.
- Settings apply to the next decoded frame (no seek or reopen needed) and persist in `player_settings.txt` as `color_brightness`, `color_contrast`, `color_saturation`, `color_temperature_k` and `color_tint`. Sliders apply live while dragging and only write to disk once released, for the same reason the HDR sliders do: while paused, persisting means a re-decode, and one per drag frame would tear the pipeline down dozens of times a second. Values loaded from the settings file are range-checked against the same limits the sliders use, so a hand-edited file cannot park the pipeline somewhere the UI has no way to undo.
- **One corner worth knowing**: on an HDR file with tone mapping switched *off*, turning an adjustment on also changes how the uncorrected picture is tagged for the display (packed RGB is always presented as sRGB, where the YUV path would have been presented as BT.2020), so the picture shifts by more than the adjustment alone. That mode is a deliberately uncorrected view in the first place; with tone mapping on, which is the default, this does not arise.
- The Diagnostics HUD (`D`) carries a matching read-only `Picture Adjust:` line. Unlike its `Tone Mapping:` line, that one is shown for every source — *off* is a real answer here rather than *not applicable*.

### Keyboard Shortcuts & Gestures

| Key / Gesture | Action |
| :--- | :--- |
| **`Spacebar`** | Toggle Play / Pause (or replay from `ENDED`) |
| **`F11`** / **`Alt+Enter`** | Toggle Fullscreen Mode |
| **`Double-Click`** (on video) | Toggle Fullscreen Mode |
| **`M`** | Toggle Audio Mute / Unmute |
| **`Up Arrow`** / **`Down Arrow`** | Increase / Decrease Volume (±5%) |
| **`Mouse Wheel`** (over video) | Adjust Volume Up / Down (±5%) |
| **`S`** | Capture Screenshot / Export Current Video Frame as PNG |
| **`B`** | Cycle Audio Tracks (Off -> Embedded -> External -> Off) |
| **`V`** | Cycle Subtitle Tracks (Off -> Embedded -> External -> Off) |
| **`G`** / **`H`** | Adjust Subtitle Synchronization Delay (-50ms / +50ms) |
| **`Left Arrow`** / **`Right Arrow`** | Seek backward / forward by 10 seconds |
| **`[`** / **`]`** | Decrease / Increase playback speed by 0.25x (0.25x – 2.0x) |
| **`Backspace`** | Reset playback speed to normal (1.0x) |
| **`L`** | Toggle Continuous Loop Mode |
| **`P`** | Toggle Playlist Panel |
| **`Delete`** (in Playlist panel) | Remove selected item from playlist |
| **`D`** | Toggle Diagnostics HUD overlay & pipeline profiling metrics |
| **`A`** | Toggle Audio Processing panel (EQ, noise gate, compressor, multiband compressor, limiter, crossover, loudness, 3D surround, widener, balance, channel/device/format selection) |
| **`C`** | Toggle HDR -> SDR Tone Mapping panel (on/off toggle, display peak luminance) |
| **`Shift+C`** | Toggle Picture Adjustment panel (brightness, contrast, saturation, colour temperature, tint) |
| **`Escape`** | Exit Fullscreen (if in fullscreen) or Exit application |

---

## 4a. Source Layout

Sources are grouped by subsystem under `src/`. Headers are included by that subsystem-relative path (e.g. `#include "audio/dsp/DspChain.hpp"`), which is why manual compiles and static analysis both need `-I src` / `-I src/`:

```text
src/
├── app/       main.cpp, resource.rc, app.manifest — entry point, SDL window/event loop, render loop, CLI flags, Win32 DLL hardening & icon/version/DPI manifest
├── audio/     AudioDecoder.{hpp,cpp}, AudioTrack.hpp — decode, resample, SDL callback, track models, output selectors
│   └── dsp/   header-only DSP module (see Section 5b)
├── core/      ThreadSafeQueue.hpp, MetricRing.hpp, PipelineMetrics.hpp, FFmpegCompat.hpp, LocalPathGuard.hpp
├── media/     Demuxer.{hpp,cpp} — local-only packet reading, multi-stream track enumeration and routing
├── player/    PlayerController.{hpp,cpp} — state machine, track switching, seeking, settings persistence
├── playlist/  header-only queue/repeat/shuffle/M3U8 module (see Section 5f)
├── subtitle/  SubtitleDecoder.{hpp,cpp}, SubtitleTrack.hpp — decoding, parsing, sync, sanitization
├── ui/        PlayerUI.{hpp,cpp} — ImGui controls dock, diagnostics HUD, audio panel, subtitle overlay
└── video/     VideoDecoder.{hpp,cpp}, D3D11VideoProcessor.hpp, VaapiEglProcessor_linux.hpp, ToneMapper.hpp, ColorAdjust.hpp, FrameExporter.hpp — HW/SW decode, D3D11 zero-copy/HLSL/VideoProcessorBlt (Windows), VA-API/DRM_PRIME/EGL DMA-BUF zero-copy & GLSL BT.2390 (Linux), frame conversion, CPU HDR→SDR tone mapping, picture adjustment, PNG screenshot export

installer/     Package.wxs, CustomUI.wxs, NaikMsiHelper.{cpp,def}, assets/ — WiX Toolset v5 Windows x64 MSI installer & native upgrade/uninstall helper
generate_deb.sh — Linux Debian/Ubuntu (.deb) self-contained installer package builder
```


`src/audio/dsp/` is entirely header-only: `AudioDspSettings.hpp` (settings struct, the 9 presets, and genre mapping), `Biquad.hpp`, `ParametricEQ.hpp`, `NoiseGate.hpp`, `Compressor.hpp`, `MultibandCompressor.hpp`, `Limiter.hpp`, `Crossover.hpp`, `DspChain.hpp`, `LoudnessMeter.hpp`, `LoudnessNormalizer.hpp`, `LoudnessPrescan.hpp`, `ReplayGainTags.hpp`, `SpatialDownmixer.hpp`, `Surround3D.hpp`, `StereoWidener.hpp`, `BalanceControl.hpp`, `SpectrumAnalyzer.hpp`, `DspMath.hpp`.

> [!NOTE]
> `DspMath.hpp` exists so this module never depends on `M_PI`, which is a POSIX extension rather than standard C++. libstdc++ exposes it from `<cmath>` by default and SDL3's `SDL_stdinc.h` defines it as a fallback, but MSVC only defines it when `_USE_MATH_DEFINES` is set *before* the first `<cmath>` include — an ordering constraint these headers cannot guarantee, since `AudioDecoder.hpp` includes them ahead of any SDL header. Use `naikav::dsp::kPi` in new DSP code, not `M_PI`.

---

## 5. Hardware Acceleration & Dynamic Fallback

- **Windows Decoders:** Tries `h264_d3d11va`, `h264_dxva2`, `h264_qsv`, `h264_cuvid`.
- **Linux Decoders & Zero-Copy Pipeline:** Probes native `AVHWDeviceContext` backends (`VAAPI` with runtime `libva.so.2` `vaQueryConfigProfiles`/`VAEntrypointVLD` **and** per-profile `vaQuerySurfaceAttributes` `maxWidth`/`maxHeight` validation, then `DRM`) first, then codec-specific fallbacks (`h264_qsv`/`h264_cuvid`/`h264_v4l2m2m`, `hevc_v4l2m2m`/`hevc_qsv`/`hevc_cuvid`, `vp9_qsv`/`vp9_cuvid`, `av1_qsv`/`av1_cuvid`). `*_qsv` candidates are pre-checked with `AV_HWDEVICE_TYPE_QSV` before opening; unsupported profiles (e.g. AV1 on Intel Gen9.5) and resolutions above hardware caps (e.g. 8K H.264 > 4096×4096 on Gen9.5) skip cleanly to multi-threaded software decode (`libdav1d` / `h264` / `hevc`). When SDL3 uses OpenGL/GLES2 with `EGL_EXT_image_dma_buf_import`, `VaapiEglProcessor` (`src/video/VaapiEglProcessor_linux.hpp`, `#ifdef __linux__`) keeps `VASurface`s in VRAM via async `vaExportSurfaceHandle(DRM_PRIME_2)` (with `av_hwframe_map()` fallback), caches `EGLImageKHR`s per `VASurfaceID`, supports 0-based Intel `iHD` surface IDs, handles `NV12`/`P010LE` (`uIs10Bit` exact range scaling, modifier-free retry), runs GPU BT.2390 PQ/HLG tone mapping + color adjustments, and falls back to CPU readback + SDL texture if `setFrame()` fails. On Linux, `m_decodedFrameQueue` is tightened for `>= 7680x4320` (8K) to `1` frame (HW, preventing VCS/Wayland fence pile-up) and `3` frames (SW, cutting RSS).
- **Dynamic Software Fallback:** If hardware decoder initialization fails or encounters runtime surface mapping errors, the decoder pipeline releases the hardware context, configures software `h264`, and resubmits pending packets seamlessly without crashing or dropping playback state.
- **Raspberry Pi 5 note:** The BCM2712 SoC has no hardware H.264 M2M decode block (only HEVC, via `rpi-hevc-dec`), so `h264_v4l2m2m` always fails to open for H.264 content on Pi 5 and the pipeline falls back to software `h264` decoding by design — see [Section 9](#9-troubleshooting).

---

## 5a. Pipeline Backpressure & Deadlock Prevention

The single demuxer thread reads both the video and audio packet streams via `av_read_frame`, so if a push into either queue ever blocked indefinitely, packet delivery to *both* streams would silently stop — for example, nothing drains the audio packet queue while the audio device is paused (a seek catch-up, or simply the user pausing playback). `ThreadSafeQueue` (`src/core/ThreadSafeQueue.hpp`) provides two bounded push variants used in place of a plain blocking `push()` wherever a producer thread cannot afford to stall:

- **`push_wait_or_drop(value, timeoutMs, dropCleanup)`**: waits up to `timeoutMs` for room, then drops the oldest queued entry (invoking `dropCleanup` on it, if given) and pushes anyway. This is the structural backstop for the demuxer's video/audio packet pushes and the video decode thread's push into the decoded frame queue (all with a 500ms timeout) — no matter what stalls the consumer (a paused device, a wedged hardware decoder, a stuck render loop), the producer thread always returns and keeps making progress.
- **`push_drop_oldest(value, dropCleanup)`**: never waits at all — drops the oldest entry immediately if full. Used for audio packets specifically while the audio consumer is known to be idle (paused, or mid seek catch-up), since waiting on a consumer that isn't running serves no purpose.

> [!NOTE]
> Queue capacities are counted in packets (video 100, subtitle 100) but what matters for the audio queue is the *time* it holds, and that varies by two orders of magnitude between codecs: an AAC packet is ~23 ms while a TrueHD access unit is under 1 ms. So the audio bound is sized dynamically in `openFile()` (`applyAudioQueueCapacity()` / `audioQueuePacketsForFormat()`):
>
> - **150–4000 packets when the file has video.** Requests enough packets to hold 3 seconds (`kAudioQueueSeconds`) of that stream's audio based on `frame_size` and `sample_rate`, clamped to `[150, 4000]`. Ordinary codecs (AAC, Opus) stay on the 150-packet floor, while short-packet codecs (e.g. TrueHD at 40 samples/packet) scale up (3600 packets) so the demuxer can buffer audio through `prerollVideo()` without blocking and starving video packets.
> - **150 packets (`kAudioQueueMinPackets`) for audio-only.** Such a file never prerolls, and a larger bound is actively wrong there: the demuxer would read a short file to EOF and report end-of-stream while playback is still paused at the start.

This also replaced the previous PTS-based `throttleCatchupReadahead()` mechanism that capped video read-ahead during seek catch-up: the queue's own bounded-wait-then-drop behavior now throttles read-ahead naturally, tracking actual decoder throughput instead of a fixed "1 second past target" heuristic. See [Section 9](#9-troubleshooting) for the hang symptom this fixes, and `tests/tests.cpp` (`T7b`, `T7c`, and the "rapid consecutive seek recovery" integration case) for the regression coverage.

---

## 5b. Audio DSP & Loudness Pipeline

Every decoded audio buffer runs through a fixed, in-place signal chain inside the SDL3 audio callback (`AudioDecoder::decodeAndResample()`, `src/audio/AudioDecoder.cpp`), entirely as interleaved `AV_SAMPLE_FMT_FLT` — never the S16 device format — until the very last step:

```text
decode -> resample (swresample, libsoxr engine, selectable quality) -> DSP chain
  (parametric EQ -> noise gate -> compressor -> multiband compressor
   -> bass-management crossover -> lookahead limiter)
  -> loudness normalization (EBU R128 real-time, two-pass-primed, or tag-primed)
  -> 3D surround -> stereo widener -> balance -> spectrum analyzer (read-only tap)
  -> final safety limiter -> TPDF dither -> device-format truncation
  (S16 / S32 / F32) -> device output
```

- **DSP chain** (`src/audio/dsp/`): hand-rolled `Biquad`/`ParametricEQ` (RBJ cookbook, 5 bands -- frequency, Q, and gain all independently adjustable per band, with 64-bit `double` filter state/accumulation to prevent low-frequency roundoff noise), `NoiseGate` (downward expander below threshold, the mirror of `Compressor`, with its own short detector-smoothing stage so a sustained tone's own zero-crossings don't chatter the gate open/closed), `Compressor` (soft-knee, linked-multichannel detection), `MultibandCompressor` (splits into low/mid/high bands via two Linkwitz-Riley crossovers, each band compressed independently by its own `Compressor`; the bands sum back to a flat *magnitude/energy* response at the default 1:1 ratios -- an allpass identity, not sample-for-sample time-domain identity, since there's a frequency-dependent phase rotation through each crossover point), `Crossover` (Linkwitz-Riley 4th-order: always-available LFE-channel lowpass, plus an optional bass-redirect mode that highpasses every other channel and sums exactly what was removed into the LFE channel -- true bass management, not just LFE tone control), and `Limiter` (a short internal lookahead delay line plus fast attack, running *after* the crossover and outside the master bypass crossfade so summed bass-redirect peaks are bounded and lookahead latency stays constant across bypass toggles, with a hard-ceiling backstop for the remaining rare case). Orchestrated by `DspChain`, disabled by default -- every stage is a true no-op (0 dB / 1:1 ratio / 0 dB ceiling) until configured, so wiring it into the pipeline didn't change existing playback behavior on its own.
- **Loudness normalization** (`src/audio/dsp/LoudnessMeter.hpp` / `LoudnessNormalizer.hpp` / `LoudnessPrescan.hpp` / `ReplayGainTags.hpp`): wraps a minimal `libavfilter` graph (`abuffer -> ebur128 -> abuffersink`) for real-time momentary/integrated LUFS, reading FFmpeg's own metadata output (`lavfi.r128.M`/`.I`) rather than a hand-rolled K-weighting/gating implementation -- loudness *measurement* needs to match the real ITU-R BS.1770 spec to mean anything, unlike the DSP effects above. By default, applies a heavily-smoothed (multi-second) real-time gain correction toward a configurable LUFS target. Two ways to prime it with a whole-file figure instead of that real-time ramp, both feeding `LoudnessNormalizer::primeWithPrescannedLufs()`, checked in this order: (1) `naikav::dsp::readTaggedLoudnessAsLufs()` reads a `R128_TRACK_GAIN`/`REPLAYGAIN_TRACK_GAIN` (or `_ALBUM_` fallback) container tag if present -- no decoding needed at all; (2) failing that, `naikav::dsp::prescanIntegratedLufs()` does a decode-only (no video, no device I/O) pass over the whole file. Either way, priming applies from the very first block instead of ramping in, and survives `reset()` (called on seek) instead of dropping back to zero gain.
- **Automatic genre-based presets** (`AudioDspSettings.hpp`'s `presetForGenreTag()`): opt-in (`autoGenrePresetEnabled`) -- on file open, `PlayerController::applyGenrePresetIfEnabled()` reads the container's genre tag and, via simple case-insensitive keyword matching (not a real genre taxonomy), applies a matching canned preset, preserving the toggle itself so it doesn't turn itself off after one use.
- **3D Surround, Stereo Widener & Balance** (`Surround3D.hpp` / `StereoWidener.hpp` / `BalanceControl.hpp`): run after loudness normalization, on the final output-channel-count buffer. `Surround3D` synthesizes spatial ambience on any stereo output (including plain stereo sources); `StereoWidener` does mid-side width adjustment; `BalanceControl` attenuates whichever channel the balance is pulled away from (the classic mixer "balance" behavior, not a mono-source "pan"). All three are 2-channel-only no-ops on other channel counts, all disabled/centered by default.
- **Virtual Surround downmix** (`SpatialDownmixer.hpp`): when `AudioChannelOption::VIRTUAL_SURROUND` is selected and the source is a directly-supported discrete surround layout (2.1/5.1/5.1(back)/7.1), folds it down to stereo with positional delay/filter cues instead of a flat downmix matrix, so the device still only ever receives 2 channels but retains a spatial impression of the original layout.
- **Spectrum analyzer** (`SpectrumAnalyzer.hpp`): reads the final post-DSP-chain signal (downmixed to mono), accumulating it into a ring buffer and running a hand-rolled iterative radix-2 Cooley-Tukey FFT (1024-point, Hann-windowed) every full non-overlapping block (~21ms at 48kHz). The resulting dB-scaled magnitude-per-bin spectrum is exponentially smoothed frame-to-frame and exposed via `getMagnitudesDb()`, a self-synchronized snapshot getter with its own internal mutex -- the UI thread reads it without needing `AudioDecoder`'s `m_dspMutex` at all. Automatically engaged during audio-only playback (`AudioDecoder::setVisualizerActive(!m_hasVideo)`) without mutating `spectrumAnalyzerEnabled`, and opt-in via `spectrumAnalyzerEnabled` in the Audio panel for video files. A pure display tap: it never modifies the signal, and is a true no-op while both `spectrumAnalyzerEnabled` and `m_visualizerActive` are false.
- **Not implemented (deliberately scoped out)**: real HRTF/binaural rendering (the above are hand-rolled ambience/positional-cue synthesis, not a convolution against a measured head-related impulse response dataset -- no such dataset is vendored, and fabricating one would be dishonest) and true gapless playback/crossfade -- a real playlist/track-queue engine now exists (see [Section 5f](#5f-playlist-architecture)), but sample-accurate gapless transitions and crossfade need cross-instance `AudioDecoder` handoff and a dedicated crossfade DSP stage on top of it, a larger architectural addition than anything else in this section. Today's auto-advance opens and starts the next file the same way manually opening a new file does (brief re-init gap, no crossfade).
- **Resampler**: `swr_alloc_set_opts2`'s `"resampler"` AVOption is set to `"soxr"` (SoX Resampler) instead of swresample's own default engine, for better stopband rejection. This project's vendored FFmpeg build has libsoxr compiled in (confirmed via `--enable-libsoxr` in its `ffmpeg -version` configuration string); if a build ever lacks it, `av_opt_set()` fails gracefully and swresample's own (still correct, just lower-quality) resampler is used instead. `ResamplerQuality` (Low/Medium/High/Very High, panel dropdown, applied on next file open) maps to soxr's `"precision"` AVOption (16/20/28/33 bits); Medium (20 bits) matches this project's original, pre-selector default.
- **Resampler latency & zero-output blocks**: `swr_convert()` legally returns **0** while the resampler is still filling its internal buffer, and soxr's latency grows with the precision tier — so the higher the `ResamplerQuality`, the more often a decoded frame yields no output samples yet. This is a normal buffering state, *not* an error and *not* end of stream. `decodeAndResample()` treats it as "feed the resampler another frame" and loops. It must never fall through to setting `m_audioBufferSize = 0`, because `sdlAudioStreamCallback()` cannot distinguish that from a genuinely starved queue and would memset a full block of digital silence into an otherwise healthy stream — a hard discontinuity, audible as a click. See [Section 9](#9-troubleshooting) for the symptom this caused when it was mishandled.
- **Output format & device** (`AudioOutputBitDepth`, `AudioDecoder::setOutputDeviceName()`/`enumeratePlaybackDeviceNames()`): the internal pipeline is always float; `AudioOutputBitDepth` (S16 default / S32 / F32, panel dropdown) only controls the final device format. F32 skips truncation/dither entirely (lossless); S32 gets the same TPDF dither technique as S16, rescaled to a true 32-bit LSB. Device selection resolves a persisted device *name* (not ID, since `SDL_AudioDeviceID` values aren't stable across sessions) back to whatever ID currently matches it at `init()` time, falling back to the OS default if that device is no longer present.
- **Dither**: applied once, at the final float-to-device-format truncation in the SDL callback (skipped for F32 output) -- triangular (TPDF) dither, the sum of two independent uniform draws, decorrelating quantization error from the signal far better than plain rounding.
- **Thread safety**: `AudioDecoder::applyDspSettings()` lets the UI thread change any DSP/loudness parameter while the SDL audio callback thread concurrently calls `process()` on the same objects -- both sides take a single short-held mutex (`m_dspMutex`). `AudioDecoder::primeLoudnessPrescan()` (used internally by the two-pass/tag loudness paths above) takes the same lock. The older `dsp()`/`loudness()` raw accessors remain but are **not** synchronized; they're for tests and pre-playback setup only, not live control. Output format/device/resampler-quality/channel-option selectors are UI-thread-only settings applied before `init()`, not live-mutable during playback (matching `AudioChannelOption`'s existing rule).
- **Multichannel routing**: `AudioDecoder` preserves 2.1/5.1/5.1(back)/7.1 source layouts straight through to a matching multichannel `SDL_AudioSpec` when possible (see [Section 1](#1-linux-binary-compatibility-limitation--prerequisites) for the underlying audio backend prerequisites), with a stereo fallback if the device rejects it. A successful device open does not by itself prove real multichannel hardware is connected -- shared-mode audio APIs silently downmix -- so `AudioDecoder` also queries the device's native channel count via `SDL_GetAudioDeviceFormat` and surfaces both numbers in the Audio Processing panel. `AudioChannelOption::FORCE_STEREO`/`VIRTUAL_SURROUND` (panel dropdown, applied on next file open) let a user override automatic detection outright.
- **Config file**: all of the above persists in `player_settings.txt` (key=value lines: `dsp_enabled`, `eq_band0`-`eq_band4` plus per-band frequency/Q, `noise_gate_*`, `compressor_*`, `multiband_*`, `limiter_*`, `crossover_*` including bass redirect, `loudness_*`, `surround3d_*`, `widener_*`, `balance`, `auto_genre_preset_enabled`, `spectrum_analyzer_enabled`, `channel_option`, `output_bit_depth`, `output_device_name`, `resampler_quality`), with a tested fallback for the pre-existing legacy format (a single bare resolution integer).

---

## 5c. Audio-Only Playback Pipeline & Real-Time Visualizer

NaikAVPlayer provides a dedicated audio-only playback mode that activates automatically whenever a media file contains audio streams without a motion video stream (including MP3, AAC, FLAC, OGG, WAV):

- **Embedded Album Cover Art Handling (`AV_DISPOSITION_ATTACHED_PIC`)**: ID3 APIC / attached pictures are exposed by FFmpeg as video streams with the `AV_DISPOSITION_ATTACHED_PIC` or `AV_DISPOSITION_TIMED_THUMBNAILS` disposition. `Demuxer::open()` explicitly filters out attached picture streams when selecting `m_videoStreamIdx`, ensuring tracks with embedded artwork are accurately classified as audio-only media (`hasAudio() == true`, `hasVideo() == false`) without stalling the video decoder pipeline.
- **Timebase-Accurate Audio Clock**: `AudioDecoder::decodeAndResample()` converts decoded frame presentation timestamps directly from the stream timebase (`m_timeBase`, e.g., `1/14112000` for MP3) into seconds via `static_cast<double>(pts - startTime) * av_q2d(m_timeBase)`. This guarantees sample-accurate master clock progression at true 1.0x playback speed across all audio formats and sample rates.
- **Demuxer Backpressure for Audio Streams**: For audio-only media (`m_videoStreamIdx < 0`) outside seek catch-up, the demuxer uses blocking queue push `m_audioQueue.push(packet)` rather than dropping packets, preserving the full track buffer; during seek catch-up (`SeekCatchupMode != NONE`) it uses `push_drop_oldest()`, and external demuxers muted via `m_audioMuted` drop packets without clogging the shared queue.
- **Hardware-Accelerated Real-Time Visualizer**: When an audio-only file is loaded, `PlayerController` enables `AudioDecoder::setVisualizerActive(true)` and `PlayerUI::drawAudioVisualizer()` automatically renders an interactive audio visualizer across the viewport using Dear ImGui `ImDrawList` primitives (<0.1% CPU overhead):
  - **Neon Equalizer Bars (Default)**: 64 logarithmic frequency bands covering ~20 Hz to 20 kHz, smoothed with fast attack and exponential decay, gravity-falling peak cap indicators, floor reflections, and bass-reactive central ambient glow.
  - **Smooth Waveform**: Continuous oscillating audio oscilloscope ribbon with multi-layer glow and gradient fill.
  - **Radial Audio Disc**: 360-degree circular visualizer with rotating vinyl disc aesthetics, pulsating center bass ring, and radiating frequency spikes.
  - **Mirrored Stereo Spectrum**: Symmetrical top-and-bottom frequency equalizer bars meeting at a glowing horizon line.
  - **Vibrant Color Palettes**: `CYBER` (Cyan/Magenta), `SUNSET` (Amber/Hot Pink), `MINT` (Mint/Emerald), and `VIOLET` (Aqua/Purple).
  - **Telemetry Snapshots**: Self-synchronized thread-safe getters `getSpectrumMagnitudesDb()` (512 FFT bins) and `getWaveformSamples()` (1024 time-domain samples) feed the visualizer without requiring audio callback locks.

---

## 5d. Subtitle Pipeline (Internal & External)

NaikAVPlayer provides end-to-end subtitle handling supporting both embedded container streams and external sidecar files:

- **Embedded Subtitle Stream Detection & Routing**: `Demuxer::open()` enumerates all `AVMEDIA_TYPE_SUBTITLE` streams in the media file (e.g. SubRip/SRT, ASS/SSA, WebVTT, MOV Text). When a track is selected, the demuxer routes packets to `m_subtitleQueue` (bounded 100-packet queue). During seek operations, `m_subtitleQueue` is cleared and packet timestamps from stale seek epochs are rejected using `m_seekGeneration`.
- **External Subtitle File Support**: Users can load external subtitle files (`.srt`, `.vtt`, `.ass`, `.ssa`, `.sub`) through the native file dialog or hotkeys. External subtitle files adjacent to media files with matching names are automatically probed and loaded on file open. External subtitles are parsed upfront into memory (`<2ms`), enabling instant random seeks without disk I/O.
- **ASS Tag Stripping & Text Sanitization**: `sanitizeSubtitleText()` filters ASS override tags (e.g., `{\pos(x,y)}`, `{\an8}`, `{\b1}`, `{\c&H00FFFF&}`), normalizes ASS dialogue field headers and hard/soft breaks (`\N`, `\n`, `\h`), and strips standard HTML formatting tags (`<i>`, `<b>`, `<font>`).
- **Timing Synchronization & Delay Offset**: `SubtitleDecoder` matches active subtitle events against the video playback presentation timestamp (`currentPts`). Users can fine-tune subtitle synchronization in real-time in 50ms increments via the Subtitle menu or keyboard hotkeys (`G` / `H`), with delay offsets displayed in the UI.
- **Overlay Presentation & Video Contrast**: Subtitles are rendered directly over the video canvas in `PlayerUI::drawSubtitleOverlay()`. The overlay dynamically accounts for letterboxing/pillarboxing bounding boxes, centers multi-line text near the bottom edge above the controls dock, and renders text against a translucent dark rounded backdrop box (`rgba(5, 5, 8, 0.78)`) with high-contrast white text for legibility on both bright and dark scenes.
- **UI & Control Options**:
  - **Controls Dock**: `[CC]` icon button with popup menu for selecting `Off`, embedded tracks by language/title/codec, external tracks, loading new external files, and adjusting timing delay.
  - **Diagnostics HUD (`D`)**: Displays active subtitle track name and live `Subtitle Packet Q` depth.
  - **Hotkeys**: `V` cycles through available subtitle tracks; `G` / `H` adjusts delay offset (-/+50ms).

---

## 5e. Multiple Audio Track Switching & External Audio Architecture

NaikAVPlayer provides full multi-track audio stream discovery, selection, and external audio demuxing:

- **Multi-Stream Audio Discovery**: `Demuxer::open()` traverses all streams in the media container, identifying every stream with `AVMEDIA_TYPE_AUDIO`. It populates `m_audioTracks` with detailed stream metadata, including FFmpeg stream index, ISO 639-1/2 language tags (e.g., `eng`, `jpn`, `hin`, `und`), track titles (e.g., `Main Audio`, `Commentary`, `Surround 5.1`), codec descriptors (AAC, Opus, FLAC, AC3, DTS, TrueHD, Vorbis), channel layouts (Mono, Stereo, 5.1, 7.1), and sample rates.
- **Dynamic Audio Stream Switching**: When a new audio track is selected via `PlayerController::selectAudioTrack(int trackId)` or the `B` hotkey:
  1. The controller switches the active stream in `Demuxer` via `selectAudioStream(streamIdx)`.
  2. The demuxer flushes the audio packet queue (`m_audioQueue.clear()`) and increments `m_seekGeneration` to drop stale packets from the previous stream.
  3. The `AudioDecoder` re-initializes its `AVCodecContext` with the new stream's codec parameters without stopping video playback or dropping video frames.
  4. The audio master clock resumes sample-accurate pacing from the current video presentation timestamp.
- **External Audio File Demuxing & Synchronization**:
  - Standalone audio files (`.m4a`, `.aac`, `.ac3`, `.mp3`, `.wav`, `.flac`, `.ogg`, `.opus`, `.wma`, `.mka`) — including audio tracks inside video-bearing containers via `Demuxer::setAudioOnly()` — can be loaded concurrently with video.
  - A dedicated background `m_externalAudioDemuxer` thread is spawned (after attaching `pausedFlag` and `seekGeneration`) to demux packets from the external audio container into `m_audioQueue`.
  - On seek operations, `PlayerController::seek()` seeks both the primary video demuxer and the external audio demuxer in parallel, synchronizing catch-up, `isEOF()`, `getCurrentTime()`, and `getAudioCodecName()`.
  - Users can switch back and forth between external audio and embedded tracks at any time without losing the loaded external file reference (muting the inactive external demuxer via `m_audioMuted` when `Off` or an embedded track is active, and cleanly rebinding `AudioDecoder` when replacing an active external track).
- **Stream Muting & Silence Injections**: When audio is disabled (`trackId == -1`), `AudioDecoder` generates silent PCM frames at the configured device format, keeping the master clock progression stable.

---

## 5f. Playlist Architecture

NaikAVPlayer builds and plays a queue of local media files, with repeat/shuffle modes and M3U8 persistence:

- **Header-only data model** (`src/playlist/`, no SDL/FFmpeg/ImGui dependency, main-thread only): `PlaylistItem.hpp` (`id`, `path`, `displayName`, `MediaKind` classification, `isValid`), `MediaFileFilter.hpp` (extension-based `classifyMediaKind()`/`isSupportedMediaFile()`, the single source of truth also used by the "Add Files" dialog filter and folder-scan filtering), `PlaylistIO.hpp` (M3U/M3U8 parse/write), and `Playlist.hpp` (the queue itself). Matches this codebase's existing convention for FFmpeg/SDL/ImGui-free logic (`src/audio/dsp/*.hpp`, `src/core/ThreadSafeQueue.hpp`) — no `.cpp` counterpart, so it's implicitly picked up by both the app target and the `tests.cpp` unity build with no `CMakeLists.txt` changes.
- **Identity-based current-item tracking**: each `PlaylistItem` gets a stable `uint64_t id` on insert; `Playlist` tracks the *current item's id*, not a raw index, deriving the display index by lookup (`indexOfId()`). This means `move()` (drag-reorder) and `removeAt()` on other rows never disturb which item is "current" — no index-arithmetic bookkeeping to get wrong.
- **`removeAt()` on the current item**: whatever slides into that slot after the erase (the item that was previously next, or the new last item if the removed row was last) becomes current — i.e. "advance to next remaining item" falls out of the erase itself rather than a separate step.
- **`next()` / `previous()`**: respect `RepeatMode` (`Off` stops at the list end; `All` wraps in both directions; `One` replays the current item without advancing) and, when shuffle is on, walk a Fisher-Yates-shuffled permutation of indices (regenerated on shuffle-toggle or any structural change) instead of display order. Both skip over `isValid == false` entries automatically, bounded to one full pass so an all-invalid list returns `std::nullopt` instead of looping forever.
- **`addFolder()`**: a non-recursive `std::filesystem::directory_iterator` scan (top-level files only, not subfolders), filtered through `MediaFileFilter::isSupportedMediaFile()` and appended in alphabetical order.
- **M3U/M3U8 I/O** (`PlaylistIO.hpp`): parses `#EXTM3U`/`#EXTINF:duration,title` directives; resolves relative entries against the playlist file's own directory; delegates to `naikav::core::isNetworkOrRemotePath()` (`LocalPathGuard.hpp`) to skip URI schemes (`scheme://`), `pipe:` pseudo-URIs, Windows UNC shares (`\\server\share`, `//server/share`, `\\?\UNC\...`), and `\\.\` device paths on import (strictly offline-only); keeps a resolved-but-missing local path in the list with `isValid = false` rather than silently dropping it, so a broken entry stays visible instead of vanishing.
- **`PlayerController` integration**:
  - Owns a `naikav::playlist::Playlist m_playlist` member.
  - `openFile(path, resetPlaylist = true)` — the added `resetPlaylist` parameter defaults to `true` so the CLI-argument open, a single drag-and-drop, and the "Open File" dialog all continue to work unchanged *and* now also collapse the playlist to that one file, keeping "what's playing" and "what's queued" from disagreeing. `playlistPlayIndex()` / `playlistNext()` / `playlistPrevious()` call `openFile(path, false)` internally so playlist-driven navigation doesn't clobber the list it's iterating; all three go through the existing `stop()` + `openFile()` + `play()` sequence, never touching `m_videoQueue`/`m_audioQueue`/etc. directly.
  - `pollPlaylistAutoAdvance()`, called once per frame from `main.cpp`'s event loop: forces this frame's `ENDED`-transition check (by calling `getCurrentTime()`, so it has no ordering dependency on whatever else calls that this frame), and if the state is `ENDED`, calls `Playlist::next()` and opens/plays the result. Returns immediately if `next()` yields nothing (`RepeatMode::Off` at the end of the list) — playback just stays at `ENDED`, exactly as before this feature existed. The existing per-file `[Loop]` toggle needed no changes at all: it already keeps playback from ever reaching `ENDED` (see [Section 4](#4-ui-controls--shortcuts)'s Loop Playback Mode and the `ENDED` state note in the main `README.md`), so the playlist's own repeat mode only ever matters once `[Loop]` is off.
- **Multi-file drag-and-drop batching**: previously, `SDL_EVENT_DROP_FILE` was handled inline per-event, so a multi-file OS drag (SDL3 delivers one event per file, all within the same poll drain) called `openFile()` once per file and only the *last* one survived — each call tears down and replaces the previous session. `main.cpp` now collects all paths dropped within one `SDL_PollEvent` drain into a `std::vector`, then after the loop: exactly one path keeps the original single-file behavior; more than one calls `Playlist::addMany()` followed by `playlistPlayIndex()` on the first newly-added item.
- **NFD dialogs**: `openNativeMultiFileDialog()` (`NFD_OpenDialogMultipleU8_With`, `NFD::UniquePathSet`/`NFD::UniquePathSetPathU8` for cleanup) and `openNativeFolderDialog()` (`NFD_PickFolderU8_With`) in `main.cpp`, following the same structure as the pre-existing single-file dialog helpers. Both are vendored, standard NFDe APIs (confirmed present in `build/_deps/nativefiledialog-extended-src`), not new dependencies.
- **UI panel** (`PlayerUI::drawPlaylistPanel()`): a persistent overlay window (same flag-gated idiom as the Diagnostics HUD / Audio Processing panel, toggled by the controls-dock `[Playlist]` button and the `P` hotkey — *not* a transient popup menu like the Audio Track/Subtitles buttons, since the toolbar plus reorderable list is too much content for a dropdown). Reordering uses Dear ImGui's native `BeginDragDropSource()`/`AcceptDragDropPayload()` on each row (already available in the bundled v1.91.9, no new dependency). `Delete` removes the selected row via `ImGui::IsKeyPressed(ImGuiKey_Delete)`, which reads raw key state directly rather than through ImGui's nav system, so it's unaffected by the `ImGuiWindowFlags_NoNav` note below.
- **Keyboard-nav capture fix**: both the Welcome HUD (`drawWelcomeHUD()`, the only window shown before any file is opened) and the Playlist panel now pass `ImGuiWindowFlags_NoNav`. Without it, Dear ImGui sets `io.NavActive` — and therefore `io.WantCaptureKeyboard` — true as soon as either window is focused (see `imgui.cpp`'s `UpdateKeyboardInputs()`/`NavUpdate()`), which is essentially always, since one of them is normally the only or topmost window. `main.cpp`'s entire hotkey switch is gated behind `!io.WantCaptureKeyboard`, so before this fix *every* hotkey (not just `P`) was silently swallowed whenever the Welcome HUD was showing (i.e. before a file was ever opened) or whenever the Playlist panel was open. `NoNav` only disables Tab-based keyboard navigation *within* those two windows; mouse interaction with every widget in them (buttons, combo, checkbox, row selection, drag-reorder) is unaffected.
- **Persistence**: `Playlist::saveM3U("playlist.m3u8")` plus three new `player_settings.txt` keys (`playlist_current_index`, `playlist_repeat_mode`, `playlist_shuffle`), following that file's existing tolerant `key=value` format (see [Section 5b](#5b-audio-dsp--loudness-pipeline)'s config-file bullet) — unknown/missing keys are silently ignored, so this is safe for settings files written by older builds. Saved immediately on every playlist mutation (add/remove/move/clear/repeat/shuffle/navigate), matching this codebase's existing "persist on every change" convention (e.g. `setAudioChannelOption()`). Loaded once at `PlayerController` construction, after the existing `loadSettings()` call; does **not** auto-play, matching the existing "no CLI arg → sit idle" startup behavior.

---

## 5g. Video Frame Screenshot & Usability Architecture

NaikAVPlayer implements a high-performance, non-blocking frame export engine and desktop usability layer:

- **Lossless Video Frame Export (`FrameExporter`)**: Defined in `src/video/FrameExporter.hpp` (header-only, lightweight). When the user presses `S` or triggers a screenshot:
  1. The player captures the current displayed `AVFrame` reference directly from the main render loop.
  2. Creates a sanitized filename derived from the active media source name, current system timestamp, and playback time offset (`NaikAVPlayer_<basename>_<YYYYMMDD_HHMMSS>_<MMmSSs>.png`).
  3. Allocates an `AVCodecContext` configured with `AV_CODEC_ID_PNG`, preserves source YUV matrix coefficients (BT.709 / BT.2020 / BT.601 / SMPTE 240M) and color range via `sws_setColorspaceDetails()`, and converts planar/packed frames to `AV_PIX_FMT_RGB24` via `sws_scale`.
  4. Encodes and writes the PNG packet directly to disk within the `screenshots/` output directory.
- **On-Screen Animated Toast Notifications**: Floating UI feedback banner rendered at the top/bottom of the display for track changes, delay offsets, screenshot confirmations, speed changes, loop toggling, and errors. Toasts feature smooth alpha fade-in / fade-out animations and configurable durations (default 3.5s).
- **Cursor & Controls Dock Inactivity Timer**: Tracked via `lastMouseActivityTime` in `main.cpp`. If no mouse movement, mouse button, mouse wheel, or keyboard key event is detected for 2.5 seconds during active playback (`PlayerState::PLAYING`), SDL cursor is hidden (`SDL_HideCursor()`) and ImGui controls dock alpha fades to zero. Any user interaction instantly restores cursor and dock visibility.
- **Auto-Pause During File Picker Navigation**: Whenever a native file dialog (media open, subtitle open, external audio open, folder picker, or multi-file open) is launched, the player automatically pauses background playback to prevent desynchronization or background noise, resuming upon dismissal if desired.

---

## 6. Security, Maintenance & Dependency Management

- **Strict Offline-Only Hardening**:
  - `src/core/LocalPathGuard.hpp` (`isLocalMediaPathAllowed()` / `isNetworkOrRemotePath()`) enforces local-only media paths across `Demuxer`, `LoudnessPrescan`, `SubtitleDecoder`, `PlaylistIO`, and CLI startup, rejecting URI schemes (`scheme://`), `pipe:` pseudo-URIs, Windows UNC shares, and Win32 device namespace paths while permitting extended local drive paths (`\\?\X:\`).
  - Every `avformat_open_input()` call narrows FFmpeg `protocol_whitelist` strictly to `"file"`.
  - Windows startup (`src/app/main.cpp`) calls `hardenWindowsDllSearchOrder()` (`SetDllDirectoryW(L"")` + `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)`) before SDL/NFD initialization, and clears `ImGui::GetPlatformIO().Platform_OpenInShellFn = nullptr`.
  - Unused SDL3 subsystems (`SDL_CAMERA`, `SDL_TRAY`, `SDL_DIALOG`) are disabled in `CMakeLists.txt`.
  - Windows MSI builds verify PE mitigations (`HighEntropyVA`, `DynamicBase`, `NX`, `/GUARD:CF`) on `NaikAVPlayer.exe`, `SDL3.dll`, and `NaikMsiHelper.dll`, enforce a `CustomAction` allowlist, and support `-Offline` builds (`-DFETCHCONTENT_FULLY_DISCONNECTED=ON`).
- **Upstream Dependencies**: Build dependencies are pinned in `CMakeLists.txt` by commit SHA, with the semantic version in a trailing comment — `SDL3` `release-3.4.0`, `imgui` `v1.91.9`, `nativefiledialog-extended` `v1.2.1` (all via `FetchContent`), and FFmpeg `n8.1.2` (prebuilt archive, verified by SHA-256).
- **Updating Dependencies**: Update the `GIT_TAG` commit SHAs or the FFmpeg archive filename/SHA-256 hashes inside `CMakeLists.txt`, keeping the trailing version comments in sync.
- **Packaging Compliance**: Release packages compiled by CI include a complete `licenses/` directory containing third-party licenses (`LICENSE.lgpl-3`, `LICENSE.sdl3`, `LICENSE.imgui`, `LICENSE.nfd`, `LICENSE.winpthread`, `FFMPEG_CREDITS.txt`), the project `LICENSE`, both `README.md` and `help.md`, the `assets/` directory, and the executable plus its runtime libraries. `FFMPEG_CREDITS.txt` also credits the bundled libsoxr resampler and the `avfilter`/`ebur128` component used for loudness metering (see [Section 5b](#5b-audio-dsp--loudness-pipeline)) -- this build uses FFmpeg's `--enable-version3` flag, so LGPL v3 applies to the FFmpeg binaries themselves (libsoxr keeps its own LGPL v2.1+ terms).
- **`LICENSE.winpthread` scope**: retained in `licenses/` for locally MinGW-built binaries. It does **not** apply to the published Windows release, which is MSVC-built against the static CRT (`/MT`) and links no `libwinpthread` — see [Section 7](#7-cicd-pipeline--package-verification).

---

## 7. CI/CD Pipeline & Package Verification

GitHub Actions ([ci.yml](.github/workflows/ci.yml)) runs two jobs:

**`test-and-analysis`** (Native Linux Testing & Analysis, `ubuntu-latest`):
- **APT Source Resilience**: Strips pre-configured `packages.microsoft.com` APT source files on `ubuntu-latest` (Ubuntu 26.04 `resolute`, unused by this build and returning HTTP 403) and uses `Acquire::Retries=3` before `apt-get update`.
- **Repository Integrity**: Fails the build if `README.md`, `help.md`, `LICENSE`, or a non-empty `licenses/` directory is missing.
- **Warning Enforcement**: Builds are compiled with `-Werror` (`-DTREAT_WARNINGS_AS_ERRORS=ON`).
- **Tests & Coverage**: Runs the `ctest` suite in Release, captures and filters coverage with `lcov` (`--ignore-errors negative,unused,gcov,inconsistent,inconsistent` for GCC 15 / `lcov` 2.x compatibility), and uploads it to Codecov.
- **Static Analysis**: `cppcheck` over `src/` and `tests/` with `--error-exitcode=1` (passed `-I src/` so it resolves the subsystem-relative includes).
- **Sanitizers**: Separate ASan/UBSan and TSan configure/build/test passes in Debug.
- **Extra Configuration Check**: A `RelWithDebInfo` configure-and-build pass.
- **Reports**: Test execution, cppcheck, ASan and UBSan results are converted to XLS and uploaded as workflow artifacts.

**`build-packages`** (matrix):
- **Linux x86_64** on `ubuntu-latest` (with the same `packages.microsoft.com` APT source cleanup), and **Windows x86_64** on `windows-latest` using the **native MSVC toolchain** — not MinGW cross-compiled from Linux, since MinGW PE binaries trip generic antivirus heuristics while MSVC output trips far fewer and supports Control Flow Guard. The MSVC build uses the static CRT (`/MT`), so no VC++ redistributable and no MinGW `libwinpthread` are shipped.
- **Package Verification**: The `Verify Package Compliance` step asserts presence of the executable, `LICENSE`, `README.md`, `help.md`, and non-empty `licenses/` **and** `LICENSES/` directories.
- **Release Artifact Publishing**: Uploads the Windows package (`NaikAVPlayer-windows-x64`) only for branches starting with `release`. Linux release artifact uploads are currently suspended until a portable build strategy is implemented.

**Supply-chain pinning** (both jobs): every `uses:` reference is pinned to an immutable commit SHA (with the semantic version in a trailing comment), not a mutable `@v4`-style tag — a moving tag would silently pull new code into the build if that action's repository were ever compromised. This matches how `CMakeLists.txt` already pins SDL3/ImGui/NFD by commit SHA and verifies the FFmpeg archive by SHA-256. When updating an action, resolve the new tag to its commit (`gh api repos/OWNER/REPO/git/ref/tags/vN`, dereferencing to `object.sha` for annotated tags) and update the trailing version comment to match.

> [!NOTE]
> There is no MinGW cross-compilation job in CI. The MinGW cross-compile workflow in [Section 2](#2-compilation--local-cross-compilation-guide) is supported for local builds, but is not exercised by the pipeline.

---

## 8. Pipeline Instrumentation & Metrics Reference

The execution pipeline tracks 9 metrics using lock-free Single Producer Single Consumer (SPSC) metric rings, plus 3 always-on audio-underrun counters (M10-M12, below).

| Metric ID | Metric Name | Hook Site (File:Function) | Producing Thread | Type | Gating |
|---|---|---|---|---|---|
| **M1** | `video_packet_queue_depth` | `core/ThreadSafeQueue.hpp:push/pop/try_pop/clear/reset` | Demuxer & Video Decoder | std::atomic<int> (Gauge) | Always-On |
| **M2** | `audio_packet_queue_depth` | `core/ThreadSafeQueue.hpp:push/pop/try_pop/clear/reset` | Demuxer & Audio Decoder callback | std::atomic<int> (Gauge) | Always-On |
| **M3** | `decoded_frame_queue_depth` | `core/ThreadSafeQueue.hpp:push/pop/try_pop/clear/reset` | Video Decoder & Main Render | std::atomic<int> (Gauge) | Always-On |
| **M3b** | `subtitle_packet_queue_depth` | `core/ThreadSafeQueue.hpp:push/pop/try_pop/clear/reset` | Demuxer & Subtitle Decoder | std::atomic<int> (Gauge) | Always-On |
| **M4** | `demux_time_per_packet_us` | `media/Demuxer.cpp:threadLoop()` | Demuxer thread | MetricRing<256> (SPSC) | gated |
| **M5** | `decode_time_per_frame_us` | `video/VideoDecoder.cpp:decodeNextFrame()` | Video Decoder thread | MetricRing<256> (SPSC) | gated |
| **M6-A** | `convert_time_us` | `video/VideoDecoder.cpp:convertFrame()` | Video Decoder thread | MetricRing<256> (SPSC) | gated |
| **M6-B** | `upload_time_us` | `app/main.cpp:main()` | Main / Render thread | MetricRing<256> (SPSC) | gated |
| **M7** | `av_clock_offset_ms` | `app/main.cpp:main()` | Main / Render thread | MetricRing<256> (SPSC) | gated |
| **M8** | `frames_dropped_count` | `app/main.cpp:main()` | Main / Render thread | std::atomic<uint64_t> (Counter) | Always-On |
| **M9** | `seek_latency_ms` | `player/PlayerController.cpp:seek()` & `finishCatchup()` | Video Decoder & Main thread | MetricRing<256> (SPSC) | gated |
| **M10** | `audio_callback_count` | `audio/AudioDecoder.cpp:sdlAudioStreamCallback()` | SDL audio callback thread | std::atomic<uint64_t> (Counter) | Always-On |
| **M11** | `audio_silence_injections` | `audio/AudioDecoder.cpp:sdlAudioStreamCallback()` | SDL audio callback thread | std::atomic<uint64_t> (Counter) | Always-On |
| **M12** | `audio_silence_bytes` | `audio/AudioDecoder.cpp:sdlAudioStreamCallback()` | SDL audio callback thread | std::atomic<uint64_t> (Counter) | Always-On |

### Audio Underrun Counters (M10-M12)

`sdlAudioStreamCallback()` fills the remainder of its output block with digital silence whenever `decodeAndResample()` cannot produce samples. Every such event is a hard discontinuity in the output — an audible click — so **M11 / M10** (silence injections as a fraction of callbacks) is the direct, quantitative measure of playback glitching. In a healthy stream it is `0.00%`.

> [!IMPORTANT]
> `SDL_GetAudioStreamQueued()` is **not** usable as an audio-health signal in this architecture, and will mislead you. The callback puts exactly the number of bytes SDL asked for and SDL consumes them immediately, so that query reads ~0 at all times whether playback is perfect or glitching badly. Use M10-M12 instead.

Accessors: `AudioDecoder::getCallbackCount()` / `getSilenceInjectionCount()` / `getSilenceBytes()`, surfaced through `PlayerController::getAudioCallbackCount()` / `getAudioSilenceInjectionCount()` / `getAudioSilenceBytes()`. Relaxed-ordering atomics — monotonic counters read for reporting, never used to make playback decisions, so they cost nothing on the realtime path and are always on.

### Standalone Diagnostic Harnesses

Six self-contained programs under `tests/`, none of which are part of the `ctest` suite (only `NaikAVPlayer_tests` is registered via `add_test`). Three are CMake targets built alongside the app; three are built manually.

**Built by CMake** (produced by a normal `cmake --build`, but never run by `ctest`):

| Target | Source | Purpose |
|---|---|---|
| `NaikAVPlayer_dsp_repro` | `tests/dsp_repro_standalone.cpp` | Exercises the DSP chain through the **real** SDL audio device path, with none of the `SDL_OpenAudioDeviceStream` mocking `tests.cpp` uses. That mock falls back to a disconnected `SDL_CreateAudioStream()` with no callback bound whenever the real device open fails in a sandboxed runner, meaning `decodeAndResample()` — and therefore the whole DSP chain — never actually executes under a real audio callback thread in the normal suite. This program makes it run, matching what the GUI app does. |
| `NaikAVPlayer_colorinfo_race` | `tests/colorinfo_race_repro.cpp` | Stress-tests the `getColorInfo()` data race between the UI thread (which calls it every frame for the Diagnostics HUD) and the video decode thread, which concurrently mutates and frees the same `AVFrame`. A real render loop only calls it once per frame, so the race was hard to hit organically. |
| `NaikAVPlayer_hdr_bench` | `tests/hdr_bench_standalone.cpp` | Per-frame decode and conversion cost of the HDR path against a real file, without the window, UI or audio in the way — which is how every tone-mapping figure in these docs was measured. Also the tool for checking that a change did not alter the picture: it prints an FNV checksum of the converted frame and `--dump <path>` writes the raw pixels for comparison between builds. `--brightness/--contrast/--saturation/--temperature/--tint` drive the picture adjustment, and `--drag` moves the tint a little on every frame the way a slider being dragged does — which is what a settled value alone cannot measure, since the cost of a changed value is in rebuilding tables rather than in using them. Note that this clip opens on black, where saturation and white balance are correctly no-ops; ask for a few hundred frames before comparing checksums. |

**Built manually** (not wired into CMake; the smoke test needs a real audio device):

| Source | Purpose |
|---|---|
| `tests/audio_underrun_smoke.cpp` | Drives the real `PlayerController` → `AudioDecoder` → SDL device path against a real media file, samples every queue depth over time, and reports M10-M12 with per-exit-path attribution. This is the tool that isolates a crackling report to a specific cause. |
| `tests/audio_callback_bench.cpp` | Per-stage cost of the post-resample DSP path with every effect disabled, as a percentage of the realtime budget — i.e. what the callback still pays for unconditionally. |
| `tests/resampler_bench.cpp` | `swr_convert` cost per `ResamplerQuality` tier at both matched (48k→48k) and converting (44.1k→48k) rates. |

The HDR bench takes the file plus an optional frame count and any of:

```text
--window WxH      cap the tone-mapping target to a window size, as the player does
--1080p | --720p  drive the resolution selector instead
--no-tonemap      measure the plain SDR conversion path
--no-dynamic      ignore HDR10+/Dolby Vision per-frame metadata
--no-adaptive     hold a fixed target instead of adapting to the frame budget
--trace-peaks     print the source and dynamic peak chosen for every frame
--software        force software decoding (hardware decoders strip HDR side data)
--dump <path>     write the converted frame's raw pixels for cross-build comparison
```

```bash
build/NaikAVPlayer_hdr_bench <file> 60 --window 1920x1080
```

The bench sets the decoder's source frame rate from the stream exactly as `PlayerController` does, so the adaptive tone-map scaler has a budget to measure against and `--no-adaptive` is meaningful. It prints the budget it derived (`Video frame budget: 16.68 ms (59.9401 fps)`) — if that line is missing, the container declared no usable frame rate and adaptation is disabled for that file.

> [!IMPORTANT]
> **Build Release before drawing any conclusion about smoothness.** The tone mapper is a per-pixel loop; at `-O0` it is not vectorised and the AVX2 path does nothing at all. Measured on the 4K60 AV1 clip at an identical window and adaptive target (768x432): `-O0` 39.6 ms/frame (25 fps) against `-O2` 16.2 ms/frame (61.6 fps). A Debug build simply cannot hold 60 fps on that content, and no amount of tuning will change that.

Two environment/compile switches exist for exercising code paths that a modern x86 machine would otherwise never take: `NAIKAV_NO_AVX2=1` forces the baseline tone mapper, and building with `-DNAIKAV_FORCE_LEGACY_SWS` takes the pre-FFmpeg-7.1 swscale path. Both exist so the ARM64/old-FFmpeg behaviour can be verified without that hardware.

The manually-built ones compile with the compiler directly, since the DSP headers are header-only. Note the `-I src` — headers are included by subsystem-relative path:

```bash
g++ -O2 -std=gnu++17 -I src tests/audio_callback_bench.cpp -o build/bench
./build/bench
```

The smoke test additionally links the player sources and FFmpeg/SDL3 — see the comment block at the top of each file for its exact command line.

---

## 9. Troubleshooting

Symptoms that are easy to misread as bugs, and the ones that really were.

### `Could not initialize SDL3: No available audio device` at launch (Linux)

SDL3 picks its audio backends at **CMake configure time** via `pkg-config`. With
neither ALSA nor PipeWire/PulseAudio development headers installed it builds
with only its `dummy`/`disk` drivers and fails at launch, even though the
machine plainly has working sound. Install `libasound2-dev` and
`libpipewire-0.3-dev` (or `libpulse-dev`) and **reconfigure from scratch** —
re-running the build alone will not redetect them. The configure step now emits
a hard error rather than letting this reach a launch failure. See
[Section 1](#1-linux-binary-compatibility-limitation--prerequisites).

### H.264 falls back to software decoding on a Raspberry Pi 5

Expected. The BCM2712 SoC has no hardware H.264 M2M decode block — only HEVC,
via `rpi-hevc-dec` — so `h264_v4l2m2m` cannot open for H.264 content and the
pipeline falls back to software `h264` by design. HEVC content still uses the
hardware path. Nothing is wrong; see [Section 5](#5-hardware-acceleration--dynamic-fallback).

### Playback hangs after several rapid consecutive seeks

Fixed. Previously the demuxer could block indefinitely pushing into a packet
queue whose consumer was idle, which silently stopped delivery to *both*
streams. All producer pushes are now bounded — see
[Section 5a](#5a-pipeline-backpressure--deadlock-prevention). Regression
coverage lives in `tests/tests.cpp` (`T7b`, `T7c`, and the rapid consecutive
seek recovery case).

### Audible clicking at higher resampler quality settings

Fixed. `swr_convert()` legally returns 0 samples while the resampler fills its
internal buffer, and soxr's latency grows with the precision tier. Treating
that as "no audio" made the SDL callback memset a block of digital silence into
an otherwise healthy stream — a hard discontinuity. It is now correctly treated
as a buffering state. See [Section 5b](#5b-audio-dsp--loudness-pipeline).

### Playback is not smooth, and the build is a Debug build

Check this before anything else. The tone mapper is a per-pixel loop: at `-O0`
it is not vectorised and the AVX2 path does nothing, so a Debug build is several
times slower on exactly the work that decides whether HDR playback keeps up.
Measured on the 4K60 AV1 clip, identical window and adaptive target (768x432):

| Build | Per frame | Rate |
| :--- | :--- | :--- |
| `-O0` (Debug) | 39.6 ms | 25.2 fps |
| `-O2` (Release) | 16.2 ms | 61.6 fps |

Against a 59.94 fps source, Debug cannot keep up even pinned at the adaptive
floor, while Release clears it. Configure with `-DCMAKE_BUILD_TYPE=Release` and
re-measure; keep the Debug tree for debugging only. See
[Section 2](#2-compilation--local-cross-compilation-guide).

### Enabling the diagnostics HUD drops the frame rate

Fixed. The video thread holds `m_videoDecoderMutex` across `decodeNextFrame()`
and `convertFrame()` — tens of milliseconds on 4K HDR — and five of the
properties the HUD read every frame took that same mutex, so the render thread
queued behind the decoder. Modelled at a 27 ms conversion, the overlay cost a
median of 80 ms per frame against a 16.7 ms budget.

Those accessors now use `try_lock` and fall back to the last known value while
the decoder is busy, which drops the cost to effectively zero. If you add a new
UI accessor, follow that pattern rather than taking the decoder mutex directly —
otherwise the same stall comes back. See
[Section 4](#4-ui-controls--shortcuts).

### Video looks like it is flashing or strobing, not merely slow

The picture is arriving in bursts rather than at a steady rate. On content too
heavy to decode and tone map in real time — 4K60 AV1 in software is the usual
case, since there is no hardware AV1 decoder on most machines — frames overrun
their budget, arrive late and get dropped in groups. Measured on the 60 fps LG
demo clip: 10-44 fps delivered with gaps up to 200 ms.

Leave **Adapt resolution to keep frame rate** on (HDR panel, `C`); it holds the
frame rate by tone mapping smaller, which is far less objectionable than the
stutter. Lowering the resolution selector or turning tone mapping off entirely
also works. Note that shrinking the *window* helps on its own, because the HDR
target is capped to the renderer's output size.

### Video plays at a small fraction of its real frame rate

Fixed, and worth recognising because the number is distinctive: playback settles
at roughly **one ninth** of the source rate (2.7 fps on 23.976 fps content).
That was the late-frame drop rule firing on every frame because the video clock
sat at a constant offset behind the master clock, with the max-consecutive-drops
rule letting exactly one frame in nine through.

Dropping could never recover it: the demuxer is paced by audio consumption, so
video receives packets at real time and cannot decode ahead. Two fixes — drops
now require the packet queue to actually be backed up, and playback prerolls the
first video frame before starting the audio clock so the offset never forms. See
[Section 3](#3-running-the-player).

### HDR content looks washed out or dim on a hardware decoder

Hardware decoders hand back frames with **no side data attached**, so the
mastering-display and MaxCLL values are simply absent and tone mapping would
otherwise fall back to a generic 1000-nit assumption. The metadata is now
recovered from the stream header, or failing that by decoding one frame in
software when the file is opened — Matroska in particular keeps no stream-level
copy at all. Confirm from the HDR panel (`C`), which reports the source peak it
actually resolved; on a file mastered at 4000 nits with a MaxCLL of 683 it
should read 683, not 1000.

### A file will not open and nothing on screen says why

Every open failure now reports its reason — a toast for the command line,
drag-and-drop and the file picker, and the reason text inside the typed-path
dialog's error popup. A truncated download reports `moov atom not found`; a file
that is not media at all reports `Invalid data found when processing input`.
`thirdparty/ffmpeg/bin/ffprobe.exe <file>` (or `build/Release/ffprobe.exe <file>` in the CMake output dir) gives the same verdict independently if you want to
confirm the file rather than the player.

### CMake fails on Windows with `No CMAKE_C_COMPILER could be found` / `odbccp32.lib` or `gdi32.lib` errors

When multiple Windows SDK versions are installed (for example, an incomplete or interrupted newer SDK like `10.0.26100.0` alongside a complete `10.0.22621.0`), the Visual Studio generator auto-selects the highest-numbered SDK and fails compiler detection or `try_compile` with `LINK : fatal error LNK1181: cannot open input file 'odbccp32.lib'` or `CVTRES : fatal error CVT1107: ... gdi32.lib is corrupt`.

Either repair/remove the incomplete SDK in Visual Studio Installer, use `generate_msi.bat` (which automatically detects and selects a complete SDK), or build with Ninja from a VS 2022 x64 Developer Command Prompt initialized explicitly with a complete SDK version:
```cmd
"C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64 -winsdk=10.0.22621.0
cmake -B build -G Ninja -DPLATFORM=WINDOWS -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

### The build fails on Raspberry Pi / ARM64 with unknown FFmpeg types

Linux ARM64 links the **distro's** FFmpeg rather than the bundled one, because
that is what carries V4L2 M2M hardware decoding — and it can be several major
versions behind. Every version-sensitive API is guarded in
`src/core/FFmpegCompat.hpp`, which builds against FFmpeg 4.4 through 8.x. If a
new error of this kind appears, add a threshold there rather than at the call
site. See [Section 2](#2-compilation--local-cross-compilation-guide).

---
