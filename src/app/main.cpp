#define SDL_MAIN_HANDLED
#include "core/LocalPathGuard.hpp"
#include "player/PlayerController.hpp"
#include "playlist/MediaFileFilter.hpp"
#include "ui/PlayerUI.hpp"
#include "video/ColorAdjust.hpp"
#include "video/FrameExporter.hpp"
#ifdef _WIN32
#include "video/D3D11VideoProcessor.hpp"
#endif
#ifdef __linux__
#include "video/VaapiEglProcessor_linux.hpp"
#endif
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>
#include <iostream>
#include <string>
#include <vector>

// Cross-platform native file dialog via Native File Dialog Extended (NFD)
#include <SDL3/SDL_properties.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <nfd.hpp>
#include <numeric>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#endif

static void toggleFullscreen(SDL_Window *window) {
  if (!window)
    return;
  bool isFullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
  SDL_SetWindowFullscreen(window, !isFullscreen);
}

#ifndef _WIN32
static std::atomic<bool> g_signalQuit{false};
static void signalHandler(int sig) {
  (void)sig;
  g_signalQuit.store(true);
}
static bool isSignalQuitRequested() { return g_signalQuit.load(); }
#else
static bool isSignalQuitRequested() { return false; }

// Attaches to whatever console launched this process (if any) and points
// std::cout/cerr at it. The app is built WIN32_EXECUTABLE (no console
// subsystem), so without this the existing log output -- file open/decode/
// DSP/playback-state messages -- has nowhere to go even when launched from
// a terminal.
//
// Deliberately opt-in via --console rather than run automatically at
// startup. A GUI-subsystem process that silently attaches to its parent
// console and reopens CONOUT$ before doing anything else is a recognized
// console-hiding pattern in droppers/stealers, and generic AV heuristics
// score it accordingly -- the same class of false positive that already
// pushed the Windows release build from MinGW to MSVC (see the toolchain
// note in .github/workflows/ci.yml). Requiring an explicit flag keeps the
// full diagnostic capability while removing the unprompted startup
// behavior that heuristics actually key on. Silently does nothing when
// there is no parent console (e.g. launched by double-click).
static void attachParentConsole() {
  if (AttachConsole(ATTACH_PARENT_PROCESS)) {
    FILE *dummy;
    // Only clear the iostream error state for streams actually redirected
    // onto the console -- if freopen_s() failed, the underlying FILE* is
    // still detached and clearing the state would just advertise an output
    // path that does not work.
    if (freopen_s(&dummy, "CONOUT$", "w", stdout) == 0) {
      std::cout.clear();
    }
    if (freopen_s(&dummy, "CONOUT$", "w", stderr) == 0) {
      std::cerr.clear();
    }
  }
}

// Removes the current working directory from the Windows DLL search path and
// restricts dynamic loads to the application directory and System32. Must run
// before SDL/NFD initialization or SetCurrentDirectoryW(%APPDATA%).
static void hardenWindowsDllSearchOrder() {
  SetDllDirectoryW(L"");
  HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
  if (kernel32) {
    using SetDefaultDllDirectoriesFn = BOOL(WINAPI *)(DWORD);
    FARPROC rawProc = GetProcAddress(kernel32, "SetDefaultDllDirectories");
    if (rawProc) {
      SetDefaultDllDirectoriesFn setDefaultDllDirs = nullptr;
      std::memcpy(&setDefaultDllDirs, &rawProc, sizeof(setDefaultDllDirs));
      constexpr DWORD kSearchAppAndSystem =
          0x00000200u | 0x00000800u; // LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
                                     // LOAD_LIBRARY_SEARCH_SYSTEM32
      setDefaultDllDirs(kSearchAppAndSystem);
    }
  }
}
#endif

// Populates args.parentWindow from the SDL3 window's native handle.
//
// Why this is needed: NFDe's documented glue headers (nfd_sdl2.h, nfd_glfw3.h)
// rely on SDL2's SDL_GetWindowWMInfo(), which SDL3 removed in favor of the
// properties API (SDL_GetWindowProperties). So on SDL3 we fetch the native
// handle ourselves and fill in nfdwindowhandle_t manually instead of relying
// on an SDL3 glue header that may not exist for this NFDe version.
//
// Without a parent handle, the dialog opens as an independent top-level
// window with no relationship to the main window. On X11/Wayland desktops,
// gtk_dialog_run() then blocks the main thread while nothing answers the
// window manager's liveness ping (_NET_WM_PING) for the main window, so the
// WM reports the app as "not responding" even though it's just waiting on
// the dialog. Parenting fixes this by making the pair read as one app.
static void setNfdParentWindow(nfdwindowhandle_t &parentWindow,
                               SDL_Window *window) {
  parentWindow.type = NFD_WINDOW_HANDLE_TYPE_UNSET;
  parentWindow.handle = nullptr;

  if (!window) {
    return;
  }

  SDL_PropertiesID props = SDL_GetWindowProperties(window);
  if (props == 0) {
    return;
  }

#if defined(SDL_PLATFORM_WIN32)
  void *hwnd = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER,
                                      nullptr);
  if (hwnd) {
    parentWindow.type = NFD_WINDOW_HANDLE_TYPE_WINDOWS;
    parentWindow.handle = hwnd;
  }
#elif defined(SDL_PLATFORM_LINUX)
  // X11: NFDe accepts this directly. Wayland: NFDe's window-handle enum has
  // no Wayland case yet ("Wayland support will be implemented separately in
  // the future" per nfd.h), so on a Wayland session the dialog will open
  // unparented -- same freeze-looking symptom can still occur there.
  Sint64 x11Window =
      SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0);
  if (x11Window != 0) {
    parentWindow.type = NFD_WINDOW_HANDLE_TYPE_X11;
    parentWindow.handle =
        reinterpret_cast<void *>(static_cast<uintptr_t>(x11Window));
  }
#endif
}

std::string openNativeFileDialog(SDL_Window *window) {
  NFD::UniquePathU8 outPath;
  nfdfilteritem_t filterItem[1] = {
      {"Video/Audio Files", "mp4,mkv,avi,mov,webm,mp3,wav,ogg"}};

  nfdopendialogu8args_t args = {};
  args.filterList = filterItem;
  args.filterCount = 1;
  setNfdParentWindow(args.parentWindow, window);

  nfdu8char_t *rawPath = nullptr;
  nfdresult_t result = NFD_OpenDialogU8_With(&rawPath, &args);
  if (result == NFD_OKAY) {
    outPath.reset(rawPath);
    return std::string(outPath.get());
  }
  if (result == NFD_ERROR) {
    std::cerr << "Error: NFD_OpenDialogU8_With failed: " << NFD_GetError()
              << std::endl;
  }
  return "";
}

std::string openNativeSubtitleDialog(SDL_Window *window) {
  NFD::UniquePathU8 outPath;
  nfdfilteritem_t filterItem[1] = {{"Subtitle Files", "srt,vtt,ass,ssa,sub"}};

  nfdopendialogu8args_t args = {};
  args.filterList = filterItem;
  args.filterCount = 1;
  setNfdParentWindow(args.parentWindow, window);

  nfdu8char_t *rawPath = nullptr;
  nfdresult_t result = NFD_OpenDialogU8_With(&rawPath, &args);
  if (result == NFD_OKAY) {
    outPath.reset(rawPath);
    return std::string(outPath.get());
  }
  if (result == NFD_ERROR) {
    std::cerr << "Error: NFD_OpenDialogU8_With failed: " << NFD_GetError()
              << std::endl;
  }
  return "";
}

std::string openNativeAudioDialog(SDL_Window *window) {
  NFD::UniquePathU8 outPath;
  nfdfilteritem_t filterItem[1] = {
      {"Audio Files", "m4a,aac,ac3,mp3,wav,flac,ogg,opus,wma,mka"}};

  nfdopendialogu8args_t args = {};
  args.filterList = filterItem;
  args.filterCount = 1;
  setNfdParentWindow(args.parentWindow, window);

  nfdu8char_t *rawPath = nullptr;
  nfdresult_t result = NFD_OpenDialogU8_With(&rawPath, &args);
  if (result == NFD_OKAY) {
    outPath.reset(rawPath);
    return std::string(outPath.get());
  }
  if (result == NFD_ERROR) {
    std::cerr << "Error: NFD_OpenDialogU8_With failed: " << NFD_GetError()
              << std::endl;
  }
  return "";
}

// Multi-select "Add Files" dialog for the playlist panel. Filter extensions
// come from MediaFileFilter so the dialog always agrees with what
// classifyMediaKind()/isSupportedMediaFile() consider playable.
std::vector<std::string> openNativeMultiFileDialog(SDL_Window *window) {
  std::vector<std::string> paths;

  std::string filterSpec = naikav::playlist::combinedExtensionFilterString();
  nfdfilteritem_t filterItem[1] = {{"Video/Audio Files", filterSpec.c_str()}};

  nfdopendialogu8args_t args = {};
  args.filterList = filterItem;
  args.filterCount = 1;
  setNfdParentWindow(args.parentWindow, window);

  const nfdpathset_t *rawPathSet = nullptr;
  nfdresult_t result = NFD_OpenDialogMultipleU8_With(&rawPathSet, &args);
  if (result == NFD_OKAY) {
    NFD::UniquePathSet pathSet(rawPathSet);
    nfdpathsetsize_t count = 0;
    if (NFD_PathSet_GetCount(pathSet.get(), &count) == NFD_OKAY) {
      for (nfdpathsetsize_t i = 0; i < count; ++i) {
        nfdu8char_t *rawPath = nullptr;
        if (NFD_PathSet_GetPathU8(pathSet.get(), i, &rawPath) == NFD_OKAY) {
          NFD::UniquePathSetPathU8 path(rawPath);
          paths.emplace_back(path.get());
        }
      }
    }
  } else if (result == NFD_ERROR) {
    std::cerr << "Error: NFD_OpenDialogMultipleU8_With failed: "
              << NFD_GetError() << std::endl;
  }
  return paths;
}

std::string openNativeFolderDialog(SDL_Window *window) {
  NFD::UniquePathU8 outPath;
  nfdpickfolderu8args_t args = {};
  setNfdParentWindow(args.parentWindow, window);

  nfdu8char_t *rawPath = nullptr;
  nfdresult_t result = NFD_PickFolderU8_With(&rawPath, &args);
  if (result == NFD_OKAY) {
    outPath.reset(rawPath);
    return std::string(outPath.get());
  }
  if (result == NFD_ERROR) {
    std::cerr << "Error: NFD_PickFolderU8_With failed: " << NFD_GetError()
              << std::endl;
  }
  return "";
}

static std::string jsonEscape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\b':
      out += "\\b";
      break;
    case '\f':
      out += "\\f";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (c < 0x20) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x",
                      static_cast<unsigned int>(c));
        out += buf;
      } else {
        out.push_back(static_cast<char>(c));
      }
      break;
    }
  }
  return out;
}

struct BenchStatsSummary {
  size_t count = 0;
  double mean = 0.0;
  double median = 0.0;
  double min = 0.0;
  double max = 0.0;
  double stdev = 0.0;
  double p95 = 0.0;
  double p99 = 0.0;
};

static BenchStatsSummary computeBenchStats(std::vector<double> vals) {
  BenchStatsSummary s;
  if (vals.empty()) {
    return s;
  }
  s.count = vals.size();
  double sum = std::accumulate(vals.begin(), vals.end(), 0.0);
  s.mean = sum / static_cast<double>(s.count);
  double sqSum = 0.0;
  for (double v : vals) {
    double d = v - s.mean;
    sqSum += d * d;
  }
  s.stdev = std::sqrt(sqSum / static_cast<double>(s.count));
  std::sort(vals.begin(), vals.end());
  s.min = vals.front();
  s.max = vals.back();
  auto pct = [&](double p) -> double {
    if (vals.size() == 1)
      return vals[0];
    double idx = p * static_cast<double>(vals.size() - 1);
    size_t lo = static_cast<size_t>(std::floor(idx));
    size_t hi = static_cast<size_t>(std::ceil(idx));
    double frac = idx - static_cast<double>(lo);
    return vals[lo] + (vals[hi] - vals[lo]) * frac;
  };
  s.median = pct(0.50);
  s.p95 = pct(0.95);
  s.p99 = pct(0.99);
  return s;
}

static std::string formatStatsJson(const BenchStatsSummary &s) {
  std::ostringstream os;
  os << "{\"count\":" << s.count << ",\"mean\":" << s.mean
     << ",\"median\":" << s.median << ",\"min\":" << s.min
     << ",\"max\":" << s.max << ",\"stdev\":" << s.stdev << ",\"p95\":" << s.p95
     << ",\"p99\":" << s.p99 << "}";
  return os.str();
}

static SDL_Colorspace getSDLColorspace(const AVFrame *frame) {
  if (!frame)
    return SDL_COLORSPACE_UNKNOWN;

  AVColorSpace spc = frame->colorspace;
  AVColorRange rng = frame->color_range;

  // Packed RGB carries no YUV matrix to undo. Tone mapped HDR arrives
  // here (see VideoDecoder::toneMapFrame), already converted to BT.709
  // primaries and re-encoded with the BT.709 OETF, so the only sensible
  // tag is plain sRGB -- anything else asks the GPU to convert a signal
  // that is already in the display's space.
  if (frame->format == AV_PIX_FMT_RGB24 || frame->format == AV_PIX_FMT_RGBA ||
      frame->format == AV_PIX_FMT_BGRA) {
    return SDL_COLORSPACE_SRGB;
  }

  // YUVJ420P is legacy and always full range
  if (frame->format == AV_PIX_FMT_YUVJ420P) {
    rng = AVCOL_RANGE_JPEG;
  }

  if (spc == AVCOL_SPC_BT709) {
    if (rng == AVCOL_RANGE_JPEG) {
      return SDL_COLORSPACE_BT709_FULL;
    } else {
      return SDL_COLORSPACE_BT709_LIMITED;
    }
  } else if (spc == AVCOL_SPC_BT2020_NCL || spc == AVCOL_SPC_BT2020_CL) {
    if (rng == AVCOL_RANGE_JPEG) {
      return SDL_COLORSPACE_BT2020_FULL;
    } else {
      return SDL_COLORSPACE_BT2020_LIMITED;
    }
  } else if (spc == AVCOL_SPC_BT470BG || spc == AVCOL_SPC_SMPTE170M ||
             spc == AVCOL_SPC_SMPTE240M) {
    if (rng == AVCOL_RANGE_JPEG) {
      return SDL_COLORSPACE_BT601_FULL;
    } else {
      return SDL_COLORSPACE_BT601_LIMITED;
    }
  } else {
    // Default/fallback: BT.709 for HD (>= 720p), BT.601 for SD
    if (frame->width >= 1280 || frame->height >= 720) {
      if (rng == AVCOL_RANGE_JPEG) {
        return SDL_COLORSPACE_BT709_FULL;
      } else {
        return SDL_COLORSPACE_BT709_LIMITED;
      }
    } else {
      if (rng == AVCOL_RANGE_JPEG) {
        return SDL_COLORSPACE_BT601_FULL;
      } else {
        return SDL_COLORSPACE_BT601_LIMITED;
      }
    }
  }
}

int main(int argc, char *argv[]) {
#ifdef _WIN32
  hardenWindowsDllSearchOrder();
  // Scanned here, ahead of everything else, rather than in the main
  // argument loop further down: SDL/window/renderer/NFD initialization all
  // log before that loop is reached, and those messages are exactly the
  // ones worth seeing when diagnosing a startup failure. See
  // attachParentConsole() for why this is opt-in.
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--console") {
      attachParentConsole();
      break;
    }
  }
#else
  std::signal(SIGINT, signalHandler);
  std::signal(SIGTERM, signalHandler);
#endif
  SDL_SetMainReady();

  // Initialize Native File Dialog Extended (RAII)
  NFD::Guard nfdGuard;

  // Initialize SDL3 (Video and Audio subsystems)
  if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO)) {
    std::cerr << "Error: Could not initialize SDL3: " << SDL_GetError()
              << std::endl;
    return -1;
  }

  // Parse command line arguments early so relative media paths can be resolved
  // against the caller's working directory before installed mode switches CWD
  // to the per-user AppData folder.
  bool metricsEnabled = false;
  bool forceSoftware = false;
  bool startFullscreen = false;
  bool quitOnEof = false;
  double benchDurationSec = 0.0;
  double benchWarmupSec = 0.0;
  std::vector<double> benchSeekTargets;
  int requestedWinWidth = 1024;
  int requestedWinHeight = 576;
  std::string benchOutPath;
  std::string benchPipelineMode = "playback";
  std::string benchLoopMode = "auto";
  std::string benchTraceOutPath;
  int videoThreads = 0;
  int dav1dMaxFrameDelay = -1;
  bool ecoAv1 = false;
  std::string mediaPath = "";
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--metrics") {
      metricsEnabled = true;
    } else if (arg == "--software" || arg == "--no-hwdec") {
      forceSoftware = true;
    } else if (arg == "--fullscreen") {
      startFullscreen = true;
    } else if (arg == "--quit-on-eof") {
      quitOnEof = true;
    } else if (arg == "--bench-duration" && i + 1 < argc) {
      benchDurationSec = (std::max)(0.0, std::atof(argv[++i]));
    } else if (arg == "--bench-warmup" && i + 1 < argc) {
      benchWarmupSec = (std::max)(0.0, std::atof(argv[++i]));
    } else if (arg == "--bench-seek" && i + 1 < argc) {
      std::string raw = argv[++i];
      std::stringstream ss(raw);
      std::string tok;
      while (std::getline(ss, tok, ',')) {
        if (!tok.empty()) {
          benchSeekTargets.push_back((std::max)(0.0, std::atof(tok.c_str())));
        }
      }
    } else if (arg == "--bench-out" && i + 1 < argc) {
      benchOutPath = argv[++i];
    } else if (arg == "--bench-pipeline-mode" && i + 1 < argc) {
      benchPipelineMode = argv[++i];
    } else if (arg == "--bench-loop-mode" && i + 1 < argc) {
      benchLoopMode = argv[++i];
    } else if (arg == "--bench-trace-out" && i + 1 < argc) {
      benchTraceOutPath = argv[++i];
    } else if (arg == "--video-threads" && i + 1 < argc) {
      videoThreads = (std::max)(0, std::atoi(argv[++i]));
    } else if (arg == "--dav1d-delay" && i + 1 < argc) {
      dav1dMaxFrameDelay = std::atoi(argv[++i]);
    } else if (arg == "--eco-av1") {
      ecoAv1 = true;
    } else if (arg == "--window-size" && i + 1 < argc) {
      int rw = 0, rh = 0;
      if (std::sscanf(argv[++i], "%dx%d", &rw, &rh) == 2 && rw >= 320 &&
          rh >= 240) {
        requestedWinWidth = rw;
        requestedWinHeight = rh;
      }
    } else if (arg == "--console") {
      // Already consumed before SDL initialization above (Windows only).
      // Still matched here so it is never mistaken for the media path by
      // the branch below -- and so it is accepted, not treated as a
      // filename, on non-Windows builds where it does nothing.
      continue;
    } else if (mediaPath.empty()) {
      mediaPath = arg;
    }
  }
  if (forceSoftware) {
    g_disableHardwareDecoders = true;
  }

#ifdef _WIN32
  if (!mediaPath.empty() && !naikav::core::isNetworkOrRemotePath(mediaPath)) {
    std::error_code ec;
    int wlen =
        MultiByteToWideChar(CP_UTF8, 0, mediaPath.c_str(), -1, nullptr, 0);
    if (wlen > 0) {
      std::wstring wmedia(static_cast<size_t>(wlen - 1), L'\0');
      MultiByteToWideChar(CP_UTF8, 0, mediaPath.c_str(), -1, &wmedia[0], wlen);
      std::filesystem::path absMedia =
          std::filesystem::absolute(std::filesystem::path(wmedia), ec);
      if (!ec && !absMedia.empty()) {
        std::wstring wabs = absMedia.wstring();
        int u8len = WideCharToMultiByte(CP_UTF8, 0, wabs.c_str(), -1, nullptr,
                                        0, nullptr, nullptr);
        if (u8len > 0) {
          std::string u8abs(static_cast<size_t>(u8len - 1), '\0');
          WideCharToMultiByte(CP_UTF8, 0, wabs.c_str(), -1, &u8abs[0], u8len,
                              nullptr, nullptr);
          mediaPath = std::move(u8abs);
        }
      }
    }
  }

  // When running as an installed Windows build (detected via installed.flag
  // next to the executable or living under Program Files), store writable user
  // state (player_settings.txt, playlist.m3u8, imgui.ini, screenshots/) in
  // %APPDATA%\NaikAVPlayer so non-admin users can persist settings cleanly.
  if (const char *basePath = SDL_GetBasePath()) {
    std::string baseDir(basePath);
    std::string flagPath = baseDir + "installed.flag";
    std::error_code ec;
    bool isInstalled = std::filesystem::exists(flagPath, ec);
    if (!isInstalled) {
      std::string lowerBase = baseDir;
      std::transform(
          lowerBase.begin(), lowerBase.end(), lowerBase.begin(),
          [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      if (lowerBase.find("\\program files") != std::string::npos ||
          lowerBase.find("/program files") != std::string::npos) {
        isInstalled = true;
      }
    }
    if (isInstalled) {
      if (char *prefPath = SDL_GetPrefPath(nullptr, "NaikAVPlayer")) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, prefPath, -1, nullptr, 0);
        if (wlen > 0) {
          std::wstring wpref(static_cast<size_t>(wlen - 1), L'\0');
          MultiByteToWideChar(CP_UTF8, 0, prefPath, -1, &wpref[0], wlen);
          SetCurrentDirectoryW(wpref.c_str());
        }
        SDL_free(prefPath);
      }
    }
  }
#endif

  // Create the application window.
  //
  // 1024x576 (still 16:9) rather than 960x540: the controls dock caps its
  // width at 95% of the window, and at 960 that capped the bar below the
  // width its right-hand group (resolution / EQ / mute / volume) needs,
  // leaving the volume slider crowded against the edge.
  int winWidth = requestedWinWidth;
  int winHeight = requestedWinHeight;
  SDL_WindowFlags winFlags =
      SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
  if (startFullscreen) {
    winFlags |= SDL_WINDOW_FULLSCREEN;
  }
  SDL_Window *window =
      SDL_CreateWindow("NaikAVPlayer", winWidth, winHeight, winFlags);

  if (!window) {
    std::cerr << "Error: Could not create SDL3 Window: " << SDL_GetError()
              << std::endl;
    SDL_Quit();
    return -1;
  }

  // Floor the window at the previous default size. The controls dock scales
  // with the window, and below roughly this width its centered playback
  // buttons start overlapping the right-hand volume/resolution group.
  SDL_SetWindowMinimumSize(window, 960, 540);

  // Set the application window icon
  std::vector<std::string> iconPaths;
  if (const char *basePath = SDL_GetBasePath()) {
    iconPaths.emplace_back(std::string(basePath) + "assets/app_icon.bmp");
  }
  iconPaths.emplace_back("assets/app_icon.bmp");
  iconPaths.emplace_back("../assets/app_icon.bmp");
  iconPaths.emplace_back("../../assets/app_icon.bmp");
  iconPaths.emplace_back("./app_icon.bmp");
  SDL_Surface *iconSurface = nullptr;
  for (const auto &path : iconPaths) {
    iconSurface = SDL_LoadBMP(path.c_str());
    if (iconSurface) {
      break;
    }
  }
  if (iconSurface) {
    SDL_SetWindowIcon(window, iconSurface);
    SDL_DestroySurface(iconSurface);
  }

  // Create hardware-accelerated renderer
  SDL_Renderer *renderer = SDL_CreateRenderer(window, nullptr);

  if (!renderer) {
    std::cerr << "Error: Could not create SDL3 Renderer: " << SDL_GetError()
              << std::endl;
    SDL_DestroyWindow(window);
    SDL_Quit();
    return -1;
  }
  SDL_SetRenderVSync(renderer, 1); // Enable VSync

  const auto *rendererFormats =
      static_cast<const SDL_PixelFormat *>(SDL_GetPointerProperty(
          SDL_GetRendererProperties(renderer),
          SDL_PROP_RENDERER_TEXTURE_FORMATS_POINTER, nullptr));
  bool rendererSupportsRgba32 = false;
  bool rendererSupportsP010 = false;
  if (rendererFormats) {
    for (const SDL_PixelFormat *pf = rendererFormats;
         *pf != SDL_PIXELFORMAT_UNKNOWN; ++pf) {
      if (*pf == SDL_PIXELFORMAT_RGBA32) {
        rendererSupportsRgba32 = true;
      } else if (*pf == SDL_PIXELFORMAT_P010) {
        rendererSupportsP010 = true;
      }
    }
  }

  // Setup Dear ImGui context
  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO &io = ImGui::GetIO();
  (void)io;
  io.ConfigFlags |=
      ImGuiConfigFlags_NavEnableKeyboard; // Enable keyboard navigation

  // Bind ImGui to SDL3 and SDL_Renderer
  ImGui_ImplSDL3_InitForSDLRenderer(window, renderer);
  ImGui::GetPlatformIO().Platform_OpenInShellFn = nullptr;
  ImGui_ImplSDLRenderer3_Init(renderer);

  // Initialize player modules
  PlayerController controller;
  controller.setWaitFirstFrameClockAnchor(true);
  controller.setPreferRgba32(rendererSupportsRgba32);
  controller.setNativeP010Supported(rendererSupportsP010);
#ifdef _WIN32
  naikav::video::D3D11VideoProcessor d3d11Processor;
  if (d3d11Processor.init(renderer)) {
    controller.setGpuShaderToneMapEnabled(true);
    if (!forceSoftware) {
      auto lockPtr = d3d11Processor.sharedLock();
      controller.setGpuZeroCopyEnabled(true);
      controller.setExternalD3d11Device(
          d3d11Processor.device(),
          &naikav::video::D3D11SharedDeviceLock::lockCallback,
          &naikav::video::D3D11SharedDeviceLock::unlockCallback, lockPtr.get(),
          lockPtr);
    }
  }
#endif
#ifdef __linux__
  naikav::video::VaapiEglProcessor vaapiProcessor;
  if (!forceSoftware && vaapiProcessor.init(renderer)) {
    controller.setGpuZeroCopyEnabled(true);
  }
#endif
  PlayerUI playerUI(controller);
  playerUI.init();

  // Register native file dialog for all platforms (nativefiledialog-extended
  // handles Windows/Linux natively). The window is captured so the dialog
  // can be parented to it -- see setNfdParentWindow() for why that matters.
  playerUI.setFileDialogCallback(
      [window]() { return openNativeFileDialog(window); });
  playerUI.setSubtitleDialogCallback(
      [window]() { return openNativeSubtitleDialog(window); });
  playerUI.setAudioDialogCallback(
      [window]() { return openNativeAudioDialog(window); });
  playerUI.setMultiFileDialogCallback(
      [window]() { return openNativeMultiFileDialog(window); });
  playerUI.setFolderDialogCallback(
      [window]() { return openNativeFolderDialog(window); });

  // Enable drag and drop events
  SDL_SetEventEnabled(SDL_EVENT_DROP_FILE, true);

  const bool benchEnabled = !benchOutPath.empty();
  const bool renderUnpacedMode = (benchPipelineMode == "render");
  if (renderUnpacedMode) {
    SDL_SetRenderVSync(renderer, 0);
  }

  if (ecoAv1) {
    if (dav1dMaxFrameDelay < 0) {
      dav1dMaxFrameDelay = 2;
    }
    if (videoThreads == 0) {
      const unsigned hw = std::thread::hardware_concurrency();
      videoThreads = (hw >= 4u) ? static_cast<int>((std::max)(2u, hw / 2u)) : 0;
    }
  }
  controller.setVideoThreadCount(videoThreads);
  controller.setDav1dMaxFrameDelay(dav1dMaxFrameDelay);

  // Apply CLI flags and open initial media if supplied above.
  if (metricsEnabled) {
    controller.getPipelineMetrics().setProfilingEnabled(true);
    playerUI.setDiagnosticsVisible(true);
  } else if (benchEnabled) {
    controller.getPipelineMetrics().setProfilingEnabled(true);
    controller.setResolutionOption(ResolutionOption::ORIGINAL);
    controller.setHdrToneMapEnabled(true);
    controller.setColorAdjustSettings(naikav::video::ColorAdjustSettings{});
  }

  std::ofstream benchTraceFile;
  if (benchEnabled && !benchTraceOutPath.empty()) {
    std::error_code tec;
    std::filesystem::path tfp(benchTraceOutPath);
    if (tfp.has_parent_path()) {
      std::filesystem::create_directories(tfp.parent_path(), tec);
    }
    benchTraceFile.open(benchTraceOutPath);
  }

  const auto benchOpenStart = std::chrono::steady_clock::now();
  double benchOpenInitMs = -1.0;
  bool benchOpenSucceeded = false;
  if (!mediaPath.empty()) {
    if (controller.openFile(mediaPath)) {
      benchOpenSucceeded = true;
      if (renderUnpacedMode) {
        controller.selectAudioTrack(-1);
      }
      if (benchLoopMode == "loop") {
        controller.setLoopEnabled(true);
      } else if (benchLoopMode == "once") {
        controller.setLoopEnabled(false);
        quitOnEof = true;
      } else if (benchEnabled && benchDurationSec > 0.0 &&
                 controller.getDuration() > 0.0 &&
                 (benchWarmupSec + benchDurationSec) >
                     (controller.getDuration() - 0.5)) {
        controller.setLoopEnabled(true);
      }
      controller.play();
      benchOpenInitMs = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - benchOpenStart)
                            .count();
    } else {
      // Never fail silently: the welcome screen staying up with no
      // explanation is indistinguishable from the player being broken,
      // and the stderr message behind this is invisible in the MSVC
      // build, which has no console attached.
      playerUI.showToast(
          "Could not open file: " + controller.getLastOpenError(), true, 8.0);
    }
  }

  double benchStartupLatencyMs = -1.0;
  bool benchFirstFrameSeen = false;
  bool benchWarmupStarted = false;
  std::chrono::steady_clock::time_point benchSteadyStart;
  std::chrono::steady_clock::time_point benchPrevFramePresent;
  bool benchHasPrevFramePresent = false;
  uint64_t benchFramesPresentedTotal = 0;
  uint64_t benchFramesPresentedSteady = 0;
  uint64_t benchWarmupDecoded = 0;
  uint64_t benchWarmupDropsLate = 0;
  uint64_t benchWarmupDropsSupersede = 0;
  uint64_t benchWarmupDropsOverflow = 0;
  uint64_t benchWarmupDropsConvertFail = 0;
  uint64_t benchWarmupStaleSeek = 0;
  uint64_t benchWarmupDiscardedCatchup = 0;
  uint64_t benchWarmupDiscardedSeek = 0;
  uint64_t benchWarmupDiscardedShutdown = 0;
  uint64_t benchWarmupPending = 0;
  bool benchDropsCaptured = false;
  bool currentFramePresented = false;
  std::vector<double> benchFrameTimesMs;
  std::vector<double> benchUploadTimesMs;
  std::vector<double> benchPresentTimesMs;
  std::vector<double> benchAvDriftMs;
  std::vector<double> benchDecodeTimesMs;
  std::vector<double> benchDecodeSubmitTimesMs;
  std::vector<double> benchQueueWaitTimesMs;
  std::vector<double> benchConvertTimesMs;
  std::vector<double> benchDemuxTimesUs;
  std::string benchLastOutputPixFmt = "unknown";
  bool benchUsedZeroCopy = false;
  size_t benchSeekIndex = 0;
  bool benchSeekInFlight = false;
  std::chrono::steady_clock::time_point benchSeekStart;
  std::vector<double> benchSeekLatenciesMs;
  uint64_t benchBufferingEvents = 0;
  double benchBufferingDurationMs = 0.0;
  bool benchInBuffering = false;
  std::chrono::steady_clock::time_point benchBufferStart;
  std::chrono::steady_clock::time_point benchLastVideoFrameAt;
  bool benchHasLastVideoFrameAt = false;

  struct BenchSecondBucket {
    int tSec = 0;
    bool steady = false;
    double fps = 0.0;
    double decodedFps = 0.0;
    uint64_t dropsDelta = 0;
    uint64_t dropsLate = 0;
    uint64_t dropsSupersede = 0;
    uint64_t dropsOverflow = 0;
    double decodeP50Ms = 0.0;
    double convertP50Ms = 0.0;
    double uploadP50Ms = 0.0;
    double presentP50Ms = 0.0;
    double ftP95Ms = 0.0;
    double ftP99Ms = 0.0;
    int pktQueue = 0;
    int frameQueue = 0;
    double avDriftMs = 0.0;
    uint64_t bufferingEvents = 0;
  };
  std::vector<BenchSecondBucket> benchTimeSeries1s;
  std::chrono::steady_clock::time_point benchBucketStart = benchOpenStart;
  uint64_t benchBucketFramesPresented = 0;
  uint64_t benchBucketPrevDropsTotal = 0;
  uint64_t benchBucketPrevDropsLate = 0;
  uint64_t benchBucketPrevDropsSupersede = 0;
  uint64_t benchBucketPrevDropsOverflow = 0;
  std::vector<double> benchBucketDecodeMs;
  std::vector<double> benchBucketConvertMs;
  std::vector<double> benchBucketUploadMs;
  std::vector<double> benchBucketPresentMs;
  std::vector<double> benchBucketFtMs;
  std::vector<double> benchBucketAvMs;
  auto benchLastPacingTime = std::chrono::steady_clock::now();
  uint64_t benchLastSampledUploadCounter = 0;

  // Video texture parameters
  SDL_Texture *videoTexture = nullptr;
  bool videoTextureOwnedByProcessor = false;
  int texWidth = 0;
  int texHeight = 0;
  SDL_PixelFormat texFormat = SDL_PIXELFORMAT_UNKNOWN;
  SDL_Colorspace texColorspace = SDL_COLORSPACE_UNKNOWN;
  DecodedFrame currentFrame;

  bool quit = false;
  SDL_Event event;
  bool windowMinimized = false;
  bool isCursorHidden = false;
  double lastMouseActivityTime = 0.0;

  size_t benchPrevDecodeHead = 0;
  size_t benchPrevDecodeSubmitHead = 0;
  size_t benchPrevQueueWaitHead = 0;
  size_t benchPrevConvertHead = 0;
  size_t benchPrevDemuxHead = 0;
  uint64_t benchFramesAtSeekStart = 0;
  const char *rendererNamePtr = SDL_GetRendererName(renderer);
  const std::string benchRendererName =
      rendererNamePtr ? std::string(rendererNamePtr) : std::string("unknown");
#ifdef _WIN32
  // Keep UI/VSync presentation thread responsive under heavy 8-thread
  // software decoding (e.g. 4K60 AV1 libdav1d) so upload copies are not
  // stalled.
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED |
                          ES_DISPLAY_REQUIRED);
#endif
  SDL_DisableScreenSaver();

  std::cout << "Application loop started. Press Space to pause, Left/Right "
               "arrow keys to seek 10s."
            << std::endl;

  bool d3d11DirectActive = false;
#ifdef __linux__
  bool vaapiDirectActive = false;
#endif
  double lastPresentWallSecs = -1.0;

  // isSignalQuitRequested() is a hardcoded `return false` stub on Windows
  // (only POSIX gets real signal-handling via g_signalQuit) -- always-true
  // here is intentional cross-platform behavior, not a bug.
  // cppcheck-suppress knownConditionTrueFalse
  while (!quit && !isSignalQuitRequested()) {
    double currentSecs = SDL_GetTicks() / 1000.0;
    bool uiEventThisIter = false;
    bool videoUpdatedThisIter = false;

    // The whole per-frame body is guarded: PlayerController::openFile()
    // (reached below from drag & drop) recreates decode threads and
    // reallocates several buffers on every call, so an uncaught
    // std::bad_alloc or std::system_error (thread-creation failure) from
    // repeatedly opening/closing files here would otherwise propagate all
    // the way out of main() and std::terminate() the whole app instead of
    // just failing to load that one file.
    try {

      // 1. Process Windows Events & Input Routing
      // SDL3 delivers one SDL_EVENT_DROP_FILE per file for a multi-file OS
      // drag, all within this same poll drain -- collected here so a
      // multi-file drop can be routed into the playlist as one batch instead
      // of each event's openFile() call tearing down and replacing the
      // previous one (previously: only the last dropped file "won").
      std::vector<std::string> droppedPaths;
      while (SDL_PollEvent(&event)) {
        uiEventThisIter = true;
        ImGui_ImplSDL3_ProcessEvent(&event);

        // Notify UI of mouse, keyboard or wheel events to prevent auto-hiding
        if (event.type == SDL_EVENT_MOUSE_MOTION ||
            event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
            event.type == SDL_EVENT_MOUSE_BUTTON_UP ||
            event.type == SDL_EVENT_MOUSE_WHEEL ||
            event.type == SDL_EVENT_KEY_DOWN) {
          lastMouseActivityTime = currentSecs;
          playerUI.notifyMouseActivity(currentSecs);
          if (isCursorHidden) {
            SDL_ShowCursor();
            isCursorHidden = false;
          }
        }

        if (event.type == SDL_EVENT_QUIT) {
          quit = true;
        } else if (event.type == SDL_EVENT_RENDER_DEVICE_LOST) {
#ifdef _WIN32
          std::cerr << "[SDL] SDL_EVENT_RENDER_DEVICE_LOST received"
                    << std::endl;
          d3d11Processor.abandonOnDeviceLost();
          d3d11DirectActive = false;
          controller.setGpuZeroCopyEnabled(false);
          controller.setGpuShaderToneMapEnabled(false);
          videoTexture = nullptr;
          videoTextureOwnedByProcessor = false;
#endif
        } else if (event.type == SDL_EVENT_RENDER_DEVICE_RESET) {
#ifdef _WIN32
          std::cerr << "[SDL] SDL_EVENT_RENDER_DEVICE_RESET received"
                    << std::endl;
          videoTexture = nullptr;
          videoTextureOwnedByProcessor = false;
          d3d11DirectActive = false;
          d3d11Processor.abandonOnDeviceLost();
          if (d3d11Processor.init(renderer)) {
            controller.setGpuShaderToneMapEnabled(true);
          }
#endif
        } else if (event.type == SDL_EVENT_WINDOW_RESIZED) {
          winWidth = event.window.data1;
          winHeight = event.window.data2;
        } else if (event.type == SDL_EVENT_WINDOW_MINIMIZED) {
          windowMinimized = true;
        } else if (event.type == SDL_EVENT_WINDOW_RESTORED) {
          windowMinimized = false;
        } else if (event.type == SDL_EVENT_DROP_FILE) {
          // Drag & Drop media file loading -- see droppedPaths batching above.
          std::cout << "Dropped file detected: " << event.drop.data
                    << std::endl;
          droppedPaths.emplace_back(event.drop.data);
        } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                   !io.WantCaptureMouse) {
          // Double-click on video canvas toggles fullscreen
          if (event.button.button == SDL_BUTTON_LEFT &&
              event.button.clicks == 2) {
            toggleFullscreen(window);
          }
        } else if (event.type == SDL_EVENT_MOUSE_WHEEL &&
                   !io.WantCaptureMouse) {
          // Mouse wheel adjusts volume
          float wheelDelta = event.wheel.y * 5.0f;
          if (wheelDelta != 0.0f) {
            playerUI.adjustVolume(wheelDelta);
          }
        } else if (event.type == SDL_EVENT_KEY_DOWN &&
                   !io.WantCaptureKeyboard) {
          // Process keyboard hotkeys
          switch (event.key.key) {
          case SDLK_SPACE:
            if (controller.getState() == PlayerState::PLAYING) {
              controller.pause();
            } else if (controller.getState() == PlayerState::PAUSED ||
                       controller.getState() == PlayerState::OPENED ||
                       controller.getState() == PlayerState::ENDED) {
              controller.play();
            }
            break;
          case SDLK_F11:
            toggleFullscreen(window);
            break;
          case SDLK_RETURN:
          case SDLK_KP_ENTER:
            if (event.key.mod & SDL_KMOD_ALT) {
              toggleFullscreen(window);
            }
            break;
          case SDLK_M:
            playerUI.toggleMute();
            break;
          case SDLK_UP:
            playerUI.adjustVolume(5.0f);
            break;
          case SDLK_DOWN:
            playerUI.adjustVolume(-5.0f);
            break;
          case SDLK_S:
#ifdef __linux__
            if (currentFrame.frame &&
                currentFrame.frame->format == AV_PIX_FMT_VAAPI &&
                currentFrame.frame->hw_frames_ctx) {
              AVFrame *cpuSnap = av_frame_alloc();
              if (cpuSnap &&
                  av_hwframe_transfer_data(cpuSnap, currentFrame.frame, 0) >= 0) {
                av_frame_copy_props(cpuSnap, currentFrame.frame);
                auto res = FrameExporter::saveFrameAsPng(
                    cpuSnap, controller.getFilename(),
                    controller.getCurrentTime());
                if (res.success) {
                  playerUI.showToast("Screenshot saved: " + res.filepath, false,
                                     3.5);
                } else {
                  playerUI.showToast("Screenshot failed: " + res.errorMessage,
                                     true, 3.5);
                }
              } else {
                playerUI.showToast(
                    "Screenshot failed: hardware frame transfer failed", true,
                    3.5);
              }
              if (cpuSnap) {
                av_frame_free(&cpuSnap);
              }
            } else if (currentFrame.frame && currentFrame.frame->data[0]) {
#else
            if (currentFrame.frame && currentFrame.frame->data[0]) {
#endif
              auto res = FrameExporter::saveFrameAsPng(
                  currentFrame.frame, controller.getFilename(),
                  controller.getCurrentTime());
              if (res.success) {
                playerUI.showToast("Screenshot saved: " + res.filepath, false,
                                   3.5);
              } else {
                playerUI.showToast("Screenshot failed: " + res.errorMessage,
                                   true, 3.5);
              }
            } else {
              playerUI.showToast("No active video frame to capture", true, 2.5);
            }
            break;
          case SDLK_LEFT:
            // Reference time lets repeated presses stack onto a
            // catch-up that is still in flight
            controller.seek(controller.getSeekReferenceTime() - 10.0);
            break;
          case SDLK_RIGHT:
            controller.seek(controller.getSeekReferenceTime() + 10.0);
            break;
          case SDLK_ESCAPE:
            // If in fullscreen, exit fullscreen first; otherwise quit
            if ((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0) {
              SDL_SetWindowFullscreen(window, false);
            } else {
              quit = true;
            }
            break;
          case SDLK_L:
            playerUI.toggleLoop();
            break;

          case SDLK_LEFTBRACKET:
            playerUI.adjustPlaybackSpeed(-0.25f);
            break;
          case SDLK_RIGHTBRACKET:
            playerUI.adjustPlaybackSpeed(+0.25f);
            break;
          case SDLK_BACKSPACE:
            playerUI.resetPlaybackSpeed();
            break;

          case SDLK_D:
            playerUI.toggleDiagnostics();
            break;
          case SDLK_A:
            playerUI.toggleAudioSettings();
            break;
          case SDLK_B:
            playerUI.cycleAudioTrack();
            break;
          case SDLK_V:
            playerUI.cycleSubtitleTrack();
            break;
          case SDLK_G:
            playerUI.adjustSubtitleDelay(-0.05);
            break;
          case SDLK_H:
            playerUI.adjustSubtitleDelay(0.05);
            break;
          case SDLK_P:
            playerUI.togglePlaylistPanel();
            break;
          // `C` for color, since `H` is already the subtitle-delay increment.
          // Shift+C opens the picture adjustment panel rather than claiming
          // a second, unrelated letter: the two panels are the colour pair,
          // and every plain letter that would have read as "picture" is
          // already bound to something else.
          case SDLK_C:
            if (event.key.mod & SDL_KMOD_SHIFT) {
              playerUI.toggleColorPanel();
            } else {
              playerUI.toggleHdrPanel();
            }
            break;
          default:
            break;
          }
        }
      }

      // Route this frame's batched drops (see droppedPaths above): a single
      // dropped file behaves exactly as before (opens it, replacing the
      // playlist); more than one appends them all to the playlist and starts
      // playback on the first newly-added item.
      if (droppedPaths.size() == 1) {
        if (controller.openFile(droppedPaths[0])) {
          controller.play();
        } else {
          playerUI.showToast("Could not open file: " +
                                 controller.getLastOpenError(),
                             true, 8.0);
        }
      } else if (droppedPaths.size() > 1) {
        size_t firstNewIndex = controller.getPlaylist().size();
        controller.getPlaylist().addMany(droppedPaths);
        controller.persistPlaylistState();
        controller.playlistPlayIndex(static_cast<int>(firstNewIndex));
      }

      // Auto-hide mouse cursor after 2.5s of inactivity when not interacting
      // with ImGui
      if (!isCursorHidden && !io.WantCaptureMouse &&
          (currentSecs - lastMouseActivityTime > 2.5)) {
        SDL_HideCursor();
        isCursorHidden = true;
        uiEventThisIter = true;
      }

      // Applies a completed background loudness prescan, if one just
      // finished -- see PlayerController::prescanLoudnessForCurrentFile()
      // (the decode-based path runs on a background thread specifically so
      // opening a new file above never blocks this event loop).
      controller.pollPendingLoudnessPrescan();

      // Auto-advances to the playlist's next item once playback reaches
      // PlayerState::ENDED (no-op while the per-file Loop toggle is on, since
      // that already keeps playback from ever reaching ENDED -- see
      // PlayerController::pollPlaylistAutoAdvance()).
      controller.pollPlaylistAutoAdvance();

      // 2. Decode Video Frames & Synchronize to Master Clock
      uint64_t benchThisUploadUs = 0;
      if (controller.hasVideo()) {
        if (controller.hasSeeked()) {
          if (currentFrame.frame) {
            if (!currentFramePresented) {
              controller.getPipelineMetrics().m_discardedSeekCount.fetch_add(
                  1, std::memory_order_relaxed);
            }
            av_frame_free(&currentFrame.frame);
          }
          currentFramePresented = false;
          controller.clearSeeked();
        }

        double timeNow = controller.getCurrentTime();
        // During a seek catch-up only the target frame is delivered;
        // present it as soon as it arrives instead of pacing it against
        // the playback clock.
        bool seekCatchup = controller.isCatchingUp();

        DecodedFrame targetFrame;
        bool hasTarget = false;
        int supersededThisTick = 0;

        while (true) {
          if (renderUnpacedMode && hasTarget) {
            break;
          }
          if (hasTarget && !renderUnpacedMode && !seekCatchup) {
            const double lateSec = timeNow - targetFrame.pts;
            const size_t qSize = controller.getDecodedFrameQueue().size();
            // Smooth pacing <= 28 ms; 28-50 ms preserve >= 1 queued frame to
            // prevent 29/30 FPS VSync beat-aliasing; above 50 ms drain all
            // stale frames to shed GPU upload load and clamp A/V lag under
            // heavy bursts (P95 < 50 ms).
            if ((lateSec <= 0.028) ||
                (lateSec <= 0.050 && (qSize < 2 || supersededThisTick >= 1)) ||
                (lateSec > 0.050 && qSize == 0)) {
              break;
            }
          }
          DecodedFrame nextFrame;
          if (!controller.getDecodedFrameQueue().peek(nextFrame)) {
            break; // Queue is empty
          }

          // Present the frame when its PTS is <= current playback time.
          // When picking the first frame for this VSync slot (!hasTarget),
          // allow a small half-refresh presentation lead (~half frame interval,
          // capped at 8.5 ms) so 59.94/60 fps playback on a 60 Hz display does
          // not beat-skip every 3rd VSync when the audio clock steps by 10-21
          // ms.
          const double srcFps = controller.getVideoFrameRate();
          const double frameInterval =
              (srcFps > 1.0) ? (1.0 / srcFps) : (1.0 / 60.0);
          const double leadSec =
              !hasTarget ? (std::min)(0.0085, frameInterval * 0.52) : 0.0;
          if (!renderUnpacedMode && nextFrame.pts > timeNow + leadSec &&
              !seekCatchup) {
            if (!currentFrame.frame && !hasTarget) {
              // Allow popping the first frame whenever no frame is currently
              // displayed (e.g. after seek or loop)
            } else {
              break;
            }
          }

          DecodedFrame poppedFrame;
          if (controller.getDecodedFrameQueue().pop(poppedFrame)) {
            if (poppedFrame.enqueueTime.time_since_epoch().count() > 0) {
              const float qwUs = static_cast<float>(
                  std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() -
                      poppedFrame.enqueueTime)
                      .count());
              controller.getPipelineMetrics().recordFrameQueueWait(qwUs);
            }
            if (hasTarget && targetFrame.frame) {
              if (benchTraceFile.is_open()) {
                const double msNow =
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - benchOpenStart)
                        .count();
                benchTraceFile
                    << "{\"id\":" << targetFrame.frameId
                    << ",\"pts\":" << targetFrame.pts << ",\"t_ms\":" << msNow
                    << ",\"audio_s\":" << timeNow
                    << ",\"dec_ms\":" << (targetFrame.decodeUs / 1000.0)
                    << ",\"sub_ms\":" << (targetFrame.decodeSubmitUs / 1000.0)
                    << ",\"disp\":\"render_supersede\"}\n";
              }
              av_frame_free(&targetFrame.frame);
              controller.getPipelineMetrics().m_framesDroppedCount.fetch_add(
                  1, std::memory_order_relaxed);
              controller.getPipelineMetrics()
                  .m_dropReasonRenderSupersede.fetch_add(
                      1, std::memory_order_relaxed);
              supersededThisTick++;
            }
            targetFrame = poppedFrame;
            hasTarget = true;
          }
        }

        bool benchPresentedThisIter = false;
        bool shouldUpdateTexture = false;
        if (hasTarget) {
          if (currentFrame.frame) {
            if (!currentFramePresented) {
              controller.getPipelineMetrics().m_framesDroppedCount.fetch_add(
                  1, std::memory_order_relaxed);
              controller.getPipelineMetrics()
                  .m_dropReasonRenderSupersede.fetch_add(
                      1, std::memory_order_relaxed);
            }
            av_frame_free(&currentFrame.frame);
          }
          currentFrame = targetFrame;
          currentFramePresented = false;
          shouldUpdateTexture = true;
        }

#ifdef __linux__
        const bool curFrameValid =
            currentFrame.frame &&
            (currentFrame.frame->data[0] ||
             (currentFrame.frame->format == AV_PIX_FMT_VAAPI &&
              currentFrame.frame->hw_frames_ctx));
#else
        const bool curFrameValid =
            currentFrame.frame && currentFrame.frame->data[0];
#endif
        if (curFrameValid) {
          bool tryGpuProcessor = false;
#ifdef _WIN32
          if (d3d11Processor.isReady()) {
            const int fmt = currentFrame.frame->format;
            const bool isHdrOrColor =
                (currentFrame.toneMap.transfer !=
                 naikav::video::HdrTransfer::None) ||
                !currentFrame.toneMap.colorAdjust.isNeutral();
            const bool gpu10Bit =
                (fmt == AV_PIX_FMT_YUV420P10LE) ||
                (fmt == AV_PIX_FMT_P010LE && !rendererSupportsP010);
            const bool largeSwPlanar =
                (currentFrame.width >= 2560 || currentFrame.height >= 1440) &&
                (fmt == AV_PIX_FMT_YUV420P || fmt == AV_PIX_FMT_YUVJ420P);
            if (fmt == AV_PIX_FMT_D3D11) {
              tryGpuProcessor = true;
            } else if ((isHdrOrColor || gpu10Bit || largeSwPlanar) &&
                       (fmt == AV_PIX_FMT_YUV420P10LE ||
                        fmt == AV_PIX_FMT_P010LE || fmt == AV_PIX_FMT_NV12 ||
                        fmt == AV_PIX_FMT_YUV420P ||
                        fmt == AV_PIX_FMT_YUVJ420P)) {
              tryGpuProcessor = true;
            }
          }
#endif
#ifdef __linux__
          bool vaapiFallbackActive = false;
          AVFrame *vaapiFallbackFrame = nullptr;
          if (vaapiProcessor.isReady() &&
              currentFrame.frame->format == AV_PIX_FMT_VAAPI) {
            tryGpuProcessor = true;
          }
#endif

          if (tryGpuProcessor) {
#ifdef __linux__
            if (shouldUpdateTexture) {
              if (controller.getPipelineMetrics().m_profilingEnabled.load(
                      std::memory_order_relaxed)) {
                const double benchAvOffsetMs =
                    (currentFrame.pts - timeNow) * 1000.0;
                controller.getPipelineMetrics().m_avClockOffsetMs.record(
                    static_cast<float>(benchAvOffsetMs));
              }
              auto now = std::chrono::steady_clock::now();
              if (controller.getState() == PlayerState::PLAYING) {
                uint64_t pacingUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        now - benchLastPacingTime)
                        .count();
                if (pacingUs < 1000000) {
                  controller.setFramePacingUs(pacingUs);
                }
              }
              benchLastPacingTime = now;

              auto renderStart = std::chrono::steady_clock::now();
              naikav::video::VaapiRenderParams vp{};
              vp.hdrTransfer = currentFrame.toneMap.transfer;
              vp.srcPeakNits = currentFrame.toneMap.srcPeakNits;
              vp.dstPeakNits = currentFrame.toneMap.dstPeakNits;
              vp.colorAdjust = currentFrame.toneMap.colorAdjust;
              if (vaapiProcessor.setFrame(currentFrame.frame, vp)) {
                if (videoTexture && !videoTextureOwnedByProcessor) {
                  SDL_DestroyTexture(videoTexture);
                }
                videoTexture = nullptr;
                videoTextureOwnedByProcessor = true;
                vaapiDirectActive = true;
                texWidth = currentFrame.width;
                texHeight = currentFrame.height;
                texFormat = SDL_PIXELFORMAT_RGBA32;
                texColorspace = SDL_COLORSPACE_SRGB;
                videoUpdatedThisIter = true;

                auto renderEnd = std::chrono::steady_clock::now();
                uint64_t renderUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        renderEnd - renderStart)
                        .count();
                benchThisUploadUs = renderUs;
                benchPresentedThisIter = true;
                controller.setVideoRenderTimeUs(renderUs);
                if (controller.getPipelineMetrics().m_profilingEnabled.load(
                        std::memory_order_relaxed)) {
                  controller.getPipelineMetrics().m_uploadTimeUs.record(
                      static_cast<float>(renderUs));
                }
                if (benchEnabled) {
                  benchUsedZeroCopy = true;
                  benchLastOutputPixFmt = vaapiProcessor.cachedIs10Bit()
                                              ? "vaapi_dmabuf_p010"
                                              : "vaapi_dmabuf_nv12";
                }
                playerUI.registerVideoFrameRendered(currentSecs);
              } else if (currentFrame.frame->hw_frames_ctx) {
                // Runtime fallback: DMA-BUF import failed for this frame/format,
                // so read back to CPU and render via SDL texture instead of
                // dropping or freezing the video.
                vaapiFallbackFrame = av_frame_alloc();
                if (vaapiFallbackFrame &&
                    av_hwframe_transfer_data(vaapiFallbackFrame,
                                             currentFrame.frame, 0) >= 0) {
                  av_frame_copy_props(vaapiFallbackFrame, currentFrame.frame);
                  vaapiFallbackActive = true;
                  vaapiDirectActive = false;
                  vaapiProcessor.clearCachedFrame();
                } else if (vaapiFallbackFrame) {
                  av_frame_free(&vaapiFallbackFrame);
                }
              }
            }
#endif
#ifdef _WIN32
            if (shouldUpdateTexture) {
              if (controller.getPipelineMetrics().m_profilingEnabled.load(
                      std::memory_order_relaxed)) {
                const double benchAvOffsetMs =
                    (currentFrame.pts - timeNow) * 1000.0;
                controller.getPipelineMetrics().m_avClockOffsetMs.record(
                    static_cast<float>(benchAvOffsetMs));
              }
              auto now = std::chrono::steady_clock::now();
              if (controller.getState() == PlayerState::PLAYING) {
                uint64_t pacingUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        now - benchLastPacingTime)
                        .count();
                if (pacingUs < 1000000) {
                  controller.setFramePacingUs(pacingUs);
                }
              }
              benchLastPacingTime = now;

              auto renderStart = std::chrono::steady_clock::now();
              naikav::video::D3D11RenderParams gpuParams{};
              gpuParams.hdrTransfer = currentFrame.toneMap.transfer;
              gpuParams.srcPeakNits = currentFrame.toneMap.srcPeakNits;
              gpuParams.dstPeakNits = currentFrame.toneMap.dstPeakNits;
              gpuParams.colorAdjust = currentFrame.toneMap.colorAdjust;
              int dstW = (currentFrame.targetWidth > 0)
                             ? currentFrame.targetWidth
                             : currentFrame.width;
              int dstH = (currentFrame.targetHeight > 0)
                             ? currentFrame.targetHeight
                             : currentFrame.height;
              int rendOutW = 0, rendOutH = 0;
              if (SDL_GetCurrentRenderOutputSize(renderer, &rendOutW,
                                                 &rendOutH) &&
                  rendOutW > 0 && rendOutH > 0 &&
                  (dstW > rendOutW || dstH > rendOutH)) {
                const double scale = (std::min)(static_cast<double>(rendOutW) /
                                                    static_cast<double>(dstW),
                                                static_cast<double>(rendOutH) /
                                                    static_cast<double>(dstH));
                dstW =
                    (std::max)(2, static_cast<int>(std::lround(dstW * scale)) &
                                      ~1);
                dstH =
                    (std::max)(2, static_cast<int>(std::lround(dstH * scale)) &
                                      ~1);
              }
              gpuParams.targetWidth = dstW;
              gpuParams.targetHeight = dstH;

              SDL_Texture *gpuTex = nullptr;
              int gpuW = 0;
              int gpuH = 0;
              if (d3d11Processor.uploadFrameForShader(
                      currentFrame.frame, gpuParams, gpuTex, gpuW, gpuH)) {
                if (videoTexture && !videoTextureOwnedByProcessor) {
                  SDL_DestroyTexture(videoTexture);
                }
                videoTextureOwnedByProcessor = true;
                if (gpuTex) {
                  videoTexture = gpuTex;
                  d3d11DirectActive = false;
                  texWidth = gpuW;
                  texHeight = gpuH;
                } else {
                  videoTexture = nullptr;
                  d3d11DirectActive = true;
                  texWidth =
                      (currentFrame.width > 0) ? currentFrame.width : gpuW;
                  texHeight =
                      (currentFrame.height > 0) ? currentFrame.height : gpuH;
                }
                texFormat = SDL_PIXELFORMAT_BGRA32;
                texColorspace = SDL_COLORSPACE_SRGB;
                videoUpdatedThisIter = true;

                auto renderEnd = std::chrono::steady_clock::now();
                uint64_t renderUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        renderEnd - renderStart)
                        .count();
                benchThisUploadUs = renderUs;
                benchPresentedThisIter = true;
                controller.setVideoRenderTimeUs(renderUs);
                if (controller.getPipelineMetrics().m_profilingEnabled.load(
                        std::memory_order_relaxed)) {
                  controller.getPipelineMetrics().m_uploadTimeUs.record(
                      static_cast<float>(renderUs));
                }
                if (benchEnabled) {
                  if (currentFrame.frame->format == AV_PIX_FMT_D3D11) {
                    benchUsedZeroCopy = true;
                  }
                  benchLastOutputPixFmt =
                      (currentFrame.frame->format == AV_PIX_FMT_D3D11 &&
                       gpuParams.hdrTransfer ==
                           naikav::video::HdrTransfer::None &&
                       gpuParams.colorAdjust.isNeutral())
                          ? "d3d11_nv12"
                          : "d3d11_bgra32";
                }
                playerUI.registerVideoFrameRendered(currentSecs);
              }
            }
#endif
          }
#ifdef __linux__
          if (!tryGpuProcessor || vaapiFallbackActive) {
            AVFrame *uploadFrame =
                vaapiFallbackActive ? vaapiFallbackFrame : currentFrame.frame;
            if (vaapiFallbackActive && !uploadFrame) {
              uploadFrame = currentFrame.frame;
            }
#else
          else {
            AVFrame *uploadFrame = currentFrame.frame;
#endif
            d3d11DirectActive = false;
#ifdef _WIN32
            d3d11Processor.clearCachedShaderFrame();
#endif
#ifdef __linux__
            vaapiDirectActive = false;
            vaapiProcessor.clearCachedFrame();
#endif
            SDL_PixelFormat targetFormat = SDL_PIXELFORMAT_IYUV;
            if (uploadFrame->format == AV_PIX_FMT_NV12) {
              targetFormat = SDL_PIXELFORMAT_NV12;
            } else if (uploadFrame->format == AV_PIX_FMT_NV21) {
              targetFormat = SDL_PIXELFORMAT_NV21;
            } else if (uploadFrame->format == AV_PIX_FMT_P010LE) {
              targetFormat = SDL_PIXELFORMAT_P010;
            } else if (uploadFrame->format == AV_PIX_FMT_RGBA) {
              // Tone mapped / adjusted frame in native GPU RGBA32 format,
              // bypassing SDL3's CPU RGB24->RGBA32 fallback conversion.
              targetFormat = SDL_PIXELFORMAT_RGBA32;
            } else if (uploadFrame->format == AV_PIX_FMT_RGB24) {
              // Tone mapped HDR: the decoder hands over packed RGB rather
              // than YUV, so the frame skips the GPU's YUV conversion
              // entirely instead of being packed back into YUV first.
              targetFormat = SDL_PIXELFORMAT_RGB24;
            }
            if (benchEnabled) {
              const char *pf = av_get_pix_fmt_name(
                  static_cast<AVPixelFormat>(uploadFrame->format));
              if (pf) {
                benchLastOutputPixFmt = pf;
              }
            }

            SDL_Colorspace colorspace = getSDLColorspace(uploadFrame);

            if (videoTextureOwnedByProcessor) {
              videoTexture = nullptr;
              videoTextureOwnedByProcessor = false;
              texWidth = 0;
              texHeight = 0;
              texFormat = SDL_PIXELFORMAT_UNKNOWN;
              texColorspace = SDL_COLORSPACE_UNKNOWN;
            }

            // Re-create video display texture if dimensions, pixel format, or
            // colorspace changed
            if (!videoTexture || texWidth != currentFrame.width ||
                texHeight != currentFrame.height || texFormat != targetFormat ||
                texColorspace != colorspace) {
              if (videoTexture && !videoTextureOwnedByProcessor) {
                SDL_DestroyTexture(videoTexture);
              }
              texWidth = currentFrame.width;
              texHeight = currentFrame.height;
              texFormat = targetFormat;
              texColorspace = colorspace;
              videoTextureOwnedByProcessor = false;

              SDL_PropertiesID props = SDL_CreateProperties();
              SDL_SetNumberProperty(
                  props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, texFormat);
              SDL_SetNumberProperty(props,
                                    SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER,
                                    SDL_TEXTUREACCESS_STREAMING);
              SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER,
                                    texWidth);
              SDL_SetNumberProperty(
                  props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, texHeight);
              SDL_SetNumberProperty(props,
                                    SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER,
                                    texColorspace);
              videoTexture = SDL_CreateTextureWithProperties(renderer, props);
              SDL_DestroyProperties(props);

              if (videoTexture) {
                SDL_SetTextureScaleMode(videoTexture, SDL_SCALEMODE_LINEAR);
              }
            }

            if (shouldUpdateTexture) {
              if (controller.getPipelineMetrics().m_profilingEnabled.load(
                      std::memory_order_relaxed)) {
                const double benchAvOffsetMs =
                    (currentFrame.pts - timeNow) * 1000.0;
                controller.getPipelineMetrics().m_avClockOffsetMs.record(
                    static_cast<float>(benchAvOffsetMs));
              }
              // Frame pacing: time elapsed since the last texture update
              auto now = std::chrono::steady_clock::now();
              if (controller.getState() == PlayerState::PLAYING) {
                uint64_t pacingUs =
                    std::chrono::duration_cast<std::chrono::microseconds>(
                        now - benchLastPacingTime)
                        .count();
                // cap pacing to a reasonable value (e.g. 1 second) to prevent
                // huge values after pausing/seeking
                if (pacingUs < 1000000) {
                  controller.setFramePacingUs(pacingUs);
                }
              }
              benchLastPacingTime = now;

              auto renderStart = std::chrono::steady_clock::now();
              // Copy raw plane segments directly to GPU-mapped texture memory
              if (texFormat == SDL_PIXELFORMAT_RGB24 ||
                  texFormat == SDL_PIXELFORMAT_RGBA32) {
                SDL_UpdateTexture(videoTexture, nullptr, uploadFrame->data[0],
                                  uploadFrame->linesize[0]);
              } else if (texFormat == SDL_PIXELFORMAT_NV12 ||
                         texFormat == SDL_PIXELFORMAT_NV21 ||
                         texFormat == SDL_PIXELFORMAT_P010) {
                SDL_UpdateNVTexture(videoTexture, nullptr, uploadFrame->data[0],
                                    uploadFrame->linesize[0],
                                    uploadFrame->data[1],
                                    uploadFrame->linesize[1]);
              } else {
                SDL_UpdateYUVTexture(
                    videoTexture, nullptr, uploadFrame->data[0],
                    uploadFrame->linesize[0], uploadFrame->data[1],
                    uploadFrame->linesize[1], uploadFrame->data[2],
                    uploadFrame->linesize[2]);
              }
              auto renderEnd = std::chrono::steady_clock::now();
              uint64_t renderUs =
                  std::chrono::duration_cast<std::chrono::microseconds>(
                      renderEnd - renderStart)
                      .count();
              benchThisUploadUs = renderUs;
              benchPresentedThisIter = true;
              controller.setVideoRenderTimeUs(renderUs);
              if (controller.getPipelineMetrics().m_profilingEnabled.load(
                      std::memory_order_relaxed)) {
                controller.getPipelineMetrics().m_uploadTimeUs.record(
                    static_cast<float>(renderUs));
              }

              playerUI.registerVideoFrameRendered(currentSecs);
            }
          }
#ifdef __linux__
          if (vaapiFallbackFrame) {
            av_frame_free(&vaapiFallbackFrame);
          }
#endif
        }

        if (benchPresentedThisIter) {
          videoUpdatedThisIter = true;
        }
        if (benchEnabled) {
          const auto nowTp = std::chrono::steady_clock::now();
          if (benchPresentedThisIter) {
            benchFramesPresentedTotal++;
            benchLastVideoFrameAt = nowTp;
            benchHasLastVideoFrameAt = true;
            if (benchInBuffering) {
              benchBufferingDurationMs +=
                  std::chrono::duration<double, std::milli>(nowTp -
                                                            benchBufferStart)
                      .count();
              benchInBuffering = false;
            }
          } else if (benchFirstFrameSeen &&
                     controller.getState() == PlayerState::PLAYING &&
                     !controller.isSeeking() && !controller.isCatchingUp() &&
                     !controller.isEOF() &&
                     controller.getVideoFrameQueueSize() == 0 &&
                     benchHasLastVideoFrameAt) {
            double srcFps = controller.getVideoFrameRate();
            double expectedMs = (srcFps > 1.0) ? (1000.0 / srcFps) : 33.33;
            double gapMs = std::chrono::duration<double, std::milli>(
                               nowTp - benchLastVideoFrameAt)
                               .count();
            if (!benchInBuffering &&
                gapMs > (std::max)(100.0, expectedMs * 2.5)) {
              benchInBuffering = true;
              benchBufferStart = benchLastVideoFrameAt;
              benchBufferingEvents++;
            }
          }
          (void)benchThisUploadUs;
        }
      } else {
        // Cleanup video texture and frame if player is stopped/uninitialized
        d3d11DirectActive = false;
#ifdef _WIN32
        d3d11Processor.clearCachedShaderFrame();
#endif
#ifdef __linux__
        vaapiDirectActive = false;
        vaapiProcessor.clearCachedFrame();
        vaapiProcessor.clearImageCache();
#endif
        if (videoTexture) {
          if (!videoTextureOwnedByProcessor) {
            SDL_DestroyTexture(videoTexture);
          }
          videoTexture = nullptr;
          videoTextureOwnedByProcessor = false;
          texWidth = 0;
          texHeight = 0;
          texFormat = SDL_PIXELFORMAT_UNKNOWN;
          texColorspace = SDL_COLORSPACE_UNKNOWN;
        }
        if (currentFrame.frame) {
          av_frame_free(&currentFrame.frame);
        }
      }

      int rendOutW = winWidth;
      int rendOutH = winHeight;
      {
        int outW = 0;
        int outH = 0;
        if (SDL_GetCurrentRenderOutputSize(renderer, &outW, &outH) &&
            outW > 0 && outH > 0) {
          rendOutW = outW;
          rendOutH = outH;
          controller.setDisplaySize(outW, outH);
        }
      }

#ifdef _WIN32
      const bool hasDirectGpu =
          d3d11DirectActive && d3d11Processor.hasCachedShaderFrame();
#elif defined(__linux__)
      (void)d3d11DirectActive;
      const bool hasDirectGpu =
          vaapiDirectActive && vaapiProcessor.hasCachedFrame();
#else
      (void)rendOutW;
      (void)rendOutH;
      (void)d3d11DirectActive;
      const bool hasDirectGpu = false;
#endif
      const bool hasRenderableVideo =
          ((videoTexture != nullptr) || hasDirectGpu) &&
          (texWidth > 0 && texHeight > 0);
      const auto pStateNow = controller.getState();
      const bool doRenderAndPresent =
          !(controller.hasVideo() && hasRenderableVideo &&
            !videoUpdatedThisIter && !uiEventThisIter && !windowMinimized &&
            !playerUI.hasActiveOverlay(currentSecs) &&
            controller.getSelectedSubtitleTrack() < 0 &&
            lastPresentWallSecs > 0.0 &&
            ((pStateNow == PlayerState::PLAYING &&
              (currentSecs - lastPresentWallSecs < 0.50)) ||
             (pStateNow == PlayerState::PAUSED &&
              (currentSecs - lastPresentWallSecs < 0.12))));

      auto presentStart = std::chrono::steady_clock::now();
      if (doRenderAndPresent) {
        // 3. Rendering Pipeline
        SDL_FRect dstRect{0.0f, 0.0f, 0.0f, 0.0f};
        bool coversWindow = false;
        if (hasRenderableVideo && winWidth > 0 && winHeight > 0) {
          float windowAspect = static_cast<float>(winWidth) / winHeight;
          float videoAspect = static_cast<float>(texWidth) / texHeight;
          if (windowAspect > videoAspect) {
            dstRect.h = static_cast<float>(winHeight);
            dstRect.w = winHeight * videoAspect;
            dstRect.x = static_cast<float>(winWidth - dstRect.w) / 2.0f;
            dstRect.y = 0.0f;
          } else {
            dstRect.w = static_cast<float>(winWidth);
            dstRect.h = winWidth / videoAspect;
            dstRect.x = 0.0f;
            dstRect.y = static_cast<float>(winHeight - dstRect.h) / 2.0f;
          }
          coversWindow = (dstRect.x <= 0.5f && dstRect.y <= 0.5f &&
                          dstRect.w >= static_cast<float>(winWidth) - 0.5f &&
                          dstRect.h >= static_cast<float>(winHeight) - 0.5f);
        }

        if (!coversWindow) {
          SDL_SetRenderDrawColor(renderer, 15, 15, 17,
                                 255); // Dark grey background
          SDL_RenderClear(renderer);
        }

        // A. Draw Centered Letterboxed Video Frame
        if (hasRenderableVideo) {
          bool drawnDirectly = false;
#ifdef _WIN32
          if (hasDirectGpu) {
            if (coversWindow) {
              // Ensure SDL binds mainRenderTargetView without an 8.3 MB
              // fullscreen clear.
              SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
              SDL_FRect corner{0.0f, 0.0f, 1.0f, 1.0f};
              SDL_RenderFillRect(renderer, &corner);
            }
            const float scaleX = (winWidth > 0)
                                     ? (static_cast<float>(rendOutW) /
                                        static_cast<float>(winWidth))
                                     : 1.0f;
            const float scaleY = (winHeight > 0)
                                     ? (static_cast<float>(rendOutH) /
                                        static_cast<float>(winHeight))
                                     : 1.0f;
            if (d3d11Processor.drawCachedToCurrentTarget(
                    dstRect.x * scaleX, dstRect.y * scaleY, dstRect.w * scaleX,
                    dstRect.h * scaleY)) {
              drawnDirectly = true;
            } else {
              SDL_Texture *fbTex = nullptr;
              int fbW = 0, fbH = 0;
              if (d3d11Processor.renderCachedToShaderTexture(fbTex, fbW, fbH) &&
                  fbTex) {
                SDL_RenderTexture(renderer, fbTex, nullptr, &dstRect);
                drawnDirectly = true;
              }
            }
          }
#endif
#ifdef __linux__
          if (hasDirectGpu) {
            const float scaleX = (winWidth > 0)
                                     ? (static_cast<float>(rendOutW) /
                                        static_cast<float>(winWidth))
                                     : 1.0f;
            const float scaleY = (winHeight > 0)
                                     ? (static_cast<float>(rendOutH) /
                                        static_cast<float>(winHeight))
                                     : 1.0f;
            if (vaapiProcessor.drawCached(renderer, dstRect.x * scaleX,
                                          dstRect.y * scaleY,
                                          dstRect.w * scaleX,
                                          dstRect.h * scaleY, rendOutW,
                                          rendOutH)) {
              drawnDirectly = true;
            }
          }
#endif
          if (!drawnDirectly && videoTexture) {
            const auto colorSettings = controller.getColorAdjustSettings();
            if (!videoTextureOwnedByProcessor &&
                !controller.isLastFrameToneMapped() &&
                colorSettings.isGpuModulationEligible()) {
              float rMod = 1.0f, gMod = 1.0f, bMod = 1.0f;
              naikav::video::getGpuColorModulation(colorSettings, rMod, gMod,
                                                   bMod);
              SDL_SetTextureColorModFloat(videoTexture, rMod, gMod, bMod);
            } else {
              SDL_SetTextureColorModFloat(videoTexture, 1.0f, 1.0f, 1.0f);
            }
            SDL_RenderTexture(renderer, videoTexture, nullptr, &dstRect);
          }
        }

        // B. Render Dear ImGui UI Overlay
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        playerUI.draw(winWidth, winHeight, currentSecs);

        ImGui::Render();
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);

        presentStart = std::chrono::steady_clock::now();
        if (!windowMinimized) {
          SDL_RenderPresent(renderer);
          lastPresentWallSecs = static_cast<double>(SDL_GetTicks()) / 1000.0;
          if (videoUpdatedThisIter) {
            currentFramePresented = true;
            controller.notifyFirstPostLoopFramePresented();
            controller.notifyFirstVideoFramePresented(currentFrame.pts);
            if (benchTraceFile.is_open()) {
              const double msNow =
                  std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - benchOpenStart)
                      .count();
              benchTraceFile
                  << "{\"id\":" << currentFrame.frameId
                  << ",\"pts\":" << currentFrame.pts << ",\"t_ms\":" << msNow
                  << ",\"dec_ms\":" << (currentFrame.decodeUs / 1000.0)
                  << ",\"sub_ms\":" << (currentFrame.decodeSubmitUs / 1000.0)
                  << ",\"up_ms\":"
                  << (static_cast<double>(benchThisUploadUs) / 1000.0)
                  << ",\"disp\":\"presented\"}\n";
            }
          }
        }
      }
      auto presentEnd = std::chrono::steady_clock::now();
      uint64_t presentUs =
          (doRenderAndPresent && !windowMinimized)
              ? std::chrono::duration_cast<std::chrono::microseconds>(
                    presentEnd - presentStart)
                    .count()
              : 0;
      if (doRenderAndPresent && !windowMinimized) {
        controller.setPresentTimeUs(presentUs);
      }

      // Benchmark telemetry & automated termination
      {
        const double wallSinceOpenSec =
            std::chrono::duration<double>(presentEnd - benchOpenStart).count();
#ifdef __linux__
        const bool benchCurValid =
            currentFrame.frame &&
            (currentFrame.frame->data[0] ||
             (currentFrame.frame->format == AV_PIX_FMT_VAAPI &&
              currentFrame.frame->hw_frames_ctx));
#else
        const bool benchCurValid =
            currentFrame.frame && currentFrame.frame->data[0];
#endif
        if (!benchFirstFrameSeen && controller.hasVideo() && benchCurValid) {
          benchFirstFrameSeen = true;
          benchStartupLatencyMs = std::chrono::duration<double, std::milli>(
                                      presentEnd - benchOpenStart)
                                      .count();
        }
        if (benchSeekInFlight && !controller.isSeeking() &&
            !controller.isCatchingUp() &&
            benchFramesPresentedTotal > benchFramesAtSeekStart) {
          benchSeekInFlight = false;
          benchSeekLatenciesMs.push_back(
              std::chrono::duration<double, std::milli>(presentEnd -
                                                        benchSeekStart)
                  .count());
          benchSeekIndex++;
        }
        if (benchEnabled) {
          const bool inSteady =
              (wallSinceOpenSec >= benchWarmupSec) && benchFirstFrameSeen;
          if (inSteady && !benchWarmupStarted) {
            benchWarmupStarted = true;
            benchSteadyStart = presentEnd;
            benchLastSampledUploadCounter = benchFramesPresentedTotal;
            const auto &pmW = controller.getPipelineMetrics();
            benchWarmupDecoded =
                pmW.m_framesDecodedCount.load(std::memory_order_relaxed);
            benchWarmupDropsLate =
                pmW.m_dropReasonLateDecode.load(std::memory_order_relaxed);
            benchWarmupDropsSupersede =
                pmW.m_dropReasonRenderSupersede.load(std::memory_order_relaxed);
            benchWarmupDropsOverflow =
                pmW.m_dropReasonQueueOverflow.load(std::memory_order_relaxed);
            benchWarmupDropsConvertFail =
                pmW.m_dropReasonConvertFail.load(std::memory_order_relaxed);
            benchWarmupStaleSeek =
                pmW.m_dropReasonStaleSeek.load(std::memory_order_relaxed);
            benchWarmupDiscardedCatchup =
                pmW.m_discardedCatchupCount.load(std::memory_order_relaxed);
            benchWarmupDiscardedSeek =
                pmW.m_discardedSeekCount.load(std::memory_order_relaxed);
            benchWarmupDiscardedShutdown =
                pmW.m_discardedShutdownCount.load(std::memory_order_relaxed);
            benchWarmupPending =
                controller.getVideoFrameQueueSize() +
                ((currentFrame.frame && !currentFramePresented) ? 1ULL : 0ULL);
            benchDropsCaptured = true;
            benchPrevDecodeHead = pmW.m_decodeTimePerFrameUs.getHead();
            benchPrevDecodeSubmitHead = pmW.m_decodeSubmitTimeUs.getHead();
            benchPrevQueueWaitHead = pmW.m_frameQueueWaitUs.getHead();
            benchPrevConvertHead = pmW.m_convertTimeUs.getHead();
            benchPrevDemuxHead = pmW.m_demuxTimePerPacketUs.getHead();
          }
          auto drainRingNew = [](const MetricRing<256> &ring, size_t &prevHead,
                                 std::vector<double> *dstAll,
                                 std::vector<double> *dstBucket, double div) {
            size_t cur = ring.getHead();
            if (cur > prevHead) {
              size_t count = std::min<size_t>(cur - prevHead, 256);
              float tmp[256];
              size_t got = ring.snapshot(tmp, count);
              for (size_t k = 0; k < got; ++k) {
                double val = static_cast<double>(tmp[k]) / div;
                if (dstAll)
                  dstAll->push_back(val);
                if (dstBucket)
                  dstBucket->push_back(val);
              }
              prevHead = cur;
            }
          };
          const double presMsVal = static_cast<double>(presentUs) / 1000.0;
          if (doRenderAndPresent && !windowMinimized) {
            benchBucketPresentMs.push_back(presMsVal);
          }

          if (inSteady) {
            if (doRenderAndPresent && !windowMinimized) {
              benchPresentTimesMs.push_back(presMsVal);
            }
            drainRingNew(controller.getPipelineMetrics().m_decodeTimePerFrameUs,
                         benchPrevDecodeHead, &benchDecodeTimesMs,
                         &benchBucketDecodeMs, 1000.0);
            drainRingNew(controller.getPipelineMetrics().m_decodeSubmitTimeUs,
                         benchPrevDecodeSubmitHead, &benchDecodeSubmitTimesMs,
                         nullptr, 1000.0);
            drainRingNew(controller.getPipelineMetrics().m_frameQueueWaitUs,
                         benchPrevQueueWaitHead, &benchQueueWaitTimesMs,
                         nullptr, 1000.0);
            drainRingNew(controller.getPipelineMetrics().m_convertTimeUs,
                         benchPrevConvertHead, &benchConvertTimesMs,
                         &benchBucketConvertMs, 1000.0);
            drainRingNew(controller.getPipelineMetrics().m_demuxTimePerPacketUs,
                         benchPrevDemuxHead, &benchDemuxTimesUs, nullptr, 1.0);
          } else {
            drainRingNew(controller.getPipelineMetrics().m_decodeTimePerFrameUs,
                         benchPrevDecodeHead, nullptr, &benchBucketDecodeMs,
                         1000.0);
            drainRingNew(controller.getPipelineMetrics().m_decodeSubmitTimeUs,
                         benchPrevDecodeSubmitHead, nullptr, nullptr, 1000.0);
            drainRingNew(controller.getPipelineMetrics().m_frameQueueWaitUs,
                         benchPrevQueueWaitHead, nullptr, nullptr, 1000.0);
            drainRingNew(controller.getPipelineMetrics().m_convertTimeUs,
                         benchPrevConvertHead, nullptr, &benchBucketConvertMs,
                         1000.0);
            drainRingNew(controller.getPipelineMetrics().m_demuxTimePerPacketUs,
                         benchPrevDemuxHead, nullptr, nullptr, 1.0);
          }

          if (controller.hasVideo() && benchCurValid) {
            uint64_t currentTotal = benchFramesPresentedTotal;
            if (currentTotal > benchLastSampledUploadCounter) {
              benchLastSampledUploadCounter = currentTotal;
              benchBucketFramesPresented++;
              const double upVal = controller.getVideoRenderTimeMs();
              benchBucketUploadMs.push_back(upVal);
              double ftMs = 0.0;
              bool hasFt = false;
              if (benchHasPrevFramePresent) {
                ftMs = std::chrono::duration<double, std::milli>(
                           presentEnd - benchPrevFramePresent)
                           .count();
                hasFt = (ftMs < 2000.0);
                if (hasFt)
                  benchBucketFtMs.push_back(ftMs);
              }
              benchPrevFramePresent = presentEnd;
              benchHasPrevFramePresent = true;
              float latestOffset[1] = {0.0f};
              if (controller.getPipelineMetrics().m_avClockOffsetMs.snapshot(
                      latestOffset, 1) > 0) {
                benchBucketAvMs.push_back(static_cast<double>(latestOffset[0]));
                if (inSteady)
                  benchAvDriftMs.push_back(
                      static_cast<double>(latestOffset[0]));
              }
              if (inSteady) {
                benchFramesPresentedSteady++;
                benchUploadTimesMs.push_back(upVal);
                if (hasFt)
                  benchFrameTimesMs.push_back(ftMs);
              }
            }
          }

          // Flush 1-second time-series bucket
          const double bucketSec =
              std::chrono::duration<double>(presentEnd - benchBucketStart)
                  .count();
          if (bucketSec >= 1.0) {
            const auto &pm = controller.getPipelineMetrics();
            const uint64_t dTot =
                pm.m_framesDroppedCount.load(std::memory_order_relaxed);
            const uint64_t dLate =
                pm.m_dropReasonLateDecode.load(std::memory_order_relaxed);
            const uint64_t dSup =
                pm.m_dropReasonRenderSupersede.load(std::memory_order_relaxed);
            const uint64_t dOvf =
                pm.m_dropReasonQueueOverflow.load(std::memory_order_relaxed);
            BenchSecondBucket b;
            b.tSec = static_cast<int>(std::llround(wallSinceOpenSec));
            b.steady = inSteady;
            b.fps = static_cast<double>(benchBucketFramesPresented) / bucketSec;
            b.dropsDelta = dTot - benchBucketPrevDropsTotal;
            b.decodedFps =
                static_cast<double>(benchBucketFramesPresented + b.dropsDelta) /
                bucketSec;
            b.dropsLate = dLate - benchBucketPrevDropsLate;
            b.dropsSupersede = dSup - benchBucketPrevDropsSupersede;
            b.dropsOverflow = dOvf - benchBucketPrevDropsOverflow;
            b.decodeP50Ms = computeBenchStats(benchBucketDecodeMs).median;
            b.convertP50Ms = computeBenchStats(benchBucketConvertMs).median;
            b.uploadP50Ms = computeBenchStats(benchBucketUploadMs).median;
            b.presentP50Ms = computeBenchStats(benchBucketPresentMs).median;
            const auto ftStats = computeBenchStats(benchBucketFtMs);
            b.ftP95Ms = ftStats.p95;
            b.ftP99Ms = ftStats.p99;
            b.pktQueue =
                pm.m_videoPacketQueueDepth.load(std::memory_order_relaxed);
            b.frameQueue =
                pm.m_decodedFrameQueueDepth.load(std::memory_order_relaxed);
            b.avDriftMs = computeBenchStats(benchBucketAvMs).median;
            b.bufferingEvents = benchBufferingEvents;
            benchTimeSeries1s.push_back(b);

            benchBucketStart = presentEnd;
            benchBucketFramesPresented = 0;
            benchBucketPrevDropsTotal = dTot;
            benchBucketPrevDropsLate = dLate;
            benchBucketPrevDropsSupersede = dSup;
            benchBucketPrevDropsOverflow = dOvf;
            benchBucketDecodeMs.clear();
            benchBucketConvertMs.clear();
            benchBucketUploadMs.clear();
            benchBucketPresentMs.clear();
            benchBucketFtMs.clear();
            benchBucketAvMs.clear();
          }

          if (benchSeekIndex < benchSeekTargets.size() && !benchSeekInFlight &&
              controller.getState() == PlayerState::PLAYING &&
              benchFirstFrameSeen) {
            const double minTrigger =
                0.6 + static_cast<double>(benchSeekIndex) * 0.9;
            if (wallSinceOpenSec >= minTrigger) {
              benchSeekStart = std::chrono::steady_clock::now();
              benchFramesAtSeekStart = benchFramesPresentedTotal;
              controller.seek(benchSeekTargets[benchSeekIndex]);
              benchSeekInFlight = true;
            }
          }
        }
        if (benchDurationSec > 0.0) {
          const double steadySoFar =
              benchWarmupStarted
                  ? std::chrono::duration<double>(presentEnd - benchSteadyStart)
                        .count()
                  : 0.0;
          const double hardMaxSec = benchWarmupSec + benchDurationSec + 20.0;
          if ((benchWarmupStarted && steadySoFar >= benchDurationSec) ||
              wallSinceOpenSec >= hardMaxSec) {
            quit = true;
          }
        }
        if (quitOnEof && controller.getState() == PlayerState::ENDED) {
          quit = true;
        }
      }

      // Sleep to avoid pegging CPU when minimized or if VSync is disabled.
      // If VSync is enabled, SDL_RenderPresent blocks and rate-limits
      // naturally, so we do not sleep to avoid missing refresh boundaries.
      int vsync = 0;
      SDL_GetRenderVSync(renderer, &vsync);
      if (!doRenderAndPresent) {
        if (!renderUnpacedMode) {
          if (controller.getState() == PlayerState::PAUSED) {
            SDL_Delay(10);
          } else {
            int idleMs = 2;
            DecodedFrame upcomingFrame;
            if (controller.getDecodedFrameQueue().peek(upcomingFrame)) {
              const double srcFpsIdle = controller.getVideoFrameRate();
              const double fiIdle =
                  (srcFpsIdle > 1.0) ? (1.0 / srcFpsIdle) : (1.0 / 60.0);
              const double leadIdle = (std::min)(0.0085, fiIdle * 0.52);
              const double remMs =
                  (upcomingFrame.pts -
                   (controller.getPlaybackClockForSync() + leadIdle)) *
                  1000.0;
              if (remMs > 3.0) {
                idleMs = (std::min)(6, static_cast<int>(remMs - 2.0));
              } else {
                idleMs = 1;
              }
            }
            SDL_Delay(static_cast<Uint32>(idleMs));
          }
        }
      } else if (windowMinimized || (vsync <= 0 && !renderUnpacedMode)) {
        SDL_Delay(5);
#ifdef __linux__
      } else if (vsync > 0 && !renderUnpacedMode && presentUs < 2000) {
        // Guard against non-blocking VSync drivers (e.g., offscreen/headless GL
        // or unthrottled Linux compositors) spinning at >1,000 presents/sec.
        SDL_Delay(5);
#endif
      }

    } catch (const std::exception &e) {
      std::cerr << "Error: unhandled exception in main loop: " << e.what()
                << std::endl;
    } catch (...) {
      std::cerr << "Error: unhandled non-standard exception in main loop"
                << std::endl;
    }
  }

  if (benchEnabled) {
    const auto benchExitTp = std::chrono::steady_clock::now();
    const double wallElapsedSec =
        std::chrono::duration<double>(benchExitTp - benchOpenStart).count();
    const double steadyElapsedSec =
        benchWarmupStarted
            ? std::chrono::duration<double>(benchExitTp - benchSteadyStart)
                  .count()
            : 0.0;
    const bool validMeasurement = benchOpenSucceeded && benchWarmupStarted &&
                                  (steadyElapsedSec >= 0.25) &&
                                  (benchFramesPresentedSteady > 0);
    const auto &pm = controller.getPipelineMetrics();
    auto steadyDelta = [&](const std::atomic<uint64_t> &ctr,
                           uint64_t warmupVal) -> uint64_t {
      const uint64_t cur = ctr.load(std::memory_order_relaxed);
      return (benchDropsCaptured && cur >= warmupVal) ? (cur - warmupVal) : cur;
    };
    const uint64_t totalDrops =
        pm.m_framesDroppedCount.load(std::memory_order_relaxed);
    const uint64_t steadyLate =
        steadyDelta(pm.m_dropReasonLateDecode, benchWarmupDropsLate);
    const uint64_t steadySupersede =
        steadyDelta(pm.m_dropReasonRenderSupersede, benchWarmupDropsSupersede);
    const uint64_t steadyOverflow =
        steadyDelta(pm.m_dropReasonQueueOverflow, benchWarmupDropsOverflow);
    const uint64_t steadyConvertFail =
        steadyDelta(pm.m_dropReasonConvertFail, benchWarmupDropsConvertFail);
    const uint64_t steadyStaleSeek =
        steadyDelta(pm.m_dropReasonStaleSeek, benchWarmupStaleSeek);
    const uint64_t steadyDiscardedCatchup =
        steadyDelta(pm.m_discardedCatchupCount, benchWarmupDiscardedCatchup);
    const uint64_t steadyDiscardedSeek =
        steadyDelta(pm.m_discardedSeekCount, benchWarmupDiscardedSeek);
    const uint64_t steadyDiscardedShutdown =
        steadyDelta(pm.m_discardedShutdownCount, benchWarmupDiscardedShutdown);
    const uint64_t steadyDecodedFrames =
        steadyDelta(pm.m_framesDecodedCount, benchWarmupDecoded);
    const uint64_t steadyPendingEnd =
        controller.getVideoFrameQueueSize() +
        ((currentFrame.frame && !currentFramePresented) ? 1ULL : 0ULL);
    const uint64_t steadyDrops =
        steadyLate + steadySupersede + steadyOverflow + steadyConvertFail;
    const int64_t accountingExpected =
        static_cast<int64_t>(steadyDecodedFrames + benchWarmupPending);
    const int64_t accountingAccounted = static_cast<int64_t>(
        benchFramesPresentedSteady + steadyDrops + steadyStaleSeek +
        steadyDiscardedCatchup + steadyDiscardedSeek + steadyDiscardedShutdown +
        steadyPendingEnd);
    const int64_t accountingDelta = accountingExpected - accountingAccounted;
    const double sourceFps = controller.getVideoFrameRate();
    const double steadyPresentedFps =
        validMeasurement ? (static_cast<double>(benchFramesPresentedSteady) /
                            steadyElapsedSec)
                         : 0.0;
    const double steadyDecodedFps =
        validMeasurement
            ? (static_cast<double>(steadyDecodedFrames) / steadyElapsedSec)
            : 0.0;
    const double expectedSteadyFrames =
        sourceFps > 0.0 ? sourceFps * steadyElapsedSec
                        : static_cast<double>(benchFramesPresentedSteady);
    const double dropPct =
        expectedSteadyFrames > 0.0
            ? (static_cast<double>(steadyDrops) /
               (static_cast<double>(benchFramesPresentedSteady) +
                static_cast<double>(steadyDrops))) *
                  100.0
            : 0.0;
    const ColorPipelineInfo ci = controller.getColorInfo();

    std::vector<double> seekSamplesMs = benchSeekLatenciesMs;
    if (seekSamplesMs.empty()) {
      float seekSnap[32];
      size_t seekSnapCount = pm.m_seekLatencyMs.snapshot(seekSnap, 32);
      for (size_t k = 0; k < seekSnapCount; ++k) {
        seekSamplesMs.push_back(static_cast<double>(seekSnap[k]));
      }
    }
    const double seekEndToEndMedian =
        seekSamplesMs.empty() ? -1.0 : computeBenchStats(seekSamplesMs).median;

    std::error_code ec;
    std::filesystem::path outFsPath(benchOutPath);
    if (outFsPath.has_parent_path()) {
      std::filesystem::create_directories(outFsPath.parent_path(), ec);
    }
    std::ofstream bf(benchOutPath);
    if (bf.is_open()) {
      bf << "{\n"
         << "  \"media_path\": \"" << jsonEscape(mediaPath) << "\",\n"
         << "  \"pipeline_mode\": \"" << jsonEscape(benchPipelineMode)
         << "\",\n"
         << "  \"open_succeeded\": " << (benchOpenSucceeded ? "true" : "false")
         << ",\n"
         << "  \"valid_measurement\": " << (validMeasurement ? "true" : "false")
         << ",\n"
         << "  \"force_software\": " << (forceSoftware ? "true" : "false")
         << ",\n"
         << "  \"requested_mode\": \""
         << (forceSoftware ? "software" : "default") << "\",\n"
         << "  \"requested_threads\": " << videoThreads << ",\n"
         << "  \"effective_threads\": "
         << controller.getVideoEffectiveThreadCount() << ",\n"
         << "  \"dav1d_max_frame_delay\": " << dav1dMaxFrameDelay << ",\n"
         << "  \"renderer_driver\": \"" << jsonEscape(benchRendererName)
         << "\",\n"
         << "  \"video_codec\": \""
         << jsonEscape(controller.getVideoCodecName()) << "\",\n"
         << "  \"video_decoder\": \""
         << jsonEscape(controller.getVideoDecoderName()) << "\",\n"
         << "  \"is_hardware\": "
         << (controller.isVideoHardware() ? "true" : "false") << ",\n"
         << "  \"zero_copy_rendering\": "
         << (benchUsedZeroCopy ? "true" : "false") << ",\n"
         << "  \"source_pixel_format\": \""
         << jsonEscape(controller.getVideoPixelFormat()) << "\",\n"
         << "  \"output_pixel_format\": \"" << jsonEscape(benchLastOutputPixFmt)
         << "\",\n"
         << "  \"audio_codec\": \""
         << jsonEscape(controller.getAudioCodecName()) << "\",\n"
         << "  \"video_width\": " << controller.getVideoWidth() << ",\n"
         << "  \"video_height\": " << controller.getVideoHeight() << ",\n"
         << "  \"playback_width\": " << controller.getPlaybackWidth() << ",\n"
         << "  \"playback_height\": " << controller.getPlaybackHeight() << ",\n"
         << "  \"window_width\": " << winWidth << ",\n"
         << "  \"window_height\": " << winHeight << ",\n"
         << "  \"hdr_type\": \"" << jsonEscape(ci.hdrType) << "\",\n"
         << "  \"tone_mapped\": " << (ci.toneMapped ? "true" : "false") << ",\n"
         << "  \"duration_s\": " << controller.getDuration() << ",\n"
         << "  \"wall_elapsed_s\": " << wallElapsedSec << ",\n"
         << "  \"warmup_s\": " << benchWarmupSec << ",\n"
         << "  \"steady_state_s\": " << steadyElapsedSec << ",\n"
         << "  \"startup_latency_ms\": " << benchStartupLatencyMs << ",\n"
         << "  \"startup_breakdown\": {\"open_and_init_ms\":" << benchOpenInitMs
         << ",\"first_frame_wait_ms\":"
         << ((benchStartupLatencyMs >= 0.0 && benchOpenInitMs >= 0.0)
                 ? (std::max)(0.0, benchStartupLatencyMs - benchOpenInitMs)
                 : -1.0)
         << "},\n"
         << "  \"source_fps\": " << sourceFps << ",\n"
         << "  \"presented_fps_steady\": "
         << (validMeasurement ? std::to_string(steadyPresentedFps) : "null")
         << ",\n"
         << "  \"decoded_fps_steady\": "
         << (validMeasurement ? std::to_string(steadyDecodedFps) : "null")
         << ",\n"
         << "  \"frames_presented_total\": " << benchFramesPresentedTotal
         << ",\n"
         << "  \"frames_presented_steady\": " << benchFramesPresentedSteady
         << ",\n"
         << "  \"frames_dropped_total\": " << totalDrops << ",\n"
         << "  \"frames_dropped_steady\": " << steadyDrops << ",\n"
         << "  \"dropped_frames_pct\": "
         << ((benchFramesPresentedSteady + steadyDrops) > 0 ? dropPct : 0.0)
         << ",\n"
         << "  \"drop_reasons\": {\"late_decode\":" << steadyLate
         << ",\"render_supersede\":" << steadySupersede
         << ",\"queue_overflow\":" << steadyOverflow
         << ",\"convert_fail\":" << steadyConvertFail
         << ",\"stale_seek\":" << steadyStaleSeek << "},\n"
         << "  \"frame_accounting\": {\"decoded\":" << steadyDecodedFrames
         << ",\"pending_start\":" << benchWarmupPending
         << ",\"presented\":" << benchFramesPresentedSteady
         << ",\"dropped_late_decode\":" << steadyLate
         << ",\"dropped_render_supersede\":" << steadySupersede
         << ",\"dropped_queue_overflow\":" << steadyOverflow
         << ",\"dropped_convert_fail\":" << steadyConvertFail
         << ",\"discarded_stale_seek\":" << steadyStaleSeek
         << ",\"discarded_catchup\":" << steadyDiscardedCatchup
         << ",\"discarded_seek\":" << steadyDiscardedSeek
         << ",\"discarded_shutdown\":" << steadyDiscardedShutdown
         << ",\"pending_end\":" << steadyPendingEnd
         << ",\"unaccounted_delta\":" << accountingDelta << "},\n"
         << "  \"loop_count\": " << controller.getLoopCount() << ",\n"
         << "  \"last_loop_latency_ms\": " << controller.getLastLoopLatencyMs()
         << ",\n"
         << "  \"buffering_events\": " << benchBufferingEvents << ",\n"
         << "  \"buffering_duration_ms\": " << benchBufferingDurationMs << ",\n"
         << "  \"seek_end_to_end_ms\": " << seekEndToEndMedian << ",\n"
         << "  \"audio_silence_injections\": "
         << controller.getAudioSilenceInjectionCount() << ",\n"
         << "  \"frame_time_ms\": "
         << formatStatsJson(computeBenchStats(benchFrameTimesMs)) << ",\n"
         << "  \"decode_submit_ms\": "
         << formatStatsJson(computeBenchStats(benchDecodeSubmitTimesMs))
         << ",\n"
         << "  \"decode_ms\": "
         << formatStatsJson(computeBenchStats(benchDecodeTimesMs)) << ",\n"
         << "  \"decode_dequeue_ms\": "
         << formatStatsJson(computeBenchStats(benchDecodeTimesMs)) << ",\n"
         << "  \"decode_is_async_dequeue\": "
         << ((!controller.isVideoHardware() &&
              controller.getVideoEffectiveThreadCount() != 1)
                 ? "true"
                 : "false")
         << ",\n"
         << "  \"queue_wait_ms\": "
         << formatStatsJson(computeBenchStats(benchQueueWaitTimesMs)) << ",\n"
         << "  \"convert_ms\": "
         << formatStatsJson(computeBenchStats(benchConvertTimesMs)) << ",\n"
         << "  \"upload_ms\": "
         << formatStatsJson(computeBenchStats(benchUploadTimesMs)) << ",\n"
#ifdef _WIN32
         <<
          [&]() -> std::string {
        auto up = d3d11Processor.getUploadProfile();
        std::ostringstream oss;
        oss << "  \"upload_breakdown\": {\"frames\":" << up.frames
            << ",\"map_ms\":" << up.mapMs << ",\"copy_ms\":" << up.copyMs
            << ",\"wait_ms\":" << up.waitMs << ",\"unmap_ms\":" << up.unmapMs
            << ",\"worker_ms\":" << up.workerMs << "},\n";
        return oss.str();
      }()
#endif
                       << "  \"present_ms\": "
                       << formatStatsJson(
                              computeBenchStats(benchPresentTimesMs))
                       << ",\n"
                       << "  \"demux_us\": "
                       << formatStatsJson(computeBenchStats(benchDemuxTimesUs))
                       << ",\n"
                       << "  \"av_drift_ms\": "
                       << formatStatsJson(computeBenchStats(benchAvDriftMs))
                       << ",\n"
                       << [&]() -> std::string {
        std::vector<double> absDrift(benchAvDriftMs.size());
        std::transform(benchAvDriftMs.begin(), benchAvDriftMs.end(),
                       absDrift.begin(),
                       [](double v) { return std::fabs(v); });
        return std::string("  \"abs_av_drift_ms\": ") +
               formatStatsJson(computeBenchStats(std::move(absDrift))) + ",\n";
      }() << "  \"seek_latency_ms\": "
          << formatStatsJson(computeBenchStats(seekSamplesMs)) << ",\n"
          << "  \"time_series_1s\": [";
      for (size_t bi = 0; bi < benchTimeSeries1s.size(); ++bi) {
        const auto &b = benchTimeSeries1s[bi];
        if (bi > 0)
          bf << ",";
        bf << "\n    {\"t_s\":" << b.tSec << ",\"phase\":\""
           << (b.steady ? "steady" : "warmup") << "\""
           << ",\"fps\":" << b.fps << ",\"decoded_fps\":" << b.decodedFps
           << ",\"drops\":" << b.dropsDelta << ",\"drops_late\":" << b.dropsLate
           << ",\"drops_supersede\":" << b.dropsSupersede
           << ",\"drops_overflow\":" << b.dropsOverflow
           << ",\"decode_p50_ms\":" << b.decodeP50Ms
           << ",\"convert_p50_ms\":" << b.convertP50Ms
           << ",\"upload_p50_ms\":" << b.uploadP50Ms
           << ",\"present_p50_ms\":" << b.presentP50Ms
           << ",\"ft_p95_ms\":" << b.ftP95Ms << ",\"ft_p99_ms\":" << b.ftP99Ms
           << ",\"pkt_q\":" << b.pktQueue << ",\"frame_q\":" << b.frameQueue
           << ",\"av_drift_ms\":" << b.avDriftMs
           << ",\"buffering_events\":" << b.bufferingEvents << "}";
      }
      bf << "\n  ]\n}\n";
    }
  }

  // 4. Cleanup resources on exit
  if (videoTexture && !videoTextureOwnedByProcessor) {
    SDL_DestroyTexture(videoTexture);
  }
  videoTexture = nullptr;
  if (currentFrame.frame) {
    av_frame_free(&currentFrame.frame);
  }
  controller.stop();
#ifdef _WIN32
  d3d11Processor.shutdown();
#endif
#ifdef __linux__
  vaapiProcessor.shutdown();
#endif

  ImGui_ImplSDLRenderer3_Shutdown();
  ImGui_ImplSDL3_Shutdown();
  ImGui::DestroyContext();

#ifdef _WIN32
  SetThreadExecutionState(ES_CONTINUOUS);
#endif
  SDL_EnableScreenSaver();
  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();

  std::cout << "Application closed successfully" << std::endl;
  return 0;
}
