#define SDL_MAIN_HANDLED
#include "core/LocalPathGuard.hpp"
#include "player/PlayerController.hpp"
#include "playlist/MediaFileFilter.hpp"
#include "ui/PlayerUI.hpp"
#include "video/ColorAdjust.hpp"
#include "video/FrameExporter.hpp"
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
#include <nfd.hpp>
#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstring>
#include <filesystem>

#ifdef _WIN32
#include <windows.h>
#endif

static void toggleFullscreen(SDL_Window *window) {
  if (!window)
    return;
  bool isFullscreen =
      (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
  SDL_SetWindowFullscreen(window, !isFullscreen);
}


#ifndef _WIN32
static std::atomic<bool> g_signalQuit{false};
static void signalHandler(int sig) {
  (void)sig;
  g_signalQuit.store(true);
}
static bool isSignalQuitRequested() {
  return g_signalQuit.load();
}
#else
static bool isSignalQuitRequested() {
  return false;
}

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
      constexpr DWORD kSearchAppAndSystem = 0x00000200u | 0x00000800u; // LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32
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
  nfdfilteritem_t filterItem[1] = {
      {"Subtitle Files", "srt,vtt,ass,ssa,sub"}};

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
  if (frame->format == AV_PIX_FMT_RGB24) {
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
  std::string mediaPath = "";
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--metrics") {
      metricsEnabled = true;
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

#ifdef _WIN32
  if (!mediaPath.empty() && !naikav::core::isNetworkOrRemotePath(mediaPath)) {
    std::error_code ec;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, mediaPath.c_str(), -1, nullptr, 0);
    if (wlen > 0) {
      std::wstring wmedia(static_cast<size_t>(wlen - 1), L'\0');
      MultiByteToWideChar(CP_UTF8, 0, mediaPath.c_str(), -1, &wmedia[0], wlen);
      std::filesystem::path absMedia = std::filesystem::absolute(std::filesystem::path(wmedia), ec);
      if (!ec && !absMedia.empty()) {
        std::wstring wabs = absMedia.wstring();
        int u8len = WideCharToMultiByte(CP_UTF8, 0, wabs.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (u8len > 0) {
          std::string u8abs(static_cast<size_t>(u8len - 1), '\0');
          WideCharToMultiByte(CP_UTF8, 0, wabs.c_str(), -1, &u8abs[0], u8len, nullptr, nullptr);
          mediaPath = std::move(u8abs);
        }
      }
    }
  }

  // When running as an installed Windows build (detected via installed.flag next
  // to the executable or living under Program Files), store writable user state
  // (player_settings.txt, playlist.m3u8, imgui.ini, screenshots/) in
  // %APPDATA%\NaikAVPlayer so non-admin users can persist settings cleanly.
  if (const char *basePath = SDL_GetBasePath()) {
    std::string baseDir(basePath);
    std::string flagPath = baseDir + "installed.flag";
    std::error_code ec;
    bool isInstalled = std::filesystem::exists(flagPath, ec);
    if (!isInstalled) {
      std::string lowerBase = baseDir;
      std::transform(lowerBase.begin(), lowerBase.end(), lowerBase.begin(),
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
  int winWidth = 1024;
  int winHeight = 576;
  SDL_Window *window =
      SDL_CreateWindow("NaikAVPlayer", winWidth, winHeight,
                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);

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

  // Apply CLI flags and open initial media if supplied above.
  if (metricsEnabled) {
    controller.getPipelineMetrics().setProfilingEnabled(true);
    playerUI.setDiagnosticsVisible(true);
  }

  if (!mediaPath.empty()) {
    if (controller.openFile(mediaPath)) {
      controller.play();
    } else {
      // Never fail silently: the welcome screen staying up with no
      // explanation is indistinguishable from the player being broken,
      // and the stderr message behind this is invisible in the MSVC
      // build, which has no console attached.
      playerUI.showToast("Could not open file: " + controller.getLastOpenError(),
                         true, 8.0);
    }
  }

  // Video texture parameters
  SDL_Texture *videoTexture = nullptr;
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

  std::cout << "Application loop started. Press Space to pause, Left/Right "
               "arrow keys to seek 10s."
            << std::endl;

  // cppcheck-suppress knownConditionTrueFalse
  // isSignalQuitRequested() is a hardcoded `return false` stub on Windows
  // (only POSIX gets real signal-handling via g_signalQuit) -- always-true
  // here is intentional cross-platform behavior, not a bug.
  while (!quit && !isSignalQuitRequested()) {
    double currentSecs = SDL_GetTicks() / 1000.0;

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
      } else if (event.type == SDL_EVENT_WINDOW_RESIZED) {
        winWidth = event.window.data1;
        winHeight = event.window.data2;
      } else if (event.type == SDL_EVENT_WINDOW_MINIMIZED) {
        windowMinimized = true;
      } else if (event.type == SDL_EVENT_WINDOW_RESTORED) {
        windowMinimized = false;
      } else if (event.type == SDL_EVENT_DROP_FILE) {
        // Drag & Drop media file loading -- see droppedPaths batching above.
        std::cout << "Dropped file detected: " << event.drop.data << std::endl;
        droppedPaths.emplace_back(event.drop.data);
      } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && !io.WantCaptureMouse) {
        // Double-click on video canvas toggles fullscreen
        if (event.button.button == SDL_BUTTON_LEFT && event.button.clicks == 2) {
          toggleFullscreen(window);
        }
      } else if (event.type == SDL_EVENT_MOUSE_WHEEL && !io.WantCaptureMouse) {
        // Mouse wheel adjusts volume
        float wheelDelta = event.wheel.y * 5.0f;
        if (wheelDelta != 0.0f) {
          playerUI.adjustVolume(wheelDelta);
        }
      } else if (event.type == SDL_EVENT_KEY_DOWN && !io.WantCaptureKeyboard) {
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
          if (currentFrame.frame && currentFrame.frame->data[0]) {
            auto res = FrameExporter::saveFrameAsPng(
                currentFrame.frame, controller.getFilename(),
                controller.getCurrentTime());
            if (res.success) {
              playerUI.showToast("Screenshot saved: " + res.filepath, false, 3.5);
            } else {
              playerUI.showToast("Screenshot failed: " + res.errorMessage, true, 3.5);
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
        playerUI.showToast("Could not open file: " + controller.getLastOpenError(),
                           true, 8.0);
      }
    } else if (droppedPaths.size() > 1) {
      size_t firstNewIndex = controller.getPlaylist().size();
      controller.getPlaylist().addMany(droppedPaths);
      controller.persistPlaylistState();
      controller.playlistPlayIndex(static_cast<int>(firstNewIndex));
    }

    // Auto-hide mouse cursor after 2.5s of inactivity when not interacting with ImGui
    if (!isCursorHidden && !io.WantCaptureMouse && (currentSecs - lastMouseActivityTime > 2.5)) {
      SDL_HideCursor();
      isCursorHidden = true;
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
    if (controller.hasVideo()) {
      if (controller.hasSeeked()) {
        if (currentFrame.frame) {
          av_frame_free(&currentFrame.frame);
        }
        controller.clearSeeked();
      }

      double timeNow = controller.getCurrentTime();
      // During a seek catch-up only the target frame is delivered;
      // present it as soon as it arrives instead of pacing it against
      // the playback clock.
      bool seekCatchup = controller.isCatchingUp();

      DecodedFrame targetFrame;
      bool hasTarget = false;

      while (true) {
        DecodedFrame nextFrame;
        if (!controller.getDecodedFrameQueue().peek(nextFrame)) {
          break; // Queue is empty
        }

        // Present the frame when its PTS is <= current playback time.
        // Exception: if we don't have any frame displayed yet and we are paused
        // (OPENED/PAUSED), we allow popping the first frame even if its PTS is
        // slightly in the future to show a first frame.
        if (nextFrame.pts > timeNow && !seekCatchup) {
          if (!currentFrame.frame && !hasTarget) {
            // Allow popping the first frame whenever no frame is currently displayed (e.g. after seek or loop)
          } else {
            break;
          }
        }

        DecodedFrame poppedFrame;
        if (controller.getDecodedFrameQueue().pop(poppedFrame)) {
          if (hasTarget && targetFrame.frame) {
            av_frame_free(&targetFrame.frame);
            controller.getPipelineMetrics().m_framesDroppedCount.fetch_add(1, std::memory_order_relaxed);
          }
          targetFrame = poppedFrame;
          hasTarget = true;
        }
      }

      bool shouldUpdateTexture = false;
      if (hasTarget) {
        if (currentFrame.frame) {
          av_frame_free(&currentFrame.frame);
        }
        currentFrame = targetFrame;
        shouldUpdateTexture = true;
      }

      if (currentFrame.frame && currentFrame.frame->data[0]) {
        SDL_PixelFormat targetFormat = SDL_PIXELFORMAT_IYUV;
        if (currentFrame.frame->format == AV_PIX_FMT_NV12) {
          targetFormat = SDL_PIXELFORMAT_NV12;
        } else if (currentFrame.frame->format == AV_PIX_FMT_NV21) {
          targetFormat = SDL_PIXELFORMAT_NV21;
        } else if (currentFrame.frame->format == AV_PIX_FMT_RGB24) {
          // Tone mapped HDR: the decoder hands over packed RGB rather
          // than YUV, so the frame skips the GPU's YUV conversion
          // entirely instead of being packed back into YUV first.
          targetFormat = SDL_PIXELFORMAT_RGB24;
        }

        SDL_Colorspace colorspace = getSDLColorspace(currentFrame.frame);

        // Re-create video display texture if dimensions, pixel format, or
        // colorspace changed
        if (!videoTexture || texWidth != currentFrame.width ||
            texHeight != currentFrame.height || texFormat != targetFormat ||
            texColorspace != colorspace) {
          if (videoTexture) {
            SDL_DestroyTexture(videoTexture);
          }
          texWidth = currentFrame.width;
          texHeight = currentFrame.height;
          texFormat = targetFormat;
          texColorspace = colorspace;

          SDL_PropertiesID props = SDL_CreateProperties();
          SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER,
                                texFormat);
          SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER,
                                SDL_TEXTUREACCESS_STREAMING);
          SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER,
                                texWidth);
          SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER,
                                texHeight);
          SDL_SetNumberProperty(
              props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, texColorspace);
          videoTexture = SDL_CreateTextureWithProperties(renderer, props);
          SDL_DestroyProperties(props);

          if (videoTexture) {
            SDL_SetTextureScaleMode(videoTexture, SDL_SCALEMODE_LINEAR);
          }
        }

        if (shouldUpdateTexture) {
          if (controller.getPipelineMetrics().m_profilingEnabled.load(std::memory_order_relaxed)) {
            float offsetMs = static_cast<float>((currentFrame.pts - timeNow) * 1000.0);
            controller.getPipelineMetrics().m_avClockOffsetMs.record(offsetMs);
          }
          // Frame pacing: time elapsed since the last texture update
          static auto lastFrameTime = std::chrono::steady_clock::now();
          auto now = std::chrono::steady_clock::now();
          if (controller.getState() == PlayerState::PLAYING) {
            uint64_t pacingUs = std::chrono::duration_cast<std::chrono::microseconds>(now - lastFrameTime).count();
            // cap pacing to a reasonable value (e.g. 1 second) to prevent huge values after pausing/seeking
            if (pacingUs < 1000000) {
              controller.setFramePacingUs(pacingUs);
            }
          }
          lastFrameTime = now;

          auto renderStart = std::chrono::steady_clock::now();
          // Copy raw plane segments directly to GPU-mapped texture memory
          if (texFormat == SDL_PIXELFORMAT_RGB24) {
            SDL_UpdateTexture(videoTexture, nullptr,
                              currentFrame.frame->data[0],
                              currentFrame.frame->linesize[0]);
          } else if (texFormat == SDL_PIXELFORMAT_NV12 ||
                     texFormat == SDL_PIXELFORMAT_NV21) {
            SDL_UpdateNVTexture(
                videoTexture, nullptr, currentFrame.frame->data[0],
                currentFrame.frame->linesize[0], currentFrame.frame->data[1],
                currentFrame.frame->linesize[1]);
          } else {
            SDL_UpdateYUVTexture(
                videoTexture, nullptr, currentFrame.frame->data[0],
                currentFrame.frame->linesize[0], currentFrame.frame->data[1],
                currentFrame.frame->linesize[1], currentFrame.frame->data[2],
                currentFrame.frame->linesize[2]);
          }
          auto renderEnd = std::chrono::steady_clock::now();
          uint64_t renderUs = std::chrono::duration_cast<std::chrono::microseconds>(renderEnd - renderStart).count();
          controller.setVideoRenderTimeUs(renderUs);
          if (controller.getPipelineMetrics().m_profilingEnabled.load(std::memory_order_relaxed)) {
            controller.getPipelineMetrics().m_uploadTimeUs.record(static_cast<float>(renderUs));
          }

          playerUI.registerVideoFrameRendered(currentSecs);
        }
      }
    } else {
      // Cleanup video texture and frame if player is stopped/uninitialized
      if (videoTexture) {
        SDL_DestroyTexture(videoTexture);
        videoTexture = nullptr;
        texWidth = 0;
        texHeight = 0;
        texFormat = SDL_PIXELFORMAT_UNKNOWN;
        texColorspace = SDL_COLORSPACE_UNKNOWN;
      }
      if (currentFrame.frame) {
        av_frame_free(&currentFrame.frame);
      }
    }

    // Tell the decoder how big the picture is actually being drawn, so an
    // HDR source is not tone mapped at a resolution this window cannot
    // show. The renderer's output size, not winWidth/winHeight: those are
    // in window points, and on a HiDPI display the backbuffer is larger.
    // Cheap and lock-free, so it just runs every frame rather than being
    // hung off resize events -- which would also miss display-scale
    // changes and the initial size.
    {
      int outW = 0;
      int outH = 0;
      if (SDL_GetCurrentRenderOutputSize(renderer, &outW, &outH)) {
        controller.setDisplaySize(outW, outH);
      }
    }

    // 3. Rendering Pipeline
    SDL_SetRenderDrawColor(renderer, 15, 15, 17, 255); // Dark grey background
    SDL_RenderClear(renderer);

    // A. Draw Centered Letterboxed Video Frame
    if (videoTexture) {
      // Apply GPU color modulation (white balance: temperature & tint)
      // when eligible and not already folded into CPU software conversion or HDR tone mapping
      const auto colorSettings = controller.getColorAdjustSettings();
      const auto colorInfo = controller.getColorInfo();
      if (!colorInfo.toneMapped && colorSettings.isGpuModulationEligible()) {
        float rMod = 1.0f, gMod = 1.0f, bMod = 1.0f;
        naikav::video::getGpuColorModulation(colorSettings, rMod, gMod, bMod);
        SDL_SetTextureColorModFloat(videoTexture, rMod, gMod, bMod);
      } else {
        SDL_SetTextureColorModFloat(videoTexture, 1.0f, 1.0f, 1.0f);
      }

      SDL_FRect dstRect;
      float windowAspect = static_cast<float>(winWidth) / winHeight;
      float videoAspect = static_cast<float>(texWidth) / texHeight;

      if (windowAspect > videoAspect) {
        // Window is wider than video -> pillarbox (draw side bars)
        dstRect.h = static_cast<float>(winHeight);
        dstRect.w = winHeight * videoAspect;
        dstRect.x = static_cast<float>(winWidth - dstRect.w) / 2.0f;
        dstRect.y = 0.0f;
      } else {
        // Window is taller than video -> letterbox (draw top/bottom bars)
        dstRect.w = static_cast<float>(winWidth);
        dstRect.h = winWidth / videoAspect;
        dstRect.x = 0.0f;
        dstRect.y = static_cast<float>(winHeight - dstRect.h) / 2.0f;
      }
      SDL_RenderTexture(renderer, videoTexture, nullptr, &dstRect);
    }

    // B. Render Dear ImGui UI Overlay
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();

    playerUI.draw(winWidth, winHeight, currentSecs);

    ImGui::Render();
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);

    // Display frame. Skipped while minimized: Windows throttles/blocks
    // vsync Present() on an occluded swapchain, and letting that block
    // this thread is what causes the slowdown/freeze while minimized
    // and the multi-second catch-up after restoring (see comment above
    // windowMinimized's declaration).
    auto presentStart = std::chrono::steady_clock::now();
    if (!windowMinimized) {
      SDL_RenderPresent(renderer);
    }
    auto presentEnd = std::chrono::steady_clock::now();
    uint64_t presentUs = std::chrono::duration_cast<std::chrono::microseconds>(presentEnd - presentStart).count();
    controller.setPresentTimeUs(presentUs);

    // Sleep to avoid pegging CPU when minimized or if VSync is disabled.
    // If VSync is enabled, SDL_RenderPresent blocks and rate-limits naturally,
    // so we do not sleep to avoid missing refresh boundaries.
    int vsync = 0;
    SDL_GetRenderVSync(renderer, &vsync);
    if (windowMinimized || vsync <= 0) {
      SDL_Delay(5);
    }

    } catch (const std::exception& e) {
      std::cerr << "Error: unhandled exception in main loop: " << e.what()
                << std::endl;
    } catch (...) {
      std::cerr << "Error: unhandled non-standard exception in main loop"
                << std::endl;
    }
  }

  // 4. Cleanup resources on exit
  if (videoTexture) {
    SDL_DestroyTexture(videoTexture);
  }
  if (currentFrame.frame) {
    av_frame_free(&currentFrame.frame);
  }
  controller.stop();

  ImGui_ImplSDLRenderer3_Shutdown();
  ImGui_ImplSDL3_Shutdown();
  ImGui::DestroyContext();

  SDL_DestroyRenderer(renderer);
  SDL_DestroyWindow(window);
  SDL_Quit();

  std::cout << "Application closed successfully" << std::endl;
  return 0;
}
