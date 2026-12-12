#include "ui/PlayerUI.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <imgui.h>
#include <SDL3/SDL_filesystem.h>
#include <iostream>

PlayerUI::PlayerUI(PlayerController &controller)
    : m_controller(controller), m_uiVolume(5.0f), m_isMuted(false),
      m_seekDragActive(false), m_seekDragValue(0.0f), m_savedVolume(5.0f),
      m_showDiagnostics(false), m_lastMouseMoveTime(0.0),
      m_controlsVisible(true), m_showLoadFileDialog(false), m_mainFont(nullptr),
      m_titleFont(nullptr), m_hudFont(nullptr), m_videoFPS(0.0) {
  m_filePathBuffer[0] = '\0';
}

PlayerUI::~PlayerUI() {}

void PlayerUI::init() {
  ImGuiIO &io = ImGui::GetIO();

  // Candidate paths to search for the bundled Noto Sans open-source fonts
  std::vector<std::string> regularPaths;
  std::vector<std::string> boldPaths;
  if (const char *basePath = SDL_GetBasePath()) {
    regularPaths.emplace_back(std::string(basePath) + "assets/fonts/NotoSans-Regular.ttf");
    boldPaths.emplace_back(std::string(basePath) + "assets/fonts/NotoSans-Bold.ttf");
  }
  regularPaths.emplace_back("assets/fonts/NotoSans-Regular.ttf");
  regularPaths.emplace_back("../assets/fonts/NotoSans-Regular.ttf");
  regularPaths.emplace_back("../../assets/fonts/NotoSans-Regular.ttf");
  regularPaths.emplace_back("./NotoSans-Regular.ttf");
#ifdef __linux__
  regularPaths.emplace_back("/usr/local/share/NaikAVPlayer/fonts/NotoSans-Regular.ttf");
  regularPaths.emplace_back("/usr/share/NaikAVPlayer/fonts/NotoSans-Regular.ttf");
#endif

  boldPaths.emplace_back("assets/fonts/NotoSans-Bold.ttf");
  boldPaths.emplace_back("../assets/fonts/NotoSans-Bold.ttf");
  boldPaths.emplace_back("../../assets/fonts/NotoSans-Bold.ttf");
  boldPaths.emplace_back("./NotoSans-Bold.ttf");
#ifdef __linux__
  boldPaths.emplace_back("/usr/local/share/NaikAVPlayer/fonts/NotoSans-Bold.ttf");
  boldPaths.emplace_back("/usr/share/NaikAVPlayer/fonts/NotoSans-Bold.ttf");
#endif

  std::string foundRegularPath = "";
  auto regularIt =
      std::find_if(regularPaths.begin(), regularPaths.end(),
                   [](const std::string &path) {
                     if (FILE *f = std::fopen(path.c_str(), "rb")) {
                       std::fclose(f);
                       return true;
                     }
                     return false;
                   });
  if (regularIt != regularPaths.end()) {
    foundRegularPath = *regularIt;
  }

  std::string foundBoldPath = "";
  auto boldIt = std::find_if(boldPaths.begin(), boldPaths.end(),
                             [](const std::string &path) {
                               if (FILE *f = std::fopen(path.c_str(), "rb")) {
                                 std::fclose(f);
                                 return true;
                               }
                               return false;
                             });
  if (boldIt != boldPaths.end()) {
    foundBoldPath = *boldIt;
  }

  // Setup font config for maximum sharpness and subpixel alignment
  ImFontConfig fontConfig;
  fontConfig.OversampleH = 3;
  fontConfig.OversampleV = 3;
  fontConfig.PixelSnapH =
      true; // Align characters to pixel boundaries for sharp rendering

  // Load Noto Sans Regular if found, which is SIL Open Font licensed
  if (!foundRegularPath.empty()) {
    m_mainFont = io.Fonts->AddFontFromFileTTF(foundRegularPath.c_str(), 20.0f,
                                              &fontConfig);
    m_hudFont = io.Fonts->AddFontFromFileTTF(foundRegularPath.c_str(), 16.0f,
                                             &fontConfig);
  }

  // Load Noto Sans Bold if found, otherwise fall back to regular
  if (!foundBoldPath.empty()) {
    m_titleFont =
        io.Fonts->AddFontFromFileTTF(foundBoldPath.c_str(), 28.0f, &fontConfig);
    m_subtitleFont =
        io.Fonts->AddFontFromFileTTF(foundBoldPath.c_str(), 36.0f, &fontConfig);
  } else if (!foundRegularPath.empty()) {
    m_titleFont = io.Fonts->AddFontFromFileTTF(foundRegularPath.c_str(), 28.0f,
                                               &fontConfig);
    m_subtitleFont = io.Fonts->AddFontFromFileTTF(foundRegularPath.c_str(), 36.0f,
                                                  &fontConfig);
  }

  applyTheme();
}

void PlayerUI::openMediaFileDialog() {
  if (m_controller.getState() == PlayerState::PLAYING) {
    m_controller.pause();
  }

  if (m_fileDialogCallback) {
    std::string path = m_fileDialogCallback();
    if (!path.empty()) {
      if (m_controller.openFile(path)) {
        m_controller.play();
      } else {
        showToast("Could not open file: " + m_controller.getLastOpenError(),
                  true, 8.0);
      }
    }
  } else {
    m_showLoadFileDialog = true;
  }
}

std::string PlayerUI::formatTime(double seconds) {
  int s = static_cast<int>(seconds);
  int h = s / 3600;
  int m = (s % 3600) / 60;
  int sec = s % 60;
  char buf[64];
  if (h > 0) {
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, m, sec);
  } else {
    std::snprintf(buf, sizeof(buf), "%02d:%02d", m, sec);
  }
  return std::string(buf);
}

void PlayerUI::notifyMouseActivity(double currentSystemTime) {
  m_lastMouseMoveTime = currentSystemTime;
  m_controlsVisible = true;
}

void PlayerUI::registerVideoFrameRendered(double currentSystemTime) {
  m_videoFrameTimes.push_back(currentSystemTime);
}

void PlayerUI::draw(int windowWidth, int windowHeight,
                    double currentSystemTime) {
  // Update video FPS calculation
  while (!m_videoFrameTimes.empty() &&
         currentSystemTime - m_videoFrameTimes.front() > 1.0) {
    m_videoFrameTimes.pop_front();
  }
  if (m_videoFrameTimes.size() > 1) {
    m_videoFPS = (m_videoFrameTimes.size() - 1) /
                 (m_videoFrameTimes.back() - m_videoFrameTimes.front());
  } else {
    m_videoFPS = 0.0;
  }

  PlayerState state = m_controller.getState();
  bool isPlaying = (state == PlayerState::PLAYING);
  bool imguiWantsMouse = ImGui::GetIO().WantCaptureMouse;

  // Add clock offset samples at 10 Hz (every 100ms)
  if (m_showDiagnostics && state == PlayerState::PLAYING &&
      !m_controller.isSeeking() && !m_controller.isCatchingUp()) {
    static double lastSampleTime = 0.0;
    if (currentSystemTime - lastSampleTime >= 0.1) {
      lastSampleTime = currentSystemTime;

      double masterClock = m_controller.getCurrentTime();
      float audioOffset = 0.0f;
      float videoOffset = 0.0f;

      if (m_controller.hasAudio()) {
        audioOffset = static_cast<float>((m_controller.getAudioClock() - masterClock) * 1000.0);
      }
      if (m_controller.hasVideo()) {
        videoOffset = static_cast<float>((m_controller.getVideoClock() - masterClock) * 1000.0);
      }

      ClockOffsetSample sample = {currentSystemTime, audioOffset, videoOffset};
      m_offsetHistory.push_back(sample);

      // Keep last 20 seconds of history (200 samples at 10 Hz)
      while (m_offsetHistory.size() > 200) {
        m_offsetHistory.pop_front();
      }
    }
  }

  // Keep controls visible if playback is paused or user is interacting with the
  // GUI
  if (!isPlaying || imguiWantsMouse || m_showLoadFileDialog) {
    m_controlsVisible = true;
  } else {
    // Hide controls after 2.5 seconds of mouse inactivity
    if (currentSystemTime - m_lastMouseMoveTime > 2.5) {
      m_controlsVisible = false;
    }
  }

  // Apply main font if loaded
  if (m_mainFont)
    ImGui::PushFont(m_mainFont);

  // 1. Welcome / Instruction Screen (empty state)
  if (state == PlayerState::UNINITIALIZED) {
    drawWelcomeHUD(windowWidth, windowHeight);
  }

  // 1b. Real-time Audio Visualizer (automatically shown for audio-only media)
  if (state != PlayerState::UNINITIALIZED && m_controller.hasAudio() && !m_controller.hasVideo()) {
    drawAudioVisualizer(windowWidth, windowHeight, currentSystemTime);
  }

  // 1c. On-screen Subtitle Overlay (rendered directly above video frame)
  if (state != PlayerState::UNINITIALIZED && m_controller.hasVideo()) {
    drawSubtitleOverlay(windowWidth, windowHeight, currentSystemTime);
  }

  // 2. Top Title Bar HUD
  if (state != PlayerState::UNINITIALIZED && m_controlsVisible) {
    drawTitleBar(windowWidth, windowHeight);
  }

  // 3. Diagnostics Info HUD
  if (state != PlayerState::UNINITIALIZED && m_showDiagnostics) {
    drawDiagnosticsHUD(windowWidth, windowHeight);
  }

  // 3b. Audio Processing Panel (EQ/compressor/limiter/crossover/loudness)
  if (state != PlayerState::UNINITIALIZED && m_showAudioSettings) {
    drawAudioSettingsPanel(windowWidth, windowHeight);
  }

  // 3c. Playlist Panel -- unlike the panels above, available even before a
  // file is opened, since it's how a playlist gets built/started in the
  // first place.
  if (m_showPlaylistPanel) {
    drawPlaylistPanel(windowWidth, windowHeight);
  }

  // 3d. HDR -> SDR Tone Mapping Panel
  if (state != PlayerState::UNINITIALIZED && m_showHdrPanel) {
    drawHdrPanel(windowWidth, windowHeight);
  }

  // 3e. Picture / Colour Adjustment Panel
  if (state != PlayerState::UNINITIALIZED && m_showColorPanel) {
    drawColorPanel(windowWidth, windowHeight);
  }

  // 4. Bottom Controls Bar Dock
  if (state != PlayerState::UNINITIALIZED && m_controlsVisible) {
    drawControlsBar(windowWidth, windowHeight);
  }

  // 4b. On-screen Toast Notification Banner (for screenshots, mute, etc.)
  drawToastNotification(windowWidth, windowHeight, currentSystemTime);

  if (m_mainFont)
    ImGui::PopFont();

  // 5. File selection modal popup (always accessible)
  if (m_showLoadFileDialog) {
    ImGui::OpenPopup("Load File Modal");
  }

  if (ImGui::BeginPopupModal("Load File Modal", &m_showLoadFileDialog,
                             ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::Text("Enter the path to the media file:");
    ImGui::Spacing();

    ImGui::InputText("File Path", m_filePathBuffer, sizeof(m_filePathBuffer));
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (ImGui::Button("Load & Play", ImVec2(120, 0))) {
      if (m_controller.openFile(m_filePathBuffer)) {
        m_controller.play();
        m_showLoadFileDialog = false;
      } else {
        m_loadErrorReason = m_controller.getLastOpenError();
        ImGui::OpenPopup("Load Error");
      }
    }

    ImGui::SameLine();
    if (ImGui::Button("Cancel", ImVec2(120, 0))) {
      m_showLoadFileDialog = false;
    }

    // Mini warning nested popup on load failures
    if (ImGui::BeginPopup("Load Error")) {
      ImGui::TextColored(ImVec4(1.0f, 0.2f, 0.2f, 1.0f),
                         "Failed to load file!");
      if (!m_loadErrorReason.empty()) {
        // The reason FFmpeg gave, which is usually the whole answer --
        // "moov atom not found" means a truncated download, not a bad path.
        ImGui::TextWrapped("%s", m_loadErrorReason.c_str());
      }
      ImGui::Text("Please verify the file path is correct.");
      if (ImGui::Button("Close")) {
        ImGui::CloseCurrentPopup();
      }
      ImGui::EndPopup();
    }

    ImGui::EndPopup();
  }
}

bool PlayerUI::drawIconButton(const char *str_id, IconType icon, ImVec2 size) {
  ImGui::PushID(str_id);
  bool clicked = ImGui::Button("##btn", size);

  ImVec2 minPos = ImGui::GetItemRectMin();
  ImVec2 maxPos = ImGui::GetItemRectMax();
  ImVec2 center =
      ImVec2((minPos.x + maxPos.x) * 0.5f, (minPos.y + maxPos.y) * 0.5f);

  ImU32 color;
  if (ImGui::IsItemActive()) {
    color = ImGui::GetColorU32(ImGuiCol_ButtonActive);
  } else if (ImGui::IsItemHovered()) {
    color = ImGui::GetColorU32(
        ImVec4(0.00f, 0.83f, 0.88f, 1.00f)); // Neon cyan hover glow
  } else {
    color = ImGui::GetColorU32(ImGuiCol_Text);
  }

  ImDrawList *drawList = ImGui::GetWindowDrawList();
  float padding = 6.0f;
  float w = (maxPos.x - minPos.x) - padding * 2.0f;
  float h = (maxPos.y - minPos.y) - padding * 2.0f;
  float sz = std::min(w, h);

  switch (icon) {
  case IconType::Play: {
    float r = sz * 0.5f;
    ImVec2 p1(center.x - r * 0.35f, center.y - r * 0.6f);
    ImVec2 p2(center.x - r * 0.35f, center.y + r * 0.6f);
    ImVec2 p3(center.x + r * 0.55f, center.y);
    drawList->AddTriangleFilled(p1, p2, p3, color);
    break;
  }
  case IconType::Pause: {
    float r = sz * 0.5f;
    float barW = r * 0.3f;
    float barH = r * 1.1f;
    float gap = r * 0.35f;
    ImVec2 p1_min(center.x - gap * 0.5f - barW, center.y - barH * 0.5f);
    ImVec2 p1_max(center.x - gap * 0.5f, center.y + barH * 0.5f);
    ImVec2 p2_min(center.x + gap * 0.5f, center.y - barH * 0.5f);
    ImVec2 p2_max(center.x + gap * 0.5f + barW, center.y + barH * 0.5f);
    drawList->AddRectFilled(p1_min, p1_max, color, 1.5f);
    drawList->AddRectFilled(p2_min, p2_max, color, 1.5f);
    break;
  }
  case IconType::Stop: {
    float r = sz * 0.5f;
    float stopSz = r * 0.9f;
    ImVec2 p_min(center.x - stopSz * 0.5f, center.y - stopSz * 0.5f);
    ImVec2 p_max(center.x + stopSz * 0.5f, center.y + stopSz * 0.5f);
    drawList->AddRectFilled(p_min, p_max, color, 1.5f);
    break;
  }
  case IconType::SeekBackward: {
    float r = sz * 0.5f;
    ImVec2 p1(center.x - r * 0.8f, center.y);
    ImVec2 p2(center.x - r * 0.1f, center.y - r * 0.5f);
    ImVec2 p3(center.x - r * 0.1f, center.y + r * 0.5f);
    ImVec2 p4(center.x - r * 0.1f, center.y);
    ImVec2 p5(center.x + r * 0.6f, center.y - r * 0.5f);
    ImVec2 p6(center.x + r * 0.6f, center.y + r * 0.5f);
    drawList->AddTriangleFilled(p1, p2, p3, color);
    drawList->AddTriangleFilled(p4, p5, p6, color);
    break;
  }
  case IconType::SeekForward: {
    float r = sz * 0.5f;
    ImVec2 p1(center.x - r * 0.6f, center.y - r * 0.5f);
    ImVec2 p2(center.x - r * 0.6f, center.y + r * 0.5f);
    ImVec2 p3(center.x + r * 0.1f, center.y);
    ImVec2 p4(center.x - r * 0.1f, center.y - r * 0.5f);
    ImVec2 p5(center.x - r * 0.1f, center.y + r * 0.5f);
    ImVec2 p6(center.x + r * 0.6f, center.y);
    drawList->AddTriangleFilled(p1, p2, p3, color);
    drawList->AddTriangleFilled(p4, p5, p6, color);
    break;
  }
  case IconType::Folder: {
    float r = sz * 0.5f;
    float folderW = r * 1.3f;
    float folderH = r * 0.9f;
    ImVec2 p_min(center.x - folderW * 0.5f, center.y - folderH * 0.2f);
    ImVec2 p_max(center.x + folderW * 0.5f, center.y + folderH * 0.6f);
    drawList->AddRectFilled(p_min, p_max, color, 1.5f);
    ImVec2 tab_min(center.x - folderW * 0.5f, center.y - folderH * 0.5f);
    ImVec2 tab_max(center.x - folderW * 0.1f, center.y - folderH * 0.2f);
    drawList->AddRectFilled(tab_min, tab_max, color, 1.0f);
    break;
  }
  case IconType::VolumeMute: {
    float r = sz * 0.5f;
    float spkH = r * 0.55f;
    drawList->AddRectFilled(ImVec2(center.x - r * 0.6f, center.y - spkH * 0.5f),
                            ImVec2(center.x - r * 0.3f, center.y + spkH * 0.5f),
                            color, 1.0f);
    ImVec2 pts[4] = {ImVec2(center.x - r * 0.3f, center.y - spkH * 0.5f),
                     ImVec2(center.x, center.y - r * 0.55f),
                     ImVec2(center.x, center.y + r * 0.55f),
                     ImVec2(center.x - r * 0.3f, center.y + spkH * 0.5f)};
    drawList->AddConvexPolyFilled(pts, 4, color);
    drawList->AddLine(ImVec2(center.x + r * 0.25f, center.y - r * 0.25f),
                      ImVec2(center.x + r * 0.65f, center.y + r * 0.25f), color,
                      1.5f);
    drawList->AddLine(ImVec2(center.x + r * 0.65f, center.y - r * 0.25f),
                      ImVec2(center.x + r * 0.25f, center.y + r * 0.25f), color,
                      1.5f);
    break;
  }
  case IconType::VolumeHigh: {
    float r = sz * 0.5f;
    float spkH = r * 0.55f;
    drawList->AddRectFilled(ImVec2(center.x - r * 0.7f, center.y - spkH * 0.5f),
                            ImVec2(center.x - r * 0.4f, center.y + spkH * 0.5f),
                            color, 1.0f);
    ImVec2 pts[4] = {ImVec2(center.x - r * 0.4f, center.y - spkH * 0.5f),
                     ImVec2(center.x - r * 0.1f, center.y - r * 0.55f),
                     ImVec2(center.x - r * 0.1f, center.y + r * 0.55f),
                     ImVec2(center.x - r * 0.4f, center.y + spkH * 0.5f)};
    drawList->AddConvexPolyFilled(pts, 4, color);
    drawList->AddLine(ImVec2(center.x + r * 0.15f, center.y - r * 0.25f),
                      ImVec2(center.x + r * 0.3f, center.y), color, 1.5f);
    drawList->AddLine(ImVec2(center.x + r * 0.3f, center.y),
                      ImVec2(center.x + r * 0.15f, center.y + r * 0.25f), color,
                      1.5f);
    drawList->AddLine(ImVec2(center.x + r * 0.4f, center.y - r * 0.45f),
                      ImVec2(center.x + r * 0.6f, center.y), color, 1.5f);
    drawList->AddLine(ImVec2(center.x + r * 0.6f, center.y),
                      ImVec2(center.x + r * 0.4f, center.y + r * 0.45f), color,
                      1.5f);
    break;
  }
  case IconType::Loop: {
    constexpr float kPi = 3.14159265358979323846f;
    float r = sz * 0.42f;
    float thickness = std::max(1.5f, sz * 0.12f);
    float startAngle = -kPi * 0.15f;
    float endAngle = kPi * 1.65f;
    drawList->PathArcTo(center, r, startAngle, endAngle, 24);
    drawList->PathStroke(color, ImDrawFlags_None, thickness);

    // Arrowhead at the leading end of the arc, tangent to the circle
    ImVec2 tipPos(center.x + r * cosf(endAngle), center.y + r * sinf(endAngle));
    ImVec2 dir(-sinf(endAngle), cosf(endAngle));
    ImVec2 perp(-dir.y, dir.x);
    float headSize = r * 0.55f;
    ImVec2 tip(tipPos.x + dir.x * headSize * 0.5f, tipPos.y + dir.y * headSize * 0.5f);
    ImVec2 baseCenter(tipPos.x - dir.x * headSize * 0.5f, tipPos.y - dir.y * headSize * 0.5f);
    ImVec2 base1(baseCenter.x + perp.x * headSize * 0.5f, baseCenter.y + perp.y * headSize * 0.5f);
    ImVec2 base2(baseCenter.x - perp.x * headSize * 0.5f, baseCenter.y - perp.y * headSize * 0.5f);
    drawList->AddTriangleFilled(tip, base1, base2, color);
    break;
  }
  case IconType::Subtitles: {
    float r = sz * 0.5f;
    float boxW = r * 1.4f;
    float boxH = r * 1.0f;
    ImVec2 p_min(center.x - boxW * 0.5f, center.y - boxH * 0.5f);
    ImVec2 p_max(center.x + boxW * 0.5f, center.y + boxH * 0.5f);
    drawList->AddRect(p_min, p_max, color, 2.0f, 0, 1.5f);
    // Draw two horizontal subtitle lines inside the box
    float lineL = center.x - boxW * 0.35f;
    float lineR = center.x + boxW * 0.35f;
    drawList->AddLine(ImVec2(lineL, center.y - boxH * 0.15f), ImVec2(lineR, center.y - boxH * 0.15f), color, 1.5f);
    drawList->AddLine(ImVec2(lineL + boxW * 0.1f, center.y + boxH * 0.15f), ImVec2(lineR - boxW * 0.1f, center.y + boxH * 0.15f), color, 1.5f);
    break;
  }
  case IconType::AudioTrack: {
    float r = sz * 0.5f;
    // Headband arc
    drawList->PathArcTo(ImVec2(center.x, center.y - r * 0.05f), r * 0.55f, 3.14159f, 0.0f, 16);
    drawList->PathStroke(color, ImDrawFlags_None, 1.5f);
    // Left earcup
    drawList->AddRectFilled(ImVec2(center.x - r * 0.65f, center.y - r * 0.2f),
                            ImVec2(center.x - r * 0.42f, center.y + r * 0.45f), color, 1.5f);
    // Right earcup
    drawList->AddRectFilled(ImVec2(center.x + r * 0.42f, center.y - r * 0.2f),
                            ImVec2(center.x + r * 0.65f, center.y + r * 0.45f), color, 1.5f);
    break;
  }
  case IconType::Speed: {
    constexpr float kPi = 3.14159265358979323846f;
    float r = sz * 0.48f;
    ImVec2 hubCenter(center.x, center.y + r * 0.12f);

    // Speedometer outer dial arc (from 135 deg to 405 deg)
    drawList->PathArcTo(hubCenter, r * 0.72f, kPi * 0.75f, kPi * 2.25f, 20);
    drawList->PathStroke(color, ImDrawFlags_None, 1.5f);

    // Speedometer center hub
    drawList->AddCircleFilled(hubCenter, r * 0.18f, color);

    // Needle pointing towards top-right (speed position)
    float needleAngle = -kPi * 0.25f;
    ImVec2 needleEnd(hubCenter.x + cosf(needleAngle) * r * 0.62f,
                     hubCenter.y + sinf(needleAngle) * r * 0.62f);
    drawList->AddLine(hubCenter, needleEnd, color, 1.8f);

    // Left tick mark
    float t1Angle = kPi * 0.95f;
    drawList->AddLine(ImVec2(hubCenter.x + cosf(t1Angle) * r * 0.55f, hubCenter.y + sinf(t1Angle) * r * 0.55f),
                      ImVec2(hubCenter.x + cosf(t1Angle) * r * 0.72f, hubCenter.y + sinf(t1Angle) * r * 0.72f),
                      color, 1.2f);

    // Top tick mark
    float t2Angle = -kPi * 0.5f;
    drawList->AddLine(ImVec2(hubCenter.x + cosf(t2Angle) * r * 0.55f, hubCenter.y + sinf(t2Angle) * r * 0.55f),
                      ImVec2(hubCenter.x + cosf(t2Angle) * r * 0.72f, hubCenter.y + sinf(t2Angle) * r * 0.72f),
                      color, 1.2f);
    break;
  }
  case IconType::Playlist: {
    float r = sz * 0.5f;
    float lineL = center.x - r * 0.9f;
    float lineR = center.x + r * 0.45f;
    const float lineY[3] = {center.y - r * 0.55f, center.y, center.y + r * 0.55f};
    for (float y : lineY) {
      drawList->AddLine(ImVec2(lineL, y), ImVec2(lineR, y), color, 1.6f);
    }
    // Small play marker to the right of the list lines
    float triR = r * 0.32f;
    ImVec2 tCenter(center.x + r * 0.72f, center.y);
    ImVec2 p1(tCenter.x - triR * 0.5f, tCenter.y - triR * 0.75f);
    ImVec2 p2(tCenter.x - triR * 0.5f, tCenter.y + triR * 0.75f);
    ImVec2 p3(tCenter.x + triR * 0.75f, tCenter.y);
    drawList->AddTriangleFilled(p1, p2, p3, color);
    break;
  }
  }

  ImGui::PopID();
  return clicked;
}

void PlayerUI::drawWelcomeHUD(int windowWidth, int windowHeight) {
  // Centered modern onboarding panel
  float cardWidth = 700.0f;
  float cardHeight = 400.0f;
  ImGui::SetNextWindowPos(ImVec2((windowWidth - cardWidth) * 0.5f,
                                 (windowHeight - cardHeight) * 0.5f));
  ImGui::SetNextWindowSize(ImVec2(cardWidth, cardHeight));

  // ImGuiWindowFlags_NoNav: this is the only window shown before a file is
  // opened, and without opting out of keyboard nav it silently claims
  // io.WantCaptureKeyboard (see ImGui's io.NavActive) as soon as it's
  // focused -- which it always is, being the sole window -- blocking every
  // hotkey in main.cpp's `!io.WantCaptureKeyboard`-gated switch, including
  // the ones (like Playlist's `P`) that are meant to work before any media
  // is loaded. The single "Open Media File" button still works fine via
  // mouse click; only Tab-based keyboard navigation onto it is disabled.
  ImGui::Begin("Welcome HUD", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoResize |
                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav);

  // Draw vector icon (Play button inside a sleek glowing circle)
  ImDrawList *drawList = ImGui::GetWindowDrawList();
  ImVec2 cursorScreenPos = ImGui::GetCursorScreenPos();

  ImVec2 iconCenter =
      ImVec2(cursorScreenPos.x + cardWidth * 0.5f, cursorScreenPos.y + 70.0f);
  float iconRadius = 36.0f;

  // Circle border
  drawList->AddCircle(iconCenter, iconRadius, IM_COL32(0, 212, 224, 200), 64,
                      3.0f);
  // Outer soft glow
  drawList->AddCircle(iconCenter, iconRadius + 4.0f, IM_COL32(0, 212, 224, 50),
                      64, 1.5f);

  // Triangle (Play symbol) inside the circle
  ImVec2 p1 = ImVec2(iconCenter.x - 10.0f, iconCenter.y - 16.0f);
  ImVec2 p2 = ImVec2(iconCenter.x - 10.0f, iconCenter.y + 16.0f);
  ImVec2 p3 = ImVec2(iconCenter.x + 18.0f, iconCenter.y);
  drawList->AddTriangleFilled(p1, p2, p3, IM_COL32(30, 136, 229, 255));

  ImGui::Dummy(ImVec2(0.0f, 120.0f)); // Push cursor below the drawing

  // Headline text
  if (m_titleFont)
    ImGui::PushFont(m_titleFont);
  const char *titleText = "NaikAVPlayer";
  float titleWidth = ImGui::CalcTextSize(titleText).x;
  ImGui::SetCursorPosX((cardWidth - titleWidth) * 0.5f);
  ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "%s", titleText);
  if (m_titleFont)
    ImGui::PopFont();

  ImGui::Spacing();

  // Subtext description
  const char *subtext =
      "Drag & Drop video files here or browse to start playing";
  float subTextWidth = ImGui::CalcTextSize(subtext).x;
  ImGui::SetCursorPosX((cardWidth - subTextWidth) * 0.5f);
  ImGui::TextColored(ImVec4(0.70f, 0.70f, 0.75f, 0.90f), "%s", subtext);

  ImGui::Spacing();
  ImGui::Spacing();

  // Large Browse Button
  float btnWidth = 180.0f;
  float btnHeight = 40.0f;
  ImGui::SetCursorPosX((cardWidth - btnWidth) * 0.5f);
  if (ImGui::Button("Open Media File", ImVec2(btnWidth, btnHeight))) {
    openMediaFileDialog();
  }

  ImGui::Spacing();
  ImGui::Separator();
  ImGui::Spacing();

  // Shortcuts cheat-sheet
  if (m_hudFont)
    ImGui::PushFont(m_hudFont);

  auto renderKey = [](const char *key, const char *desc) {
    ImGui::TextDisabled(" [");
    ImGui::SameLine(0.0f, 0.0f);
    ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 0.90f), "%s", key);
    ImGui::SameLine(0.0f, 0.0f);
    ImGui::TextDisabled("] ");
    ImGui::SameLine(0.0f, 0.0f);
    ImGui::Text("%s   ", desc);
    ImGui::SameLine(0.0f, 0.0f);
  };

  // Centering the shortcut display -- split across two rows so the full
  // set fits within cardWidth instead of overflowing/clipping past the
  // card's edges the way a single row of this many entries would.
  float row1Width =
      ImGui::CalcTextSize(
          " [Space] Play/Pause    [<- / ->] Seek 10s    [ [ / ] ] Speed    [B] Audio    [V] Subtitles    [P] Playlist    [G/H] Sub Delay")
          .x;
  ImGui::SetCursorPosX((cardWidth - row1Width) * 0.5f);

  renderKey("Space", "Play/Pause");
  renderKey("<- / ->", "Seek 10s");
  renderKey("[ / ]", "Speed -/+");
  renderKey("B", "Audio");
  renderKey("V", "Subtitles");
  renderKey("P", "Playlist");
  renderKey("G/H", "Sub Delay");

  ImGui::NewLine(); // terminate the first row's SameLine chain

  float row2Width =
      ImGui::CalcTextSize(
          " [F11] Fullscreen    [M] Mute    [Up/Down] Vol    [S] Screenshot    [L] Loop    [Esc] Exit")
          .x;
  ImGui::SetCursorPosX((cardWidth - row2Width) * 0.5f);

  renderKey("F11", "Fullscreen");
  renderKey("M", "Mute");
  renderKey("Up/Down", "Vol");
  renderKey("S", "Screenshot");
  renderKey("L", "Loop");
  renderKey("Esc", "Exit");

  ImGui::NewLine(); // terminate the second row's SameLine chain

  if (m_hudFont)
    ImGui::PopFont();

  ImGui::End();
}

void PlayerUI::drawAudioVisualizer(int windowWidth, int windowHeight, double currentSystemTime) {
  // Ensure visualizer state buffers are properly sized
  if (m_visualizerSmoothBands.size() != static_cast<size_t>(kNumVisualizerBands)) {
    m_visualizerSmoothBands.assign(kNumVisualizerBands, 0.0f);
    m_visualizerPeakCaps.assign(kNumVisualizerBands, 0.0f);
    m_visualizerPeakVelocities.assign(kNumVisualizerBands, 0.0f);
  }

  // Calculate delta time for physics / animation
  float dt = 0.016f;
  if (m_visualizerLastTime > 0.0 && currentSystemTime > m_visualizerLastTime) {
    dt = static_cast<float>(currentSystemTime - m_visualizerLastTime);
    dt = std::clamp(dt, 0.001f, 0.1f);
  }
  m_visualizerLastTime = currentSystemTime;

  bool isPlaying = (m_controller.getState() == PlayerState::PLAYING);

  // Fetch real-time spectrum and waveform from PlayerController / SpectrumAnalyzer
  std::vector<float> spectrumDb = m_controller.getSpectrumMagnitudesDb();
  std::vector<float> waveform = m_controller.getWaveformSamples();

  // Logarithmic frequency binning: map 512 raw FFT bins into kNumVisualizerBands
  const size_t numBins = spectrumDb.size();
  for (int i = 0; i < kNumVisualizerBands; ++i) {
    float targetLevel = 0.0f;
    if (isPlaying && numBins > 0) {
      float fracStart = std::pow(static_cast<float>(i) / kNumVisualizerBands, 2.2f);
      float fracEnd = std::pow(static_cast<float>(i + 1) / kNumVisualizerBands, 2.2f);
      size_t bStart = std::min(static_cast<size_t>(fracStart * numBins), numBins - 1);
      size_t bEnd = std::clamp(static_cast<size_t>(fracEnd * numBins) + 1, bStart + 1, numBins);

      float maxDb = naikav::dsp::SpectrumAnalyzer::kFloorDb;
      for (size_t b = bStart; b < bEnd; ++b) {
        if (spectrumDb[b] > maxDb) {
          maxDb = spectrumDb[b];
        }
      }

      // Normalize from [-75dB, 0dB] to [0.0, 1.0]
      constexpr float kFloor = -75.0f;
      float norm = std::clamp((maxDb - kFloor) / (-kFloor), 0.0f, 1.0f);
      // Gentle frequency equalization curve: slight boost on low bass and high air
      float freqCurve = 1.0f + 0.15f * std::cos(static_cast<float>(i) / kNumVisualizerBands * 3.14159f);
      targetLevel = std::clamp(norm * freqCurve, 0.0f, 1.0f);
    }

    // Smooth response with fast attack and natural decay
    float attackSpeed = 26.0f;
    float decaySpeed = 10.0f;
    float speed = (targetLevel > m_visualizerSmoothBands[i]) ? attackSpeed : decaySpeed;
    m_visualizerSmoothBands[i] += (targetLevel - m_visualizerSmoothBands[i]) * std::clamp(dt * speed, 0.0f, 1.0f);

    // Peak cap physics (falling gravity)
    if (m_visualizerSmoothBands[i] >= m_visualizerPeakCaps[i]) {
      m_visualizerPeakCaps[i] = m_visualizerSmoothBands[i];
      m_visualizerPeakVelocities[i] = 0.0f;
    } else {
      m_visualizerPeakVelocities[i] += 1.8f * dt;
      m_visualizerPeakCaps[i] -= m_visualizerPeakVelocities[i] * dt;
      if (m_visualizerPeakCaps[i] < 0.0f) m_visualizerPeakCaps[i] = 0.0f;
    }
  }

  // Calculate aggregate energy for bass and brightness
  const int bassBandsCount = std::min(8, kNumVisualizerBands);
  float bassEnergy = std::accumulate(m_visualizerSmoothBands.begin(),
                                     m_visualizerSmoothBands.begin() + bassBandsCount,
                                     0.0f) / static_cast<float>(bassBandsCount);


  // Palette color interpolator
  auto getThemeColor = [this](float t, float alpha = 1.0f) -> ImVec4 {
    t = std::clamp(t, 0.0f, 1.0f);
    switch (m_visualizerTheme) {
    case VisualizerTheme::SunsetFire:
      // Golden yellow (1.0, 0.75, 0.1) -> Fiery Orange (1.0, 0.35, 0.05) -> Hot Pink (1.0, 0.1, 0.45)
      if (t < 0.5f) {
        float f = t * 2.0f;
        return ImVec4(1.0f, 0.75f - f * 0.40f, 0.10f - f * 0.05f, alpha);
      } else {
        float f = (t - 0.5f) * 2.0f;
        return ImVec4(1.0f, 0.35f - f * 0.25f, 0.05f + f * 0.40f, alpha);
      }
    case VisualizerTheme::NeonEmerald:
      // Mint (0.2, 1.0, 0.7) -> Electric Green (0.0, 0.9, 0.35) -> Deep Teal (0.0, 0.6, 0.65)
      if (t < 0.5f) {
        float f = t * 2.0f;
        return ImVec4(0.20f - f * 0.20f, 1.00f - f * 0.10f, 0.70f - f * 0.35f, alpha);
      } else {
        float f = (t - 0.5f) * 2.0f;
        return ImVec4(0.0f, 0.90f - f * 0.30f, 0.35f + f * 0.30f, alpha);
      }
    case VisualizerTheme::ElectricViolet:
      // Electric Aqua (0.3, 0.8, 1.0) -> Violet (0.65, 0.3, 1.0) -> Vivid Purple (0.9, 0.15, 1.0)
      if (t < 0.5f) {
        float f = t * 2.0f;
        return ImVec4(0.30f + f * 0.35f, 0.80f - f * 0.50f, 1.0f, alpha);
      } else {
        float f = (t - 0.5f) * 2.0f;
        return ImVec4(0.65f + f * 0.25f, 0.30f - f * 0.15f, 1.0f, alpha);
      }
    case VisualizerTheme::Cyberpunk:
    default:
      // Cyan (0.0, 0.88, 0.95) -> Deep Blue (0.3, 0.4, 1.0) -> Magenta/Pink (0.98, 0.15, 0.7)
      if (t < 0.5f) {
        float f = t * 2.0f;
        return ImVec4(f * 0.30f, 0.88f - f * 0.48f, 0.95f + f * 0.05f, alpha);
      } else {
        float f = (t - 0.5f) * 2.0f;
        return ImVec4(0.30f + f * 0.68f, 0.40f - f * 0.25f, 1.0f - f * 0.30f, alpha);
      }
    }
  };

  // Setup full-viewport canvas for visualizer drawing
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
  ImGui::SetNextWindowSize(ImVec2(static_cast<float>(windowWidth), static_cast<float>(windowHeight)));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::Begin("AudioVisualizerCanvas", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
               ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoBringToFrontOnFocus |
               ImGuiWindowFlags_NoSavedSettings);

  ImDrawList* drawList = ImGui::GetWindowDrawList();
  const float cx = windowWidth * 0.5f;
  const float cy = windowHeight * 0.5f;

  // 1. Ambient Background Glow reacting to bass
  float glowRadius = 160.0f + bassEnergy * 150.0f;
  ImVec4 glowColor = getThemeColor(0.2f, 0.08f + bassEnergy * 0.12f);
  drawList->AddCircleFilled(ImVec2(cx, cy), glowRadius, ImGui::GetColorU32(glowColor), 48);

  // 2. Render Selected Visualizer Mode
  switch (m_visualizerMode) {
  case VisualizerMode::NeonBars: {
    // Mode 0: Modern Equalizer Bars with falling peak caps and reflections
    const float availableW = std::max(200.0f, static_cast<float>(windowWidth) - 100.0f);
    const float barSpacing = std::clamp(availableW / kNumVisualizerBands, 4.0f, 18.0f);
    const float barW = std::max(2.0f, barSpacing - 2.0f);
    const float totalW = kNumVisualizerBands * barSpacing;
    const float startX = (windowWidth - totalW) * 0.5f;
    const float baseY = cy + std::min(130.0f, windowHeight * 0.22f);
    const float maxHeight = std::min(240.0f, windowHeight * 0.40f);

    for (int i = 0; i < kNumVisualizerBands; ++i) {
      float tFrac = static_cast<float>(i) / (kNumVisualizerBands - 1);
      float barX = startX + i * barSpacing;
      float barH = std::max(3.0f, m_visualizerSmoothBands[i] * maxHeight);

      ImVec4 colTop = getThemeColor(tFrac, 1.0f);
      ImVec4 colBottom = getThemeColor(tFrac * 0.4f, 0.35f);
      ImU32 u32Top = ImGui::GetColorU32(colTop);
      ImU32 u32Bottom = ImGui::GetColorU32(colBottom);

      // Main Equalizer Bar (multi-color gradient)
      drawList->AddRectFilledMultiColor(
          ImVec2(barX, baseY - barH),
          ImVec2(barX + barW, baseY),
          u32Top, u32Top, u32Bottom, u32Bottom);

      // Top glowing cap highlight
      drawList->AddRectFilled(
          ImVec2(barX, baseY - barH),
          ImVec2(barX + barW, baseY - barH + 2.0f),
          ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 0.90f)), 1.0f);

      // Falling Peak Cap
      float peakH = m_visualizerPeakCaps[i] * maxHeight;
      if (peakH > barH + 2.0f) {
        drawList->AddRectFilled(
            ImVec2(barX, baseY - peakH - 2.0f),
            ImVec2(barX + barW, baseY - peakH),
            ImGui::GetColorU32(ImVec4(colTop.x, colTop.y, colTop.z, 0.95f)), 1.0f);
      }

      // Floor Reflection (downward fading gradient)
      float reflH = barH * 0.35f;
      ImU32 u32ReflStart = ImGui::GetColorU32(ImVec4(colTop.x, colTop.y, colTop.z, 0.25f));
      ImU32 u32ReflEnd = ImGui::GetColorU32(ImVec4(colTop.x, colTop.y, colTop.z, 0.0f));
      drawList->AddRectFilledMultiColor(
          ImVec2(barX, baseY + 2.0f),
          ImVec2(barX + barW, baseY + 2.0f + reflH),
          u32ReflStart, u32ReflStart, u32ReflEnd, u32ReflEnd);
    }

    // Horizon line under bars
    drawList->AddLine(
        ImVec2(startX - 20.0f, baseY + 1.0f),
        ImVec2(startX + totalW + 20.0f, baseY + 1.0f),
        ImGui::GetColorU32(ImVec4(0.3f, 0.35f, 0.45f, 0.4f)), 1.0f);
    break;
  }

  case VisualizerMode::SmoothWave: {
    // Mode 1: Glowing Continuous Waveform
    const float leftX = 60.0f;
    const float rightX = windowWidth - 60.0f;
    const float waveW = rightX - leftX;
    const float waveY = cy + 40.0f;
    const float waveAmp = std::min(150.0f, windowHeight * 0.25f);
    const size_t waveCount = waveform.empty() ? kNumVisualizerBands : std::min(waveform.size(), size_t(256));

    std::vector<ImVec2> pts;
    pts.reserve(waveCount);

    for (size_t i = 0; i < waveCount; ++i) {
      float t = static_cast<float>(i) / (waveCount - 1);
      float x = leftX + t * waveW;
      float sample = 0.0f;
      if (isPlaying) {
        if (!waveform.empty()) {
          sample = waveform[i % waveform.size()];
        } else {
          int bandIdx = static_cast<int>(t * (kNumVisualizerBands - 1));
          sample = m_visualizerSmoothBands[bandIdx] * std::sin(t * 12.0f + static_cast<float>(currentSystemTime) * 4.0f);
        }
      }
      float y = waveY - sample * waveAmp;
      pts.push_back(ImVec2(x, y));
    }

    // Draw translucent gradient fill under the wave
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
      float t = static_cast<float>(i) / pts.size();
      ImVec4 c = getThemeColor(t, 0.20f);
      ImU32 u32C = ImGui::GetColorU32(c);
      ImU32 u32Fade = ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, 0.0f));
      drawList->AddTriangleFilled(pts[i], pts[i + 1], ImVec2(pts[i + 1].x, waveY + waveAmp * 0.5f), u32Fade);
      drawList->AddTriangleFilled(pts[i], ImVec2(pts[i + 1].x, waveY + waveAmp * 0.5f), ImVec2(pts[i].x, waveY + waveAmp * 0.5f), u32C);
    }

    // Draw glowing polyline
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
      float t = static_cast<float>(i) / pts.size();
      ImVec4 cGlow = getThemeColor(t, 0.40f);
      ImVec4 cCore = getThemeColor(t, 0.95f);
      // Outer glow line
      drawList->AddLine(pts[i], pts[i + 1], ImGui::GetColorU32(cGlow), 5.0f);
      // Core bright line
      drawList->AddLine(pts[i], pts[i + 1], ImGui::GetColorU32(cCore), 2.0f);
    }
    break;
  }

  case VisualizerMode::RadialDisc: {
    // Mode 2: Circular 360-degree Radial Visualizer
    const float radiusBase = std::min(80.0f, windowHeight * 0.16f);
    const float maxSpike = std::min(130.0f, windowHeight * 0.22f);
    constexpr float kTwoPi = 6.2831853f;

    // Draw rotating vinyl disc grooves
    float spinAngle = static_cast<float>(currentSystemTime) * (isPlaying ? 0.8f : 0.0f);
    for (int r = 1; r <= 4; ++r) {
      float gr = radiusBase * (0.3f + r * 0.16f);
      drawList->AddCircle(ImVec2(cx, cy), gr, ImGui::GetColorU32(ImVec4(0.2f, 0.22f, 0.28f, 0.35f)), 36, 1.0f);
    }

    // Center pulsating disc
    float pulseR = radiusBase + bassEnergy * 15.0f;
    drawList->AddCircleFilled(ImVec2(cx, cy), pulseR, ImGui::GetColorU32(ImVec4(0.08f, 0.09f, 0.12f, 0.90f)), 48);
    drawList->AddCircle(ImVec2(cx, cy), pulseR, ImGui::GetColorU32(getThemeColor(0.5f, 0.85f)), 48, 2.5f);

    // Radiating 360-degree frequency spikes
    for (int i = 0; i < kNumVisualizerBands; ++i) {
      float angle = spinAngle + (static_cast<float>(i) / kNumVisualizerBands) * kTwoPi;
      float cosA = std::cos(angle);
      float sinA = std::sin(angle);

      float spikeLen = m_visualizerSmoothBands[i] * maxSpike;
      float p1x = cx + cosA * (pulseR + 4.0f);
      float p1y = cy + sinA * (pulseR + 4.0f);
      float p2x = cx + cosA * (pulseR + 4.0f + spikeLen);
      float p2y = cy + sinA * (pulseR + 4.0f + spikeLen);

      float t = static_cast<float>(i) / kNumVisualizerBands;
      ImVec4 col = getThemeColor(t, 0.90f);
      drawList->AddLine(ImVec2(p1x, p1y), ImVec2(p2x, p2y), ImGui::GetColorU32(col), 2.5f);
    }

    // Center music note / visual icon
    drawList->AddCircleFilled(ImVec2(cx, cy), 18.0f, ImGui::GetColorU32(getThemeColor(0.2f, 0.3f)), 24);
    drawList->AddCircle(ImVec2(cx, cy), 18.0f, ImGui::GetColorU32(getThemeColor(0.8f, 0.9f)), 24, 2.0f);
    break;
  }

  case VisualizerMode::MirroredBars: {
    // Mode 3: Symmetrical Top-and-Bottom Mirrored Spectrum
    const float availableW = std::max(200.0f, static_cast<float>(windowWidth) - 100.0f);
    const float barSpacing = std::clamp(availableW / kNumVisualizerBands, 4.0f, 18.0f);
    const float barW = std::max(2.0f, barSpacing - 2.0f);
    const float totalW = kNumVisualizerBands * barSpacing;
    const float startX = (windowWidth - totalW) * 0.5f;
    const float horizonY = cy + 30.0f;
    const float maxBarH = std::min(130.0f, windowHeight * 0.22f);

    for (int i = 0; i < kNumVisualizerBands; ++i) {
      float tFrac = static_cast<float>(i) / (kNumVisualizerBands - 1);
      float barX = startX + i * barSpacing;
      float barH = std::max(2.0f, m_visualizerSmoothBands[i] * maxBarH);

      ImVec4 col = getThemeColor(tFrac, 0.90f);
      ImU32 u32Col = ImGui::GetColorU32(col);
      ImU32 u32Fade = ImGui::GetColorU32(ImVec4(col.x, col.y, col.z, 0.20f));

      // Upper bar (reaching up)
      drawList->AddRectFilledMultiColor(
          ImVec2(barX, horizonY - barH),
          ImVec2(barX + barW, horizonY),
          u32Col, u32Col, u32Fade, u32Fade);

      // Lower mirrored bar (reaching down)
      drawList->AddRectFilledMultiColor(
          ImVec2(barX, horizonY),
          ImVec2(barX + barW, horizonY + barH),
          u32Fade, u32Fade, u32Col, u32Col);
    }

    // Glowing horizon line
    drawList->AddLine(
        ImVec2(startX - 20.0f, horizonY),
        ImVec2(startX + totalW + 20.0f, horizonY),
        ImGui::GetColorU32(getThemeColor(0.5f, 0.85f)), 2.0f);
    break;
  }
  default:
    break;
  }

  ImGui::End();
  ImGui::PopStyleVar(2);

  // 3. Interactive Floating Track Info & Visualizer Controls Header (when controls visible)
  {
    float cardW = std::min(600.0f, static_cast<float>(windowWidth) - 40.0f);
    float cardH = 76.0f;
    float cardX = (windowWidth - cardW) * 0.5f;
    float cardY = 60.0f;

    ImGui::SetNextWindowPos(ImVec2(cardX, cardY));
    ImGui::SetNextWindowSize(ImVec2(cardW, cardH));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 8.0f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.08f, 0.08f, 0.10f, 0.85f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.22f, 0.28f, 0.70f));

    ImGuiWindowFlags infoFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings;
    if (!m_controlsVisible) {
      infoFlags |= ImGuiWindowFlags_NoInputs;
    }

    if (ImGui::Begin("AudioVisualizerHeader", nullptr, infoFlags)) {
      // Audio title basename
      std::string fullPath = m_controller.getFilename();
      std::string baseName = fullPath;
      size_t lastSlash = fullPath.find_last_of("/\\");
      if (lastSlash != std::string::npos) {
        baseName = fullPath.substr(lastSlash + 1);
      }

      ImGui::TextColored(ImVec4(0.00f, 0.88f, 0.95f, 1.0f), "AUDIO PLAYBACK");
      ImGui::SameLine();
      ImGui::TextDisabled("|");
      ImGui::SameLine();
      ImGui::TextUnformatted(baseName.c_str());

      // Audio stream spec pill badges & Style switcher on the second line
      std::string codecStr = m_controller.getAudioCodecName();
      std::string layoutStr = m_controller.getAudioChannelLayoutName();
      ImGui::TextColored(ImVec4(0.70f, 0.72f, 0.78f, 1.0f), "[ %s ]  [ %s ]",
                         codecStr.c_str(), layoutStr.c_str());

      // Visualizer Mode Selector Buttons (interactive)
      ImGui::SameLine(cardW - 270.0f);
      auto drawModeBtn = [this](const char* label, VisualizerMode mode) {
        bool active = (m_visualizerMode == mode);
        if (active) {
          ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.65f, 0.75f, 0.80f));
        }
        if (ImGui::SmallButton(label)) {
          m_visualizerMode = mode;
        }
        if (active) {
          ImGui::PopStyleColor();
        }
      };

      drawModeBtn("Bars", VisualizerMode::NeonBars);
      ImGui::SameLine();
      drawModeBtn("Wave", VisualizerMode::SmoothWave);
      ImGui::SameLine();
      drawModeBtn("Radial", VisualizerMode::RadialDisc);
      ImGui::SameLine();
      drawModeBtn("Mirror", VisualizerMode::MirroredBars);

      // Theme toggle button
      ImGui::SameLine();
      const char* themeNames[] = { "CYBER", "SUNSET", "MINT", "VIOLET" };
      int currentTheme = static_cast<int>(m_visualizerTheme);
      if (ImGui::SmallButton(themeNames[currentTheme])) {
        m_visualizerTheme = static_cast<VisualizerTheme>((currentTheme + 1) % 4);
      }
    }
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(2);
  }
}

void PlayerUI::drawTitleBar(int windowWidth, int windowHeight) {
  (void)windowHeight;
  // Slim header bar floating at the top of the viewport
  float barHeight = 45.0f;
  ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
  ImGui::SetNextWindowSize(ImVec2(static_cast<float>(windowWidth), barHeight));

  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(15.0f, 10.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.05f, 0.05f, 0.06f, 0.65f));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));

  ImGui::Begin("TitleBarHUD", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoResize |
                   ImGuiWindowFlags_NoSavedSettings);

  std::string titleText = "NaikAVPlayer";
  std::string filePath = m_controller.getFilename();
  if (!filePath.empty()) {
    size_t lastSlash = filePath.find_last_of("/\\");
    std::string fileName = (lastSlash == std::string::npos)
                               ? filePath
                               : filePath.substr(lastSlash + 1);
    titleText += "  |  " + fileName;
  }

  if (m_hudFont)
    ImGui::PushFont(m_hudFont);

  // Centered title string
  float textWidth = ImGui::CalcTextSize(titleText.c_str()).x;
  ImGui::SetCursorPosX((windowWidth - textWidth) * 0.5f);
  ImGui::SetCursorPosY(11.0f);
  ImGui::Text("%s", titleText.c_str());

  // Right-aligned Info/Diagnostics toggle button
  float btnWidth = 100.0f;
  ImGui::SetCursorPosX(windowWidth - btnWidth - 15.0f);
  ImGui::SetCursorPosY(8.0f);

  if (m_showDiagnostics) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.53f, 0.90f, 0.80f));
    if (ImGui::Button("Hide Info", ImVec2(btnWidth, 28.0f))) {
      setDiagnosticsVisible(false);
    }
    ImGui::PopStyleColor();
  } else {
    if (ImGui::Button("Show Info", ImVec2(btnWidth, 28.0f))) {
      setDiagnosticsVisible(true);
    }
  }

  if (m_hudFont)
    ImGui::PopFont();

  ImGui::End();

  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar(2);
}

void PlayerUI::drawControlsBar(int windowWidth, int windowHeight) {
  // Floating centered dock design.
  float barWidth = std::min(1080.0f, std::max(600.0f, static_cast<float>(windowWidth) - 24.0f));
  float barHeight = 85.0f;
  float posX = (windowWidth - barWidth) * 0.5f;
  float posY = windowHeight - barHeight - 20.0f;

  ImGui::SetNextWindowPos(ImVec2(posX, posY));
  ImGui::SetNextWindowSize(ImVec2(barWidth, barHeight));

  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20.0f, 10.0f));

  ImGui::Begin("ControlsDock", nullptr,
               ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoResize |
                   ImGuiWindowFlags_NoSavedSettings);

  PlayerState state = m_controller.getState();
  double currentTime = m_controller.getCurrentTime();
  double duration = m_controller.getDuration();

  // Row 1: Timeline Seeker Bar
  ImGui::SetCursorPosY(12.0f);

  double displayTime =
      m_seekDragActive ? static_cast<double>(m_seekDragValue) : currentTime;
  std::string timeCurrentStr = formatTime(displayTime);
  ImGui::Text("%s", timeCurrentStr.c_str());
  ImGui::SameLine(0.0f, 10.0f);

  // Calculate space available for slider
  float durationTextWidth = ImGui::CalcTextSize(formatTime(duration).c_str()).x;
  float currentTextWidth = ImGui::CalcTextSize(timeCurrentStr.c_str()).x;
  float sliderWidth = barWidth - currentTextWidth - durationTextWidth - 65.0f;

  ImGui::PushItemWidth(sliderWidth);

  float seekTarget =
      m_seekDragActive ? m_seekDragValue : static_cast<float>(currentTime);

  ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.0f);
  ImGui::SliderFloat("##seeker", &seekTarget, 0.0f,
                     static_cast<float>(duration), "");

  if (ImGui::IsItemActivated()) {
    m_seekDragActive = true;
  }
  if (m_seekDragActive) {
    m_seekDragValue = seekTarget;
  }
  if (ImGui::IsItemDeactivated()) {
    m_controller.seek(seekTarget);
    m_seekDragActive = false;
  }
  ImGui::PopStyleVar();
  ImGui::PopItemWidth();

  // Right duration
  ImGui::SameLine(0.0f, 10.0f);
  std::string timeDurationStr = formatTime(duration);
  ImGui::Text("%s", timeDurationStr.c_str());

  // Row 2: Controls and Volume
  ImGui::SetCursorPosY(46.0f);

  const float groupItemSpacing = 6.0f;
  const float openButtonWidth = 32.0f;
  const float seekBtnWidth = 32.0f;
  const float playBtnWidth = 36.0f;
  const float stopBtnWidth = 32.0f;
  const float loopBtnWidth = 32.0f;

  const float resolutionGroupWidth = 92.0f;

  const float speedButtonWidth = 32.0f;
  const float audioTrackButtonWidth = 32.0f;
  const float subButtonWidth = 32.0f;
  const float playlistButtonWidth = 32.0f;
  const float eqButtonWidth = 32.0f;
  const float hdrButtonWidth = 36.0f;
  const float colorButtonWidth = 44.0f;
  const float muteButtonWidth = 32.0f;
  const float volumeSliderWidth = 70.0f;
  const float barRightPadding = 14.0f;

  // Left Group: Open File Button
  if (drawIconButton("##browse", IconType::Folder, ImVec2(openButtonWidth, 28))) {
    openMediaFileDialog();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Browse Media File");
  }

  // Middle Group: Playback buttons
  float centerButtonsGroupWidth = seekBtnWidth + groupItemSpacing + playBtnWidth + groupItemSpacing +
                                  stopBtnWidth + groupItemSpacing + seekBtnWidth + groupItemSpacing + loopBtnWidth;

  float rightGroupWidth = resolutionGroupWidth + speedButtonWidth + audioTrackButtonWidth + subButtonWidth +
                          playlistButtonWidth + eqButtonWidth + hdrButtonWidth + colorButtonWidth +
                          muteButtonWidth + volumeSliderWidth + groupItemSpacing * 9.0f;

  float minCenterX = openButtonWidth + 16.0f;
  float maxCenterX = barWidth - rightGroupWidth - centerButtonsGroupWidth - barRightPadding - 10.0f;
  float targetCenterX = (barWidth - centerButtonsGroupWidth) * 0.5f;
  float actualCenterX = std::clamp(targetCenterX, minCenterX, std::max(minCenterX, maxCenterX));

  ImGui::SameLine(actualCenterX);

  // Seek back button (<<)
  if (drawIconButton("##seek_back", IconType::SeekBackward, ImVec2(seekBtnWidth, 28))) {
    m_controller.seek(m_controller.getSeekReferenceTime() - 10.0);
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Seek Backward 10s");
  }
  ImGui::SameLine(0.0f, groupItemSpacing);

  // Play/Pause button
  bool isPlaying = (state == PlayerState::PLAYING);
  if (isPlaying) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.53f, 0.90f, 0.75f));
    if (drawIconButton("##pause", IconType::Pause, ImVec2(playBtnWidth, 28))) {
      m_controller.pause();
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Pause Playback");
    }
  } else {
    if (drawIconButton("##play", IconType::Play, ImVec2(playBtnWidth, 28))) {
      if (state != PlayerState::UNINITIALIZED) {
        m_controller.play();
      } else {
        openMediaFileDialog();
      }
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Start Playback");
    }
  }
  ImGui::SameLine(0.0f, groupItemSpacing);

  // Stop button
  if (drawIconButton("##stop", IconType::Stop, ImVec2(stopBtnWidth, 28))) {
    m_controller.stop();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Stop Playback");
  }
  ImGui::SameLine(0.0f, groupItemSpacing);

  // Seek forward button (>>)
  if (drawIconButton("##seek_forward", IconType::SeekForward, ImVec2(seekBtnWidth, 28))) {
    m_controller.seek(m_controller.getSeekReferenceTime() + 10.0);
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Seek Forward 10s");
  }
  ImGui::SameLine(0.0f, groupItemSpacing);

  // Loop toggle button
  bool loopEnabled = m_controller.isLoopEnabled();
  if (loopEnabled) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.00f, 0.75f, 0.85f, 0.90f));
  }
  if (drawIconButton("##loop", IconType::Loop, ImVec2(loopBtnWidth, 28))) {
    toggleLoop();
  }
  if (loopEnabled) {
    ImGui::PopStyleColor();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(loopEnabled ? "Loop: On (Repeat Continuous) - [L]" : "Loop: Off - [L]");
  }

  // Right Group: Resolution, Audio Speed, Audio Track, Subtitles, EQ, Mute and Volume
  float minRightX = actualCenterX + centerButtonsGroupWidth + 10.0f;
  float targetRightX = barWidth - rightGroupWidth - barRightPadding;
  float actualRightX = std::max(minRightX, targetRightX);
  ImGui::SameLine(actualRightX);


  // Resolution Dropdown
  const char* resolutionNames[] = {
      "Original",
      "360p",
      "480p",
      "720p",
      "1080p",
      "1440p",
      "4K"
  };
  ResolutionOption currentOpt = m_controller.getResolutionOption();
  int currentItem = static_cast<int>(currentOpt);

  ImGui::PushItemWidth(resolutionGroupWidth);
  if (ImGui::BeginCombo("##resolution", resolutionNames[currentItem])) {
      for (int i = 0; i < static_cast<int>(ResolutionOption::COUNT); i++) {
          bool isSelected = (currentItem == i);
          if (ImGui::Selectable(resolutionNames[i], isSelected)) {
              m_controller.setResolutionOption(static_cast<ResolutionOption>(i));
          }
          if (isSelected) {
              ImGui::SetItemDefaultFocus();
          }
      }
      ImGui::EndCombo();
  }
  ImGui::PopItemWidth();
  if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Select Output Playback Resolution");
  }

  ImGui::SameLine(0.0f, groupItemSpacing);

  // Separate Audio / Playback Speed Icon Button (Speedometer)
  float currentSpeed = m_controller.getPlaybackSpeed();
  bool isNonDefaultSpeed = (std::fabs(currentSpeed - 1.0f) > 0.01f);
  if (isNonDefaultSpeed) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.53f, 0.90f, 0.85f));
  }
  if (drawIconButton("##speed_btn", IconType::Speed, ImVec2(speedButtonWidth, 28))) {
    ImGui::OpenPopup("##speed_popup");
  }
  if (isNonDefaultSpeed) {
    ImGui::PopStyleColor();
  }
  if (ImGui::IsItemHovered()) {
    char speedTip[64];
    std::snprintf(speedTip, sizeof(speedTip), "Audio / Playback Speed: %.2fx (Hotkeys: [ / ] or Backspace)", currentSpeed);
    ImGui::SetTooltip("%s", speedTip);
  }

  if (ImGui::BeginPopup("##speed_popup")) {
    ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "Playback & Audio Speed");
    ImGui::Separator();

    float editSpeed = currentSpeed;
    ImGui::PushItemWidth(180.0f);
    if (ImGui::SliderFloat("##popup_speed_slider", &editSpeed, 0.25f, 2.0f, "%.2fx")) {
      m_controller.setPlaybackSpeed(std::round(editSpeed * 100.0f) / 100.0f);
    }
    ImGui::PopItemWidth();

    ImGui::Spacing();
    const float speeds[] = {0.25f, 0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 1.75f, 2.0f};
    for (float s : speeds) {
      char sLabel[32];
      if (std::fabs(s - 1.0f) < 0.01f) {
        std::snprintf(sLabel, sizeof(sLabel), "1.0x (Normal)%s", (std::fabs(currentSpeed - s) < 0.01f) ? "  [OK]" : "");
      } else {
        std::snprintf(sLabel, sizeof(sLabel), "%.2fx%s", s, (std::fabs(currentSpeed - s) < 0.01f) ? "  [OK]" : "");
      }
      if (ImGui::Selectable(sLabel, std::fabs(currentSpeed - s) < 0.01f)) {
        m_controller.setPlaybackSpeed(s);
      }
    }

    ImGui::Separator();
    if (ImGui::SmallButton("-0.1x")) {
      m_controller.setPlaybackSpeed(std::round((currentSpeed - 0.1f) * 100.0f) / 100.0f);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset 1.0x")) {
      m_controller.setPlaybackSpeed(1.0f);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+0.1x")) {
      m_controller.setPlaybackSpeed(std::round((currentSpeed + 0.1f) * 100.0f) / 100.0f);
    }
    ImGui::EndPopup();
  }

  ImGui::SameLine(0.0f, groupItemSpacing);


  // Audio Track selector button
  int selAudioTrack = m_controller.getSelectedAudioTrack();
  bool audioActive = (selAudioTrack != -1 && m_controller.hasAudio());
  if (audioActive) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.53f, 0.90f, 0.80f));
  }
  if (drawIconButton("##audio_track_btn", IconType::AudioTrack, ImVec2(audioTrackButtonWidth, 28))) {
    ImGui::OpenPopup("##audio_tracks_popup");
  }
  if (audioActive) {
    ImGui::PopStyleColor();
  }
  if (ImGui::IsItemHovered()) {
    std::string audioTip = "Audio Track: " + m_controller.getActiveAudioTrackName() + " - [B]";
    ImGui::SetTooltip("%s", audioTip.c_str());
  }

  if (ImGui::BeginPopup("##audio_tracks_popup")) {
    ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "Audio Tracks");
    ImGui::Separator();

    auto aTracks = m_controller.getAudioTracks();
    bool hasEmbeddedAudio = std::any_of(aTracks.begin(), aTracks.end(), [](const naikav::audio::AudioTrackInfo& t) {
      return !t.isExternal;
    });

    if (hasEmbeddedAudio) {
      ImGui::TextDisabled("Embedded Tracks:");
      for (const auto& t : aTracks) {
        if (!t.isExternal) {
          bool isSelected = (selAudioTrack == t.id);
          std::string label = "[" + t.language + "] " + t.title;
          if (!t.codecName.empty() && t.codecName != "unknown") {
            label += " (" + t.codecName;
            if (!t.channelLayout.empty()) {
              label += ", " + t.channelLayout;
            }
            if (t.sampleRate > 0) {
              label += ", " + std::to_string(t.sampleRate / 1000) + "kHz";
            }
            label += ")";
          }
          if (ImGui::MenuItem(label.c_str(), nullptr, isSelected)) {
            m_controller.selectAudioTrack(t.id);
          }
        }
      }
      ImGui::Spacing();
    }

    bool hasExternalAudio = m_controller.hasExternalAudio();
    if (hasExternalAudio) {
      ImGui::TextDisabled("External Audio:");
      for (const auto& t : aTracks) {
        if (t.isExternal) {
          bool isSelected = (selAudioTrack == -2);
          std::string label = "[ext] " + t.title;
          if (!t.codecName.empty() && t.codecName != "unknown") {
            label += " (" + t.codecName;
            if (!t.channelLayout.empty()) {
              label += ", " + t.channelLayout;
            }
            label += ")";
          }
          if (ImGui::MenuItem(label.c_str(), nullptr, isSelected)) {
            m_controller.selectAudioTrack(-2);
          }
        }
      }
      if (ImGui::MenuItem("Remove External Audio")) {
        m_controller.removeExternalAudio();
      }
      ImGui::Spacing();
    }

    if (ImGui::MenuItem("Load External Audio File (.m4a, .aac, .mp3, .wav)...")) {
      openAudioFileDialog();
    }

    ImGui::Separator();
    bool isAudioOff = (selAudioTrack == -1);
    if (ImGui::MenuItem("Disable Audio (Mute Stream)", nullptr, isAudioOff)) {
      m_controller.selectAudioTrack(isAudioOff ? (aTracks.empty() ? -1 : aTracks[0].id) : -1);
    }


    ImGui::EndPopup();
  }

  ImGui::SameLine(0.0f, groupItemSpacing);

  // Subtitle selector button (CC)
  int selSubTrack = m_controller.getSelectedSubtitleTrack();
  bool subActive = (selSubTrack != -1);
  if (subActive) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.53f, 0.90f, 0.80f));
  }
  if (drawIconButton("##subtitles_btn", IconType::Subtitles, ImVec2(subButtonWidth, 28))) {
    ImGui::OpenPopup("##subtitles_popup");
  }
  if (subActive) {
    ImGui::PopStyleColor();
  }
  if (ImGui::IsItemHovered()) {
    std::string subTip = "Subtitles: " + m_controller.getActiveSubtitleTrackName() + " - [V]";
    ImGui::SetTooltip("%s", subTip.c_str());
  }

  if (ImGui::BeginPopup("##subtitles_popup")) {
    ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "Subtitles");
    ImGui::Separator();

    bool isOff = (selSubTrack == -1);
    if (ImGui::MenuItem("Off", nullptr, isOff)) {
      m_controller.selectSubtitleTrack(-1);
    }

    auto tracks = m_controller.getSubtitleTracks();
    bool hasEmbedded = std::any_of(tracks.begin(), tracks.end(), [](const naikav::subtitle::SubtitleTrackInfo& t) {
      return !t.isExternal;
    });

    if (hasEmbedded) {
      ImGui::Spacing();
      ImGui::TextDisabled("Embedded Tracks:");
      for (const auto& t : tracks) {
        if (!t.isExternal) {
          bool isSelected = (selSubTrack == t.id);
          std::string label = "[" + t.language + "] " + t.title + " (" + t.codecName + ")";
          if (ImGui::MenuItem(label.c_str(), nullptr, isSelected)) {
            m_controller.selectSubtitleTrack(t.id);
          }
        }
      }
    }

    ImGui::Spacing();
    ImGui::TextDisabled("External Subtitles:");
    for (const auto& t : tracks) {
      if (t.isExternal) {
        bool isSelected = (selSubTrack == -2);
        std::string label = "[ext] " + t.title;
        if (ImGui::MenuItem(label.c_str(), nullptr, isSelected)) {
          m_controller.selectSubtitleTrack(-2);
        }
      }
    }

    if (ImGui::MenuItem("Load Subtitle File (.srt, .vtt, .ass)...")) {
      openSubtitleFileDialog();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("Subtitle Timing Delay:");

    if (ImGui::SmallButton("-50ms")) {
      adjustSubtitleDelay(-0.05);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset")) {
      m_controller.setSubtitleDelay(0.0);
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("+50ms")) {
      adjustSubtitleDelay(0.05);
    }
    ImGui::SameLine();
    char delayBuf[32];
    std::snprintf(delayBuf, sizeof(delayBuf), "%+.0f ms", m_controller.getSubtitleDelay() * 1000.0);
    ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "%s", delayBuf);

    ImGui::EndPopup();
  }

  ImGui::SameLine(0.0f, groupItemSpacing);

  // Playlist button -- toggles the persistent playlist panel (same simple
  // toggle idiom as the EQ button below, not a transient popup menu, since
  // the panel's toolbar/reorderable list is too heavy for a dropdown).
  // The highlight state is snapshotted before the click so a toggle inside
  // this block can't unbalance the Push/Pop pair (matches the Loop button's
  // loopEnabled snapshot above).
  bool playlistButtonHighlighted = m_showPlaylistPanel;
  if (playlistButtonHighlighted) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.53f, 0.90f, 0.80f));
  }
  if (drawIconButton("##playlist_btn", IconType::Playlist, ImVec2(playlistButtonWidth, 28))) {
    togglePlaylistPanel();
  }
  if (playlistButtonHighlighted) {
    ImGui::PopStyleColor();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Playlist - [P]");
  }

  ImGui::SameLine(0.0f, groupItemSpacing);

  bool eqButtonHighlighted = m_showAudioSettings;
  if (eqButtonHighlighted) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.53f, 0.90f, 0.80f));
  }
  if (ImGui::Button("EQ", ImVec2(eqButtonWidth, 28))) {
    toggleAudioSettings();
  }
  if (eqButtonHighlighted) {
    ImGui::PopStyleColor();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Audio Processing (EQ, Compressor, Loudness) - [A]");
  }

  ImGui::SameLine(0.0f, groupItemSpacing);

  // HDR button -- opens the tone mapping panel. Same snapshot-then-toggle
  // idiom as the Playlist/EQ buttons above so the Push/Pop pair stays
  // balanced across the click.
  bool hdrButtonHighlighted = m_showHdrPanel;
  if (hdrButtonHighlighted) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.53f, 0.90f, 0.80f));
  }
  if (ImGui::Button("HDR", ImVec2(hdrButtonWidth, 28))) {
    toggleHdrPanel();
  }
  if (hdrButtonHighlighted) {
    ImGui::PopStyleColor();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("HDR -> SDR Tone Mapping - [C]");
  }

  ImGui::SameLine(0.0f, groupItemSpacing);

  // Color button -- opens the picture adjustment panel. Highlighted when
  // the panel is open, as the buttons above are, and additionally tinted
  // when the adjustment itself is off neutral: this is the one panel
  // whose settings keep changing the picture after it is closed, so
  // there has to be something on screen saying so.
  const bool colorAdjustActive = m_controller.isColorAdjustActive();
  bool colorButtonHighlighted = m_showColorPanel || colorAdjustActive;
  if (colorButtonHighlighted) {
    ImGui::PushStyleColor(ImGuiCol_Button,
                          m_showColorPanel
                              ? ImVec4(0.12f, 0.53f, 0.90f, 0.80f)
                              : ImVec4(0.90f, 0.55f, 0.12f, 0.80f));
  }
  if (ImGui::Button("Color", ImVec2(colorButtonWidth, 28))) {
    toggleColorPanel();
  }
  if (colorButtonHighlighted) {
    ImGui::PopStyleColor();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(colorAdjustActive
                          ? "Picture Adjustment (active) - [Shift+C]"
                          : "Picture Adjustment - [Shift+C]");
  }

  ImGui::SameLine(0.0f, groupItemSpacing);

  // Mute button
  if (m_isMuted) {
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(1.00f, 0.20f, 0.20f, 0.80f));
    if (drawIconButton("##unmute", IconType::VolumeMute, ImVec2(muteButtonWidth, 28))) {
      m_isMuted = false;
      m_uiVolume = m_savedVolume;
      m_controller.setVolume(m_uiVolume / 100.0f);
    }
    ImGui::PopStyleColor();
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Unmute Audio");
    }
  } else {
    if (drawIconButton("##mute", IconType::VolumeHigh, ImVec2(muteButtonWidth, 28))) {
      m_savedVolume = m_uiVolume;
      m_isMuted = true;
      m_uiVolume = 0.0f;
      m_controller.setVolume(0.0f);
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Mute Audio");
    }
  }

  ImGui::SameLine(0.0f, groupItemSpacing);
  ImGui::PushItemWidth(volumeSliderWidth);
  if (ImGui::SliderFloat("##volume", &m_uiVolume, 0.0f, 100.0f,
                         "Vol: %.0f%%")) {
    m_isMuted = (m_uiVolume == 0.0f);
    m_controller.setVolume(m_uiVolume / 100.0f);
  }
  ImGui::PopItemWidth();

  ImGui::End();
  ImGui::PopStyleVar(2);
}

void PlayerUI::drawDiagnosticsHUD(int windowWidth, int windowHeight) {
  if (!m_showDiagnostics)
    return;

  // Floating stats card on the top right
  float cardWidth = 340.0f;
  float cardHeight = std::clamp(static_cast<float>(windowHeight) - 80.0f, 160.0f, 1050.0f);

  ImGui::SetNextWindowPos(ImVec2(windowWidth - cardWidth - 20.0f, 60.0f));
  ImGui::SetNextWindowSize(ImVec2(cardWidth, cardHeight));

  ImGui::Begin("Diagnostics HUD", nullptr,
               ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                   ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove |
                   ImGuiWindowFlags_NoSavedSettings);

  if (m_hudFont)
    ImGui::PushFont(m_hudFont);

  ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f),
                     "System Info & Diagnostics");
  ImGui::Separator();
  ImGui::Spacing();

  PlayerState state = m_controller.getState();
  const char *stateStr = "Unknown";
  ImVec4 stateColor = ImVec4(0.9f, 0.9f, 0.9f, 1.0f);
  switch (state) {
  case PlayerState::UNINITIALIZED:
    stateStr = "Uninitialized";
    stateColor = ImVec4(0.6f, 0.6f, 0.6f, 1.0f);
    break;
  case PlayerState::OPENED:
    stateStr = "Ready (Paused)";
    stateColor = ImVec4(0.12f, 0.53f, 0.90f, 1.00f);
    break;
  case PlayerState::PLAYING:
    stateStr = "Playing";
    stateColor = ImVec4(0.0f, 0.83f, 0.4f, 1.0f);
    break;
  case PlayerState::PAUSED:
    stateStr = "Paused";
    stateColor = ImVec4(0.9f, 0.7f, 0.0f, 1.0f);
    break;
  case PlayerState::ENDED:
    stateStr = "Ended";
    stateColor = ImVec4(0.5f, 0.5f, 0.8f, 1.0f);
    break;
  case PlayerState::ERROR_STATE:
    stateStr = "Error";
    stateColor = ImVec4(1.0f, 0.2f, 0.2f, 1.0f);
    break;
  }

  ImGui::Text("State: ");
  ImGui::SameLine();
  ImGui::TextColored(stateColor, "%s", stateStr);

  ImGui::SameLine(0.0f, 16.0f);
  ImGui::Text("Speed: ");
  ImGui::SameLine();
  ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "%.2fx", m_controller.getPlaybackSpeed());

  ImGui::Spacing();

  if (m_controller.hasVideo()) {
    ImGui::Text("Native Res: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.00f), "%dx%d",
                       m_controller.getVideoWidth(),
                       m_controller.getVideoHeight());
    ImGui::Spacing();
    ImGui::Text("Playback Res: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.00f), "%dx%d",
                       m_controller.getPlaybackWidth(),
                       m_controller.getPlaybackHeight());
    ImGui::Spacing();
    ImGui::Text("Pixel Format: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.00f), "%s",
                       m_controller.getVideoPixelFormat().c_str());
    ImGui::Spacing();
    ImGui::Text("Decoder Type: ");
    ImGui::SameLine();
    bool isHW = m_controller.isVideoHardware();
    ImGui::TextColored(isHW ? ImVec4(0.0f, 0.83f, 0.4f, 1.0f)
                            : ImVec4(0.9f, 0.7f, 0.0f, 1.0f),
                       "%s", isHW ? "Hardware" : "Software");

    ColorPipelineInfo colorInfo = m_controller.getColorInfo();

    ImGui::Spacing();
    ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "Color & HDR Pipeline");
    ImGui::Separator();

    ImGui::Text("Chroma & Depth: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.00f), "%s (%d-bit, %s)",
                       colorInfo.pixelFormat.c_str(),
                       colorInfo.bitDepth,
                       colorInfo.chromaSubsampling.c_str());

    ImGui::Text("Color Space: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.00f), "%s",
                       colorInfo.colorSpace.c_str());

    ImGui::Text("Primaries / TRC: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.00f), "%s / %s",
                       colorInfo.colorPrimaries.c_str(),
                       colorInfo.transferChar.c_str());

    ImGui::Text("Color Range: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.00f), "%s",
                       colorInfo.colorRange.c_str());

    ImGui::Text("HDR Standard: ");
    ImGui::SameLine();
    ImVec4 hdrColor = colorInfo.isHDR ? ImVec4(1.0f, 0.75f, 0.0f, 1.0f) : ImVec4(0.7f, 0.7f, 0.7f, 1.0f);
    ImGui::TextColored(hdrColor, "%s", colorInfo.hdrType.c_str());

    // Naming the source's HDR standard says nothing about whether the
    // picture was converted for this display. Only shown for HDR
    // sources, where the answer is not "not applicable". Read-only: the
    // HUD reports the pipeline, the HDR panel ([C]) changes it.
    if (colorInfo.isHDR) {
      ImGui::Text("Tone Mapping: ");
      ImGui::SameLine();
      if (colorInfo.toneMapped) {
        ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f),
                           "BT.2390 -> SDR (%.0f -> %.0f nits)",
                           colorInfo.toneMapSourceNits,
                           colorInfo.toneMapTargetNits);
      } else {
        ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f),
                           "Off (HDR shown uncorrected)");
      }
    }

    // Shown for every source, unlike the tone-mapping line above: the
    // picture adjustment applies to all of them, so "off" is a real
    // answer here rather than "not applicable". Read-only, like the rest
    // of the HUD -- the controls live in the picture panel (Shift+C).
    ImGui::Text("Picture Adjust: ");
    ImGui::SameLine();
    if (colorInfo.colorAdjusted) {
      ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f), "Active");
    } else {
      ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "Neutral");
    }
  } else {
    ImGui::Text("Media Type: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.00f), "Audio Only");
  }

  ImGui::Spacing();

  ImGui::Text("Time: ");
  ImGui::SameLine();
  ImGui::TextColored(ImVec4(0.95f, 0.95f, 0.95f, 1.00f), "%s / %s",
                     formatTime(m_controller.getCurrentTime()).c_str(),
                     formatTime(m_controller.getDuration()).c_str());

  ImGui::Spacing();

  ImGui::Text("Audio Output: ");
  ImGui::SameLine();
  if (m_controller.hasAudio()) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "Active (%s, %s) @ %.2fs",
                  m_controller.getAudioCodecName().c_str(),
                  m_controller.getAudioChannelLayoutName().c_str(),
                  m_controller.getAudioClock());
    ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f), "%s", buf);
  } else {
    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "None");
  }

  ImGui::Text("Video Output: ");
  ImGui::SameLine();
  if (m_controller.hasVideo()) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "Active (%s) @ %.2fs",
                  m_controller.getVideoCodecName().c_str(),
                  m_controller.getVideoClock());
    ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f), "%s", buf);
  } else {
    ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "None");
  }

  ImGui::Spacing();
  ImGui::Separator();
  ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "Pipeline Queue Depths");
  ImGui::Spacing();

  // Helper lambda for rendering queue progress bars
  auto drawQueueDepth = [](const char* label, size_t size, size_t capacity, const char* extraInfo) {
    float fraction = capacity > 0 ? static_cast<float>(size) / capacity : 0.0f;
    ImVec4 color = ImVec4(0.0f, 0.83f, 0.4f, 1.0f); // Green
    
    // Customize health indicators based on label type
    if (std::strcmp(label, "Video Frame Q") == 0) {
      if (size == 0) color = ImVec4(1.0f, 0.2f, 0.2f, 1.0f); // Red
      else if (size <= 2) color = ImVec4(0.9f, 0.7f, 0.0f, 1.0f); // Yellow
    /* } else if (std::strcmp(label, "Audio Frame Q") == 0) {
      float ms = (size * 1000.0f) / 48000.0f;
      if (ms < 50.0f) color = ImVec4(1.0f, 0.2f, 0.2f, 1.0f); // Red
      else if (ms < 150.0f) color = ImVec4(0.9f, 0.7f, 0.0f, 1.0f); // Yellow */
    } else { // Packets Q
      if (size < 5) color = ImVec4(1.0f, 0.2f, 0.2f, 1.0f); // Red
      else if (size < 20) color = ImVec4(0.9f, 0.7f, 0.0f, 1.0f); // Yellow
    }

    ImGui::Text("%s: %d/%d", label, static_cast<int>(size), static_cast<int>(capacity));
    if (extraInfo) {
      ImGui::SameLine();
      ImGui::TextDisabled(" (%s)", extraInfo);
    }
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, color);
    char pctBuf[32];
    std::snprintf(pctBuf, sizeof(pctBuf), "%.1f%%", fraction * 100.0f);
    ImGui::ProgressBar(fraction, ImVec2(-1, 14), pctBuf);
    ImGui::PopStyleColor();
    ImGui::Spacing();
  };

  if (m_controller.hasVideo()) {
    drawQueueDepth("Video Packet Q", m_controller.getVideoPacketQueueSize(), m_controller.getVideoPacketQueueCapacity(), nullptr);
    drawQueueDepth("Video Frame Q", m_controller.getVideoFrameQueueSize(), m_controller.getVideoFrameQueueCapacity(), nullptr);
  }
  if (m_controller.hasAudio()) {
    drawQueueDepth("Audio Packet Q", m_controller.getAudioPacketQueueSize(), m_controller.getAudioPacketQueueCapacity(), nullptr);
    
    /* size_t audioFrmSize = m_controller.getAudioFrameQueueSize();
    float queuedMs = (audioFrmSize * 1000.0f) / 48000.0f;
    char audioInfo[32];
    std::snprintf(audioInfo, sizeof(audioInfo), "%.0f ms buf", queuedMs);
    drawQueueDepth("Audio Frame Q", audioFrmSize, m_controller.getAudioFrameQueueCapacity(), audioInfo); */
  }

  // Subtitle Queue
  std::string activeSub = m_controller.getActiveSubtitleTrackName();
  char subInfo[64];
  std::snprintf(subInfo, sizeof(subInfo), "%s", activeSub.c_str());
  drawQueueDepth("Subtitle Packet Q", m_controller.getSubtitlePacketQueueSize(), m_controller.getSubtitlePacketQueueCapacity(), subInfo);

  ImGui::Spacing();
  ImGui::Separator();
  ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "Decode & Render Timings");
  ImGui::Spacing();

  // Helper lambda for rendering timing budget progress bars
  auto drawTimingBar = [](const char* label, double timeMs, double budgetMs) {
    float fraction = budgetMs > 0.0 ? static_cast<float>(timeMs / budgetMs) : 0.0f;
    ImVec4 color = ImVec4(0.0f, 0.83f, 0.4f, 1.0f); // Green

    if (std::strcmp(label, "Frame Pacing") == 0) {
      // For Frame Pacing, the ideal time is exactly the target budget (100%).
      // We warn if there is a significant deviation from the target budget.
      float deviation = std::abs(fraction - 1.0f);
      if (deviation > 0.30f) {
        color = ImVec4(1.0f, 0.2f, 0.2f, 1.0f); // Red
      } else if (deviation > 0.15f) {
        color = ImVec4(0.9f, 0.7f, 0.0f, 1.0f); // Yellow
      }
    } else if (std::strcmp(label, "Present/VSync") == 0) {
      // High Present/VSync time means high headroom (Good -> Green).
      // Low Present/VSync time means we are running out of time (Bad -> Yellow/Red).
      if (fraction < 0.05f) {
        color = ImVec4(1.0f, 0.2f, 0.2f, 1.0f); // Red
      } else if (fraction < 0.15f) {
        color = ImVec4(0.9f, 0.7f, 0.0f, 1.0f); // Yellow
      }
    } else {
      // Processing times (Video/Audio Decode, Video Render): smaller is better.
      if (fraction > 0.9f) {
        color = ImVec4(1.0f, 0.2f, 0.2f, 1.0f); // Red
      } else if (fraction > 0.5f) {
        color = ImVec4(0.9f, 0.7f, 0.0f, 1.0f); // Yellow
      }
    }
    ImGui::Text("%s: %.2f ms", label, timeMs);
    ImGui::SameLine();
    ImGui::TextDisabled(" (%.1f%% budget)", fraction * 100.0f);
    ImGui::PushStyleColor(ImGuiCol_PlotHistogram, color);
    ImGui::ProgressBar(std::min(fraction, 1.0f), ImVec2(-1, 14), "");
    ImGui::PopStyleColor();
    ImGui::Spacing();
  };

  double targetBudget = (m_videoFPS > 1.0) ? (1000.0 / m_videoFPS) : 33.33;

  if (m_controller.hasVideo()) {
    drawTimingBar("Video Decode", m_controller.getVideoDecodeTimeMs(), targetBudget);
  }
  if (m_controller.hasAudio()) {
    drawTimingBar("Audio Decode", m_controller.getAudioDecodeTimeMs(), targetBudget);
  }
  if (m_controller.hasVideo()) {
    drawTimingBar("Video Render", m_controller.getVideoRenderTimeMs(), targetBudget);
  }
  drawTimingBar("Present/VSync", m_controller.getPresentTimeMs(), targetBudget);
  if (m_controller.hasVideo()) {
    drawTimingBar("Frame Pacing", m_controller.getFramePacingMs(), targetBudget);
  }

  ImGui::Spacing();
  ImGui::Separator();

  // Draw Rolling Sync Graph
  {
    ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "Clock Synchronization");
    ImGui::Spacing();

    ImDrawList* drawList = ImGui::GetWindowDrawList();
    ImVec2 pos = ImGui::GetCursorScreenPos();
    float width = ImGui::GetContentRegionAvail().x;
    float height = 110.0f;

    // Draw background
    drawList->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height), IM_COL32(20, 20, 22, 255), 4.0f);
    drawList->AddRect(pos, ImVec2(pos.x + width, pos.y + height), IM_COL32(60, 60, 65, 255), 4.0f);

    if (m_offsetHistory.empty()) {
      // Draw centered waiting message
      const char* msg = "Waiting for playback data...";
      ImVec2 textSize = ImGui::CalcTextSize(msg);
      drawList->AddText(ImVec2(pos.x + (width - textSize.x) * 0.5f, pos.y + (height - textSize.y) * 0.5f),
                        IM_COL32(150, 150, 155, 180), msg);
      
      // Draw Y axis labels with standard baseline
      drawList->AddText(ImVec2(pos.x + 5, pos.y + 2), IM_COL32(100, 100, 105, 120), "+50ms");
      drawList->AddText(ImVec2(pos.x + 5, pos.y + height - 15), IM_COL32(100, 100, 105, 120), "-50ms");
      drawList->AddText(ImVec2(pos.x + 5, pos.y + height * 0.5f - 6), IM_COL32(100, 100, 105, 120), "0ms");
      drawList->AddLine(ImVec2(pos.x, pos.y + height * 0.5f), ImVec2(pos.x + width, pos.y + height * 0.5f), IM_COL32(100, 100, 105, 80), 1.0f);

      ImGui::Dummy(ImVec2(width, height));
      ImGui::Spacing();
    } else {
      // Determine auto-scaling Y limits
      float maxVal = 50.0f; // minimum scale of ±50ms
      for (const auto& sample : m_offsetHistory) {
        float a = std::abs(sample.audioOffsetMs);
        float v = std::abs(sample.videoOffsetMs);
        if (a > maxVal) maxVal = a;
        if (v > maxVal) maxVal = v;
      }
      // Round maxVal up for visual padding
      maxVal = std::ceil(maxVal / 10.0f) * 10.0f;

      // Draw grid lines
      float centerY = pos.y + height * 0.5f;
      // 0ms baseline
      drawList->AddLine(ImVec2(pos.x, centerY), ImVec2(pos.x + width, centerY), IM_COL32(100, 100, 105, 120), 1.0f);

      // Top/bottom grid lines
      float gridY1 = centerY - height * 0.25f;
      float gridY2 = centerY + height * 0.25f;
      drawList->AddLine(ImVec2(pos.x, gridY1), ImVec2(pos.x + width, gridY1), IM_COL32(60, 60, 65, 80), 1.0f);
      drawList->AddLine(ImVec2(pos.x, gridY2), ImVec2(pos.x + width, gridY2), IM_COL32(60, 60, 65, 80), 1.0f);

      // Draw Y axis labels
      char labelBuf[32];
      std::snprintf(labelBuf, sizeof(labelBuf), "+%.0fms", maxVal);
      drawList->AddText(ImVec2(pos.x + 5, pos.y + 2), IM_COL32(200, 200, 205, 200), labelBuf);
      std::snprintf(labelBuf, sizeof(labelBuf), "-%.0fms", maxVal);
      drawList->AddText(ImVec2(pos.x + 5, pos.y + height - 15), IM_COL32(200, 200, 205, 200), labelBuf);
      drawList->AddText(ImVec2(pos.x + 5, centerY - 6), IM_COL32(150, 150, 155, 180), "0ms");

      // Plot offset curves
      int numSamples = m_offsetHistory.size();
      if (numSamples > 1) {
        for (int i = 0; i < numSamples - 1; ++i) {
          float x1 = pos.x + (static_cast<float>(i) / 199.0f) * width;
          float x2 = pos.x + (static_cast<float>(i + 1) / 199.0f) * width;

          // Clip coordinates to grid boundaries
          x1 = std::clamp(x1, pos.x, pos.x + width);
          x2 = std::clamp(x2, pos.x, pos.x + width);

          if (m_controller.hasAudio()) {
            float ay1 = centerY - (m_offsetHistory[i].audioOffsetMs / maxVal) * height * 0.5f;
            float ay2 = centerY - (m_offsetHistory[i+1].audioOffsetMs / maxVal) * height * 0.5f;
            ay1 = std::clamp(ay1, pos.y, pos.y + height);
            ay2 = std::clamp(ay2, pos.y, pos.y + height);
            drawList->AddLine(ImVec2(x1, ay1), ImVec2(x2, ay2), IM_COL32(236, 72, 153, 255), 1.5f); // Pink/Magenta
          }

          if (m_controller.hasVideo()) {
            float vy1 = centerY - (m_offsetHistory[i].videoOffsetMs / maxVal) * height * 0.5f;
            float vy2 = centerY - (m_offsetHistory[i+1].videoOffsetMs / maxVal) * height * 0.5f;
            vy1 = std::clamp(vy1, pos.y, pos.y + height);
            vy2 = std::clamp(vy2, pos.y, pos.y + height);
            drawList->AddLine(ImVec2(x1, vy1), ImVec2(x2, vy2), IM_COL32(6, 182, 212, 255), 1.5f); // Cyan
          }
        }
      }

      // Advance cursor past the graph drawing area
      ImGui::Dummy(ImVec2(width, height));
      ImGui::Spacing();
    }

    // Legends below graph
    if (m_controller.hasVideo()) {
      ImGui::TextColored(ImVec4(0.02f, 0.71f, 0.83f, 1.0f), "Video Offset (Cyan)");
      if (m_controller.hasAudio()) ImGui::SameLine(180.0f);
    }
    if (m_controller.hasAudio()) {
      ImGui::TextColored(ImVec4(0.92f, 0.28f, 0.60f, 1.0f), "Audio Offset (Magenta)");
    }
  }

  ImGui::Spacing();
  ImGui::Separator();
  ImGui::Spacing();

  ImGui::Text("GUI Render FPS: ");
  ImGui::SameLine();
  ImGui::TextColored(ImVec4(0.00f, 0.83f, 0.88f, 1.00f), "%.1f",
                     ImGui::GetIO().Framerate);

  if (m_controller.hasVideo()) {
    ImGui::Text("Video Playback FPS: ");
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f), "%.1f", m_videoFPS);
  }

  if (m_hudFont)
    ImGui::PopFont();

  ImGui::End();
}

void PlayerUI::drawAudioSettingsPanel(int windowWidth, int windowHeight) {
  if (!m_showAudioSettings)
    return;
  (void)windowWidth;

  float panelWidth = 380.0f;
  float maxPanelHeight = std::max(160.0f, static_cast<float>(windowHeight) - 80.0f);
  float panelHeight = std::clamp(maxPanelHeight, 160.0f, 780.0f);

  ImGui::SetNextWindowPos(ImVec2(20.0f, 60.0f), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(panelWidth, panelHeight), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSizeConstraints(ImVec2(panelWidth, 160.0f),
                                      ImVec2(FLT_MAX, maxPanelHeight));

  if (!ImGui::Begin("Audio & Playback Control Panel", &m_showAudioSettings,
                     ImGuiWindowFlags_NoSavedSettings)) {
    ImGui::End();
    return;
  }

  if (m_hudFont)
    ImGui::PushFont(m_hudFont);

  naikav::dsp::AudioDspSettings s = m_controller.getAudioDspSettings();
  bool changed = false;

  const ImVec4 sectionColor(0.00f, 0.83f, 0.88f, 1.00f);

  const ImVec4 warnColor(0.9f, 0.55f, 0.0f, 1.0f);
  const ImVec4 grayColor(0.6f, 0.6f, 0.6f, 1.0f);
  const ImVec4 greenColor(0.0f, 0.83f, 0.4f, 1.0f);
  const ImVec4 spectrumColor(1.0f, 0.75f, 0.15f, 1.0f);

  ImGui::TextColored(sectionColor, "Spectrum Analyzer");
  ImGui::Separator();


  changed |= ImGui::Checkbox("Enable Spectrum Analyzer", &s.spectrumAnalyzerEnabled);
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Real-time magnitude spectrum of the final processed signal,\n"
        "computed via a 1024-point FFT. Display only -- never modifies\n"
        "the audio, and costs nothing while disabled.");
  }
  if (s.spectrumAnalyzerEnabled && m_controller.hasAudio()) {
    std::vector<float> spectrumMags = m_controller.getSpectrumMagnitudesDb();
    if (!spectrumMags.empty()) {
      float plotWidth = ImGui::GetContentRegionAvail().x;
      ImGui::PushStyleColor(ImGuiCol_PlotLines, spectrumColor);
      ImGui::PlotLines("##spectrum", spectrumMags.data(), static_cast<int>(spectrumMags.size()), 0, nullptr,
                        naikav::dsp::SpectrumAnalyzer::kFloorDb, 0.0f, ImVec2(plotWidth, 120.0f));
      ImGui::PopStyleColor();
    }
  }
  ImGui::Spacing();
  ImGui::Separator();
  ImGui::Spacing();

  int outputChannels = m_controller.getAudioChannelCount();
  int deviceNativeChannels = m_controller.getAudioDeviceNativeChannels();
  bool possibleSilentDownmix = m_controller.hasAudio() && deviceNativeChannels > 0 &&
                                deviceNativeChannels < outputChannels;

  ImGui::Text("Channel Layout: ");
  ImGui::SameLine();
  if (m_controller.hasAudio()) {
    ImGui::TextColored(greenColor, "%s (%dch)",
                       m_controller.getAudioChannelLayoutName().c_str(), outputChannels);
  } else {
    ImGui::TextColored(grayColor, "No audio");
  }

  ImGui::Text("Device reports: ");
  ImGui::SameLine();
  if (!m_controller.hasAudio()) {
    ImGui::TextColored(grayColor, "N/A");
  } else if (deviceNativeChannels <= 0) {
    ImGui::TextColored(grayColor, "Unknown");
  } else {
    ImGui::TextColored(possibleSilentDownmix ? warnColor : greenColor, "%dch native", deviceNativeChannels);
  }
  if (possibleSilentDownmix) {
    ImGui::SameLine();
    ImGui::TextColored(warnColor, "(!) likely downmixed by OS");
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip(
          "Your default audio device reports only %d native channel(s).\n"
          "A successful %d-channel device open does not prove %d discrete\n"
          "speakers are connected -- Windows/Linux audio APIs silently\n"
          "downmix in shared mode. What you hear is not necessarily true\n"
          "%s, even though that's the layout being sent.",
          deviceNativeChannels, outputChannels, outputChannels,
          m_controller.getAudioChannelLayoutName().c_str());
    }
  }

  ImGui::Spacing();
  ImGui::Text("Output Channels: ");
  ImGui::SameLine();
  {
    static const char* kChannelOptionNames[] = {"Auto", "Force Stereo", "Virtual Surround"};
    AudioChannelOption currentChOpt = m_controller.getAudioChannelOption();
    int currentChItem = static_cast<int>(currentChOpt);
    ImGui::PushItemWidth(140.0f);
    if (ImGui::BeginCombo("##channeloption", kChannelOptionNames[currentChItem])) {
      for (int i = 0; i < static_cast<int>(AudioChannelOption::COUNT); ++i) {
        bool isSelected = (currentChItem == i);
        if (ImGui::Selectable(kChannelOptionNames[i], isSelected)) {
          m_controller.setAudioChannelOption(static_cast<AudioChannelOption>(i));
        }
        if (isSelected) {
          ImGui::SetItemDefaultFocus();
        }
      }
      ImGui::EndCombo();
    }
    ImGui::PopItemWidth();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Applies to the next file you open (not the current one -- changing\n"
        "channel count requires reopening the audio device).\n"
        "Auto: preserve the source's surround layout when it's one\n"
        "  NaikAVPlayer can drive directly (2.1/5.1/7.1).\n"
        "Force Stereo: always downmix to stereo regardless of source.\n"
        "Virtual Surround: preserve the source's surround layout\n"
        "  internally, but always fold it down to stereo with\n"
        "  positional delay/filter cues -- use this on headphones/\n"
        "  stereo speakers to actually hear 5.1/7.1 content spatially\n"
        "  instead of flattened to the middle.");
  }
  if (m_controller.isAudioVirtualSurroundActive()) {
    ImGui::TextColored(greenColor, "Virtual surround active");
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip(
          "%s is being folded down to a 2-channel stream with positional\n"
          "delay/filter cues, not sent to the device untouched.",
          m_controller.getAudioChannelLayoutName().c_str());
    }
  }

  ImGui::Spacing();
  ImGui::Text("Output Bit Depth: ");
  ImGui::SameLine();
  {
    static const char* kBitDepthNames[] = {"16-bit Integer", "32-bit Integer", "32-bit Float"};
    AudioOutputBitDepth currentDepth = m_controller.getOutputBitDepth();
    int currentDepthItem = static_cast<int>(currentDepth);
    ImGui::PushItemWidth(160.0f);
    if (ImGui::BeginCombo("##outputbitdepth", kBitDepthNames[currentDepthItem])) {
      for (int i = 0; i < static_cast<int>(AudioOutputBitDepth::COUNT); ++i) {
        bool isSelected = (currentDepthItem == i);
        if (ImGui::Selectable(kBitDepthNames[i], isSelected)) {
          m_controller.setOutputBitDepth(static_cast<AudioOutputBitDepth>(i));
        }
        if (isSelected) {
          ImGui::SetItemDefaultFocus();
        }
      }
      ImGui::EndCombo();
    }
    ImGui::PopItemWidth();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Applies to the next file you open. The internal pipeline is\n"
        "always float; this only controls the final format handed to\n"
        "the audio device. 32-bit Float skips dithering/truncation\n"
        "entirely (lossless); 32-bit Integer gives more headroom than\n"
        "16-bit for hardware/drivers that prefer integer PCM.");
  }

  ImGui::Spacing();
  ImGui::Text("Output Device: ");
  ImGui::SameLine();
  {
    std::string currentDevice = m_controller.getOutputDeviceName();
    const char* currentLabel = currentDevice.empty() ? "System Default" : currentDevice.c_str();
    ImGui::PushItemWidth(220.0f);
    if (ImGui::BeginCombo("##outputdevice", currentLabel)) {
      bool defaultSelected = currentDevice.empty();
      if (ImGui::Selectable("System Default", defaultSelected)) {
        m_controller.setOutputDeviceName("");
      }
      if (defaultSelected) {
        ImGui::SetItemDefaultFocus();
      }
      for (const std::string& name : AudioDecoder::enumeratePlaybackDeviceNames()) {
        bool isSelected = (currentDevice == name);
        if (ImGui::Selectable(name.c_str(), isSelected)) {
          m_controller.setOutputDeviceName(name);
        }
        if (isSelected) {
          ImGui::SetItemDefaultFocus();
        }
      }
      ImGui::EndCombo();
    }
    ImGui::PopItemWidth();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Applies to the next file you open. \"System Default\" follows\nwhatever the OS considers the default playback device.");
  }

  ImGui::Spacing();
  ImGui::Text("Resampler Quality: ");
  ImGui::SameLine();
  {
    static const char* kQualityNames[] = {"Low", "Medium", "High", "Very High"};
    ResamplerQuality currentQuality = m_controller.getResamplerQuality();
    int currentQualityItem = static_cast<int>(currentQuality);
    ImGui::PushItemWidth(140.0f);
    if (ImGui::BeginCombo("##resamplerquality", kQualityNames[currentQualityItem])) {
      for (int i = 0; i < static_cast<int>(ResamplerQuality::COUNT); ++i) {
        bool isSelected = (currentQualityItem == i);
        if (ImGui::Selectable(kQualityNames[i], isSelected)) {
          m_controller.setResamplerQuality(static_cast<ResamplerQuality>(i));
        }
        if (isSelected) {
          ImGui::SetItemDefaultFocus();
        }
      }
      ImGui::EndCombo();
    }
    ImGui::PopItemWidth();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "libsoxr resampling precision. Applies to the next file you\n"
        "open. Medium matches this project's original (pre-selector)\n"
        "quality; higher tiers cost more CPU per resampled sample.");
  }

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "Presets");

  ImGui::Separator();
  {
    struct PresetEntry {
      const char* label;
      naikav::dsp::AudioDspSettings (*make)();
      const char* tooltip;
    };
    static const PresetEntry kPresets[] = {
        {"Flat", naikav::dsp::makeFlatPreset, "No processing -- reference/unmodified source"},
        {"Music", naikav::dsp::makeMusicPreset, "Gentle EQ smile, light dynamics, wider stereo image"},
        {"Cinema", naikav::dsp::makeCinemaPreset, "Dialogue presence, bass management, 3D surround for movies"},
        {"Night", naikav::dsp::makeNightPreset, "Heavy compression so quiet dialogue stays audible at low volume"},
        {"Podcast", naikav::dsp::makePodcastPreset, "Speech clarity and consistent level, rumble cut, mono-safe"},
        {"Gaming", naikav::dsp::makeGamingPreset, "Wide image + light 3D surround for positional audio cues"},
        {"Live", naikav::dsp::makeLivePreset, "Open, spacious \"being there\" feel for live recordings"},
        {"Bass Boost", naikav::dsp::makeBassBoostPreset, "Strong low-end lift with limiter protection"},
        {"Vocal Boost", naikav::dsp::makeVocalBoostPreset, "Push vocals/dialogue forward and centered"},
    };
    constexpr int kPresetCount = static_cast<int>(sizeof(kPresets) / sizeof(kPresets[0]));
    constexpr int kPresetsPerRow = 3;
    constexpr float kPresetButtonWidth = 108.0f;
    for (int i = 0; i < kPresetCount; ++i) {
      if (ImGui::Button(kPresets[i].label, ImVec2(kPresetButtonWidth, 0))) {
        const bool keepAutoGenre = s.autoGenrePresetEnabled;
        const bool keepSpectrum = s.spectrumAnalyzerEnabled;
        s = kPresets[i].make();
        s.autoGenrePresetEnabled = keepAutoGenre;
        s.spectrumAnalyzerEnabled = keepSpectrum;
        changed = true;
      }
      if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("%s", kPresets[i].tooltip);
      }
      if ((i + 1) % kPresetsPerRow != 0 && i + 1 < kPresetCount) {
        ImGui::SameLine();
      }
    }

    changed |= ImGui::Checkbox("Auto-select preset by genre", &s.autoGenrePresetEnabled);
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip(
          "When a file has a genre tag, automatically apply a matching\n"
          "preset above on open (e.g. \"Podcast\"/\"Speech\" -> Podcast,\n"
          "\"Soundtrack\" -> Cinema). Crude keyword matching, not a real\n"
          "genre taxonomy -- falls back to leaving your current settings\n"
          "alone when nothing recognizable matches.");
    }
  }

  ImGui::Spacing();
  ImGui::Spacing();

  ImGui::TextColored(sectionColor, "Active Audio Track");
  ImGui::Separator();
  auto audioTracksList = m_controller.getAudioTracks();
  int currentAudioTrack = m_controller.getSelectedAudioTrack();
  std::string currentAudioName = m_controller.getActiveAudioTrackName();
  if (ImGui::BeginCombo("##active_audio_track", currentAudioName.c_str())) {
    bool isOffSelected = (currentAudioTrack == -1);
    if (ImGui::Selectable("Off (Mute Stream)", isOffSelected)) {
      m_controller.selectAudioTrack(-1);
    }
    for (const auto& t : audioTracksList) {
      bool isSelected = (currentAudioTrack == t.id);
      std::string label = (t.isExternal ? "[ext] " : ("[" + t.language + "] ")) + t.title;
      if (!t.codecName.empty() && t.codecName != "unknown") {
        label += " (" + t.codecName;
        if (!t.channelLayout.empty()) label += ", " + t.channelLayout;
        if (t.sampleRate > 0) label += ", " + std::to_string(t.sampleRate / 1000) + "kHz";
        label += ")";
      }
      if (ImGui::Selectable(label.c_str(), isSelected)) {
        m_controller.selectAudioTrack(t.id);
      }
    }
    if (ImGui::Selectable("Load External Audio File...")) {
      openAudioFileDialog();
    }
    ImGui::EndCombo();
  }

  ImGui::Spacing();
  ImGui::Spacing();

  ImGui::TextColored(sectionColor, "Master");
  ImGui::Separator();
  changed |= ImGui::Checkbox("Enable Audio Processing", &s.dspEnabled);

  ImGui::BeginDisabled(!s.dspEnabled);

  ImGui::Spacing();
  ImGui::PushStyleColor(ImGuiCol_Text, sectionColor);
  bool eqSectionOpen = ImGui::CollapsingHeader("Equalizer (5-band parametric)", ImGuiTreeNodeFlags_DefaultOpen);
  ImGui::PopStyleColor();
  if (eqSectionOpen) {
    static const char* kBandLabels[naikav::dsp::ParametricEQ::kNumBands] = {
        "Band 1 (Bass)", "Band 2 (Low-mid)", "Band 3 (Mid)", "Band 4 (High-mid)", "Band 5 (Treble)"};
    for (int i = 0; i < naikav::dsp::ParametricEQ::kNumBands; ++i) {
      ImGui::PushID(i);
      if (ImGui::TreeNodeEx(kBandLabels[i], ImGuiTreeNodeFlags_DefaultOpen)) {
        changed |= ImGui::SliderFloat("Gain", &s.eqBandGainDb[i], -12.0f, 12.0f, "%.1f dB");
        changed |= ImGui::SliderFloat("Freq", &s.eqBandFreqHz[i], 20.0f, 20000.0f, "%.0f Hz",
                                       ImGuiSliderFlags_Logarithmic);
        changed |= ImGui::SliderFloat("Q", &s.eqBandQ[i], 0.1f, 10.0f, "%.2f");
        ImGui::TreePop();
      }
      ImGui::PopID();
    }
  }

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "Noise Gate");
  changed |= ImGui::Checkbox("Enable Noise Gate", &s.noiseGateEnabled);
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Attenuates room noise/hiss/bleed during quiet passages,\nleaving everything above the threshold untouched.");
  }
  ImGui::BeginDisabled(!s.noiseGateEnabled);
  changed |= ImGui::SliderFloat("Gate Threshold", &s.noiseGateThresholdDb, -80.0f, -20.0f, "%.1f dB");
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Peak level, not average. Material with sharp transients\n"
                      "reaches a given peak at a lower average level, so the\n"
                      "gate opens sooner than the number alone suggests.");
  }
  changed |= ImGui::SliderFloat("Gate Ratio", &s.noiseGateRatio, 1.0f, 20.0f, "%.1f:1");
  changed |= ImGui::SliderFloat("Gate Range", &s.noiseGateRangeDb, 6.0f, 96.0f, "%.0f dB");
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("How far the gate turns quiet passages down once closed.\n"
                      "Also sets how quickly it reopens: a deeper range takes\n"
                      "longer to climb back, so a very high value can soften\n"
                      "the attack of the first note after a pause.");
  }
  ImGui::EndDisabled();

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "Compressor");
  changed |= ImGui::Checkbox("Enable Compressor", &s.compressorEnabled);
  ImGui::BeginDisabled(!s.compressorEnabled);
  changed |= ImGui::SliderFloat("Threshold", &s.compressorThresholdDb, -60.0f, 0.0f, "%.1f dB");
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Peak level, not average. Material with sharp transients\n"
                      "reaches a given peak at a lower average level, so the\n"
                      "compressor engages earlier than the number alone suggests.");
  }
  changed |= ImGui::SliderFloat("Ratio", &s.compressorRatio, 1.0f, 20.0f, "%.1f:1");
  ImGui::EndDisabled();

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "Multiband Compressor");
  changed |= ImGui::Checkbox("Enable Multiband Compressor", &s.multibandEnabled);
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Splits into low/mid/high bands (via two crossover points) and\n"
        "compresses each independently, so taming one frequency range\n"
        "doesn't drag the others down with it the way the single\n"
        "full-band Compressor above does.");
  }
  ImGui::BeginDisabled(!s.multibandEnabled);
  changed |= ImGui::SliderFloat("Low/Mid Split", &s.multibandLowMidHz, 60.0f, 1000.0f, "%.0f Hz", ImGuiSliderFlags_Logarithmic);
  changed |= ImGui::SliderFloat("Mid/High Split", &s.multibandMidHighHz, 1000.0f, 12000.0f, "%.0f Hz", ImGuiSliderFlags_Logarithmic);
  if (ImGui::TreeNodeEx("Low Band", ImGuiTreeNodeFlags_DefaultOpen)) {
    changed |= ImGui::SliderFloat("Threshold##mbLow", &s.multibandLowThresholdDb, -60.0f, 0.0f, "%.1f dB");
    changed |= ImGui::SliderFloat("Ratio##mbLow", &s.multibandLowRatio, 1.0f, 20.0f, "%.1f:1");
    ImGui::TreePop();
  }
  if (ImGui::TreeNodeEx("Mid Band", ImGuiTreeNodeFlags_DefaultOpen)) {
    changed |= ImGui::SliderFloat("Threshold##mbMid", &s.multibandMidThresholdDb, -60.0f, 0.0f, "%.1f dB");
    changed |= ImGui::SliderFloat("Ratio##mbMid", &s.multibandMidRatio, 1.0f, 20.0f, "%.1f:1");
    ImGui::TreePop();
  }
  if (ImGui::TreeNodeEx("High Band", ImGuiTreeNodeFlags_DefaultOpen)) {
    changed |= ImGui::SliderFloat("Threshold##mbHigh", &s.multibandHighThresholdDb, -60.0f, 0.0f, "%.1f dB");
    changed |= ImGui::SliderFloat("Ratio##mbHigh", &s.multibandHighRatio, 1.0f, 20.0f, "%.1f:1");
    ImGui::TreePop();
  }
  ImGui::EndDisabled();

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "Limiter");
  changed |= ImGui::Checkbox("Enable Limiter", &s.limiterEnabled);
  ImGui::BeginDisabled(!s.limiterEnabled);
  changed |= ImGui::SliderFloat("Ceiling", &s.limiterCeilingDb, -12.0f, 0.0f, "%.1f dB");
  ImGui::EndDisabled();

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "Bass Crossover (LFE)");
  changed |= ImGui::Checkbox("Enable Crossover", &s.crossoverEnabled);
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Only affects a discrete LFE/subwoofer channel (5.1/7.1/2.1 output)");
  }
  ImGui::BeginDisabled(!s.crossoverEnabled);
  changed |= ImGui::SliderFloat("Cutoff", &s.crossoverCutoffHz, 40.0f, 250.0f, "%.0f Hz");
  changed |= ImGui::Checkbox("Redirect Bass to Sub", &s.crossoverBassRedirectEnabled);
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "True bass management: highpasses every other channel at the\n"
        "cutoff and sums exactly what was removed into the LFE channel,\n"
        "instead of only tone-shaping an already-present LFE track.\n"
        "Useful when the main/surround speakers can't reproduce bass well.");
  }
  changed |= ImGui::SliderFloat("Sub Level", &s.crossoverLfeGainDb, -24.0f, 12.0f, "%.1f dB");
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Level trim for the LFE/subwoofer channel.\n"
                      "Bass redirect sums at unity because the bass is removed\n"
                      "from the other speakers and has to go somewhere -- use\n"
                      "this to match the sub to the mains, or to pull back a\n"
                      "source with an unusually hot LFE track.");
  }
  ImGui::EndDisabled();

  ImGui::EndDisabled(); // dspEnabled

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "Loudness Normalization (EBU R128)");
  ImGui::Separator();
  changed |= ImGui::Checkbox("Enable Loudness Normalization", &s.loudnessEnabled);
  ImGui::BeginDisabled(!s.loudnessEnabled);
  changed |= ImGui::SliderFloat("Target", &s.loudnessTargetLufs, -30.0f, -6.0f, "%.1f LUFS");
  ImGui::EndDisabled();

  if (s.loudnessEnabled && m_controller.hasAudio()) {
    double measured = m_controller.getMeasuredIntegratedLufs();
    ImGui::Spacing();
    if (measured <= -70.0) {
      ImGui::TextColored(ImVec4(0.6f, 0.6f, 0.6f, 1.0f), "Measuring...");
    } else {
      float appliedGain = m_controller.getCurrentLoudnessGainDb();
      ImGui::Text("Measured: ");
      ImGui::SameLine();
      ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f), "%.1f LUFS", measured);
      ImGui::SameLine();
      ImGui::Text(" | Gain: ");
      ImGui::SameLine();
      ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f), "%+.1f dB", appliedGain);
    }
  }

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "3D Surround");
  ImGui::Separator();
  changed |= ImGui::Checkbox("Enable 3D Surround", &s.surround3dEnabled);
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Synthesizes a wider, more enveloping spatial ambience from any\n"
        "2-channel output -- works on plain stereo sources (unlike Output\n"
        "Channels: Virtual Surround, which needs a real 5.1/7.1 source),\n"
        "and adds extra depth on top when Virtual Surround is also active.\n"
        "Hand-rolled delay/filter based DSP, not a licensed decoder like\n"
        "DTS:X or Dolby Atmos -- no HRTF/measured spatial data involved.");
  }
  ImGui::BeginDisabled(!s.surround3dEnabled);
  changed |= ImGui::SliderFloat("Intensity", &s.surround3dIntensity, 0.0f, 2.0f, "%.2fx");
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("1.00x = designed nominal strength, 0.00x = off, >1.00x = more pronounced");
  }
  ImGui::EndDisabled();

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "Stereo Widener");
  ImGui::Separator();
  changed |= ImGui::Checkbox("Enable Stereo Widener", &s.widenerEnabled);
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Mid-side widening for a wider, more spacious stereo image.\n"
        "Only affects 2-channel output -- a no-op on native multichannel\n"
        "passthrough (Output Channels: Auto with real surround hardware).");
  }
  ImGui::BeginDisabled(!s.widenerEnabled);
  changed |= ImGui::SliderFloat("Width", &s.widenerWidth, 0.0f, 2.0f, "%.2fx");
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("1.00x = unchanged, 0.00x = mono, >1.00x = wider than the source");
  }
  ImGui::EndDisabled();

  ImGui::Spacing();
  ImGui::TextColored(sectionColor, "Balance");
  ImGui::Separator();
  changed |= ImGui::SliderFloat("L / R Balance", &s.balance, -1.0f, 1.0f, "%.2f");
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("0.00 = centered, -1.00 = full left, +1.00 = full right.\nOnly affects 2-channel output.");
  }

  if (changed) {
    // Applied live (thread-safe against the audio callback -- see
    // AudioDecoder::applyDspSettings()) and persisted immediately. A
    // settings-file write on every slider-drag frame is a non-issue here:
    // it only touches the UI thread, never the audio callback thread, so
    // it can't cause an audio dropout.
    m_controller.setAudioDspSettings(s);
    m_controller.persistAudioDspSettings();
  }

  if (m_hudFont)
    ImGui::PopFont();

  ImGui::End();
}

void PlayerUI::drawPlaylistPanel(int windowWidth, int windowHeight) {
  if (!m_showPlaylistPanel)
    return;

  float panelWidth = 420.0f;
  float maxPanelHeight = std::max(160.0f, static_cast<float>(windowHeight) - 80.0f);
  float panelHeight = std::clamp(maxPanelHeight, 160.0f, 640.0f);

  ImGui::SetNextWindowPos(ImVec2(windowWidth - panelWidth - 20.0f, 60.0f), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(panelWidth, panelHeight), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSizeConstraints(ImVec2(panelWidth, 160.0f),
                                      ImVec2(FLT_MAX, maxPanelHeight));

  // ImGuiWindowFlags_NoNav: without this, having the panel focused (e.g.
  // while browsing the list) claims io.WantCaptureKeyboard the same way the
  // Welcome HUD does (see the comment there), blocking Space/seek/`P`/etc.
  // globally while the panel is open. Mouse interaction with every widget
  // here (buttons, combo, checkbox, row selection, drag-reorder) is
  // unaffected -- only Tab-based keyboard navigation between them is
  // disabled. IsKeyPressed(ImGuiKey_Delete) below reads raw key state
  // directly, not through nav, so row deletion still works.
  if (!ImGui::Begin("Playlist", &m_showPlaylistPanel,
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav)) {
    ImGui::End();
    return;
  }

  if (m_hudFont)
    ImGui::PushFont(m_hudFont);

  auto& playlist = m_controller.getPlaylist();

  // --- Toolbar ---
  if (ImGui::Button("Add Files...")) {
    if (m_multiFileDialogCallback) {
      std::vector<std::string> paths = m_multiFileDialogCallback();
      if (!paths.empty()) {
        playlist.addMany(paths);
        m_controller.persistPlaylistState();
      }
    }
  }
  ImGui::SameLine();
  if (ImGui::Button("Add Folder...")) {
    if (m_folderDialogCallback) {
      std::string dir = m_folderDialogCallback();
      if (!dir.empty()) {
        size_t added = playlist.addFolder(dir);
        m_controller.persistPlaylistState();
        if (added == 0) {
          showToast("No supported media files found in that folder", true, 2.5);
        }
      }
    }
  }
  ImGui::SameLine();
  if (ImGui::Button("Clear")) {
    playlist.clear();
    m_playlistSelectedRow = -1;
    m_controller.persistPlaylistState();
  }

  const char* repeatLabels[] = {"Repeat: Off", "Repeat: All", "Repeat: One"};
  int repeatIdx = static_cast<int>(playlist.getRepeatMode());
  ImGui::SetNextItemWidth(140.0f);
  if (ImGui::Combo("##repeat_mode", &repeatIdx, repeatLabels, 3)) {
    playlist.setRepeatMode(static_cast<naikav::playlist::RepeatMode>(repeatIdx));
    m_controller.persistPlaylistState();
  }
  ImGui::SameLine();
  bool shuffle = playlist.isShuffle();
  if (ImGui::Checkbox("Shuffle", &shuffle)) {
    playlist.setShuffle(shuffle);
    m_controller.persistPlaylistState();
  }

  ImGui::Separator();

  if (ImGui::Button("|< Prev")) {
    m_controller.playlistPrevious();
  }
  ImGui::SameLine();
  if (ImGui::Button("Next >|")) {
    m_controller.playlistNext();
  }
  ImGui::SameLine();
  ImGui::TextDisabled("%d item%s", static_cast<int>(playlist.size()),
                      playlist.size() == 1 ? "" : "s");

  ImGui::Separator();

  // --- Reorderable list ---
  int currentIndex = playlist.getCurrentIndex();
  const auto& items = playlist.items();

  ImGui::BeginChild("##playlist_items", ImVec2(0, 0), ImGuiChildFlags_Borders);
  int removeIndex = -1;
  int moveFrom = -1;
  int moveTo = -1;
  for (int i = 0; i < static_cast<int>(items.size()); ++i) {
    const auto& item = items[static_cast<size_t>(i)];
    ImGui::PushID(i);

    bool isCurrent = (i == currentIndex);
    bool isSelected = (i == m_playlistSelectedRow);

    int colorsPushed = 0;
    if (isCurrent) {
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.00f, 0.83f, 0.88f, 1.00f));
      ++colorsPushed;
    } else if (!item.isValid) {
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.9f, 0.3f, 0.3f, 1.0f));
      ++colorsPushed;
    }

    const char* kindMark = (item.kind == naikav::playlist::MediaKind::Video)   ? "[V] "
                            : (item.kind == naikav::playlist::MediaKind::Audio) ? "[A] "
                                                                                 : "[?] ";
    std::string label = std::string(kindMark) + item.displayName;
    if (isCurrent) label += "  (playing)";
    if (!item.isValid) label += "  (missing)";

    float availWidth = ImGui::GetContentRegionAvail().x;
    float removeBtnWidth = 22.0f;
    if (ImGui::Selectable(label.c_str(), isSelected, 0,
                          ImVec2(availWidth - removeBtnWidth - 4.0f, 0))) {
      m_playlistSelectedRow = i;
    }
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
      m_controller.playlistPlayIndex(i);
    }

    // Drag-and-drop reordering: payload carries the source row index.
    if (ImGui::BeginDragDropSource(ImGuiDragDropFlags_None)) {
      ImGui::SetDragDropPayload("NAIKAV_PLAYLIST_ROW", &i, sizeof(int));
      ImGui::Text("%s", item.displayName.c_str());
      ImGui::EndDragDropSource();
    }
    if (ImGui::BeginDragDropTarget()) {
      if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("NAIKAV_PLAYLIST_ROW")) {
        moveFrom = *static_cast<const int*>(payload->Data);
        moveTo = i;
      }
      ImGui::EndDragDropTarget();
    }

    if (colorsPushed > 0) {
      ImGui::PopStyleColor(colorsPushed);
    }

    ImGui::SameLine();
    if (ImGui::SmallButton("x")) {
      removeIndex = i;
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("Remove from playlist");
    }

    ImGui::PopID();
  }

  if (removeIndex >= 0) {
    playlist.removeAt(removeIndex);
    if (m_playlistSelectedRow == removeIndex) {
      m_playlistSelectedRow = -1;
    } else if (m_playlistSelectedRow > removeIndex) {
      --m_playlistSelectedRow;
    }
    m_controller.persistPlaylistState();
  } else if (moveFrom >= 0 && moveTo >= 0 && moveFrom != moveTo) {
    playlist.move(moveFrom, moveTo);
    m_controller.persistPlaylistState();
  }

  bool listFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
  ImGui::EndChild();

  if (listFocused && m_playlistSelectedRow >= 0 &&
      static_cast<size_t>(m_playlistSelectedRow) < playlist.size() &&
      ImGui::IsKeyPressed(ImGuiKey_Delete)) {
    playlist.removeAt(m_playlistSelectedRow);
    m_playlistSelectedRow = -1;
    m_controller.persistPlaylistState();
  }

  if (m_hudFont)
    ImGui::PopFont();

  ImGui::End();
}

// HDR -> SDR tone mapping controls. Moved out of the diagnostics HUD: the
// HUD is a read-only report of what the pipeline is doing, while these
// change what is on screen, and both settings persist to
// player_settings.txt. The HUD keeps the matching "Tone Mapping:" status
// line so the reported state still sits next to the rest of the color
// information.
void PlayerUI::drawHdrPanel(int windowWidth, int windowHeight) {
  if (!m_showHdrPanel)
    return;

  const float panelWidth = 380.0f;

  ImGui::SetNextWindowPos(ImVec2(windowWidth - panelWidth - 20.0f, 60.0f),
                          ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(panelWidth, 0.0f), ImGuiCond_FirstUseEver);

  // AlwaysAutoResize below sizes to the content, which at a large UI scale
  // (or with a long status line) can grow taller than a short window and
  // push the controls off-screen with no way to scroll to them. Cap it to
  // what the window can actually show.
  const float maxPanelHeight = std::max(160.0f, windowHeight - 80.0f);
  ImGui::SetNextWindowSizeConstraints(ImVec2(panelWidth, 0.0f),
                                      ImVec2(FLT_MAX, maxPanelHeight));

  // ImGuiWindowFlags_NoNav for the same reason as the playlist panel: without
  // it, focusing this window claims io.WantCaptureKeyboard and swallows the
  // global Space/seek/hotkey bindings while it is open. Mouse interaction
  // with the checkbox and slider is unaffected.
  if (!ImGui::Begin("HDR Tone Mapping", &m_showHdrPanel,
                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                        ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::End();
    return;
  }

  if (m_hudFont)
    ImGui::PushFont(m_hudFont);

  ColorPipelineInfo colorInfo = m_controller.getColorInfo();

  // Status first: the controls below only mean something in the context of
  // what the current file actually is.
  ImGui::Text("Source: ");
  ImGui::SameLine();
  ImVec4 hdrColor = colorInfo.isHDR ? ImVec4(1.0f, 0.75f, 0.0f, 1.0f)
                                    : ImVec4(0.7f, 0.7f, 0.7f, 1.0f);
  ImGui::TextColored(hdrColor, "%s", colorInfo.hdrType.c_str());

  ImGui::Text("Status: ");
  ImGui::SameLine();
  if (colorInfo.toneMapped) {
    ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f),
                       "BT.2390 -> SDR (%.0f -> %.0f nits)%s",
                       colorInfo.toneMapSourceNits, colorInfo.toneMapTargetNits,
                       colorInfo.toneMapDynamic ? "  [dynamic]" : "");
  } else if (colorInfo.isHDR) {
    ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f),
                       "Off (HDR shown uncorrected)");
  } else {
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f),
                       "Not applicable (SDR source)");
  }

  ImGui::Separator();

  // The controls stay enabled for an SDR source rather than being hidden:
  // they are persisted preferences that apply to the next HDR file opened,
  // so hiding them would make the settings unreachable from an SDR one.
  if (!colorInfo.isHDR) {
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.75f, 1.0f),
                       "Applies when an HDR file is playing.");
  }

  bool toneMapOn = m_controller.isHdrToneMapEnabled();
  if (ImGui::Checkbox("HDR -> SDR tone mapping", &toneMapOn)) {
    m_controller.setHdrToneMapEnabled(toneMapOn);
    showToast(toneMapOn ? "HDR tone mapping enabled"
                        : "HDR tone mapping disabled",
              false, 2.0);
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Converts HDR (PQ/HLG, BT.2020) to SDR (BT.709) for a standard\n"
        "display. Turning it off shows the raw HDR signal, which a\n"
        "non-HDR display renders dark and desaturated.\n\n"
        "Costs CPU proportional to the playback resolution -- lower the\n"
        "resolution selector if 4K HDR drops frames.");
  }

  float targetNits = m_controller.getHdrTargetPeakNits();
  ImGui::SetNextItemWidth(160.0f);
  if (ImGui::SliderFloat("Display peak", &targetNits, 50.0f, 1000.0f,
                         "%.0f nits")) {
    // Applied live only. The decoder re-reads this for every frame it
    // converts, so the picture tracks the drag during playback; the disk
    // write and the paused re-decode wait for the drag to end, because a
    // seek per drag frame would tear the pipeline down and refill it
    // dozens of times a second.
    m_controller.setHdrTargetPeakNits(targetNits);
  }
  if (ImGui::IsItemDeactivatedAfterEdit()) {
    m_controller.persistHdrSettings();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Peak brightness of your display. 100 nits is the\n"
                      "SDR reference; raise it only for a brighter panel.");
  }

  // Source peak. Normally read from the file, so the override is behind a
  // checkbox: an explicit value that disagrees with correct metadata makes
  // the picture worse, and there is no way for the panel to tell which of
  // the two is wrong.
  bool overrideSource = m_controller.getHdrSourcePeakNits() > 0.0f;
  if (ImGui::Checkbox("Override source peak", &overrideSource)) {
    if (overrideSource) {
      // Seed with whatever the automatic choice arrived at, so ticking the
      // box does not itself change the picture -- the slider then moves
      // away from a known-good starting point.
      const float seed =
          (colorInfo.toneMapped && colorInfo.toneMapSourceNits > 0.0f)
              ? colorInfo.toneMapSourceNits
              : 1000.0f;
      m_controller.setHdrSourcePeakNits(seed);
    } else {
      m_controller.setHdrSourcePeakNits(0.0f);
    }
    m_controller.persistHdrSettings();
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Peak brightness the content was graded for. Read from the file\n"
        "by default (mastering metadata, capped by MaxCLL), which is\n"
        "right unless the file lies about it.\n\n"
        "Set it too high and the picture comes out dim; too low and\n"
        "highlights clip.");
  }

  if (overrideSource) {
    float sourceNits = m_controller.getHdrSourcePeakNits();
    ImGui::SetNextItemWidth(160.0f);
    if (ImGui::SliderFloat("Source peak", &sourceNits, 100.0f, 10000.0f,
                           "%.0f nits", ImGuiSliderFlags_Logarithmic)) {
      m_controller.setHdrSourcePeakNits(sourceNits);
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) {
      m_controller.persistHdrSettings();
    }
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip("1000 and 4000 nits are the usual mastering\n"
                        "targets for HDR10.");
    }
  } else if (colorInfo.toneMapped && colorInfo.toneMapSourceNits > 0.0f) {
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.75f, 1.0f),
                       "Source peak: %.0f nits (from file)",
                       colorInfo.toneMapSourceNits);
  }

  ImGui::Separator();

  bool dynamicOn = m_controller.isHdrDynamicMetadataEnabled();
  if (ImGui::Checkbox("Follow HDR10+ / Dolby Vision metadata", &dynamicOn)) {
    m_controller.setHdrDynamicMetadataEnabled(dynamicOn);
    m_controller.persistHdrSettings();
    showToast(dynamicOn ? "Dynamic HDR metadata enabled"
                        : "Dynamic HDR metadata disabled",
              false, 2.0);
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Maps each frame from the peak that frame actually reaches,\n"
        "instead of mapping the whole file from one static peak. Only\n"
        "does anything for files that carry per-frame metadata -- and a\n"
        "hardware decoder may strip it, in which case the status line\n"
        "above will not say [dynamic].");
  }
  // Say plainly when the setting is on but the file or decoder is not
  // supplying anything, rather than letting it look broken.
  if (dynamicOn && colorInfo.toneMapped && !colorInfo.toneMapDynamic) {
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.75f, 1.0f),
                       "  (no per-frame metadata on this stream)");
  }

  bool adaptiveOn = m_controller.isHdrAdaptiveResolutionEnabled();
  if (ImGui::Checkbox("Adapt resolution to keep frame rate", &adaptiveOn)) {
    m_controller.setHdrAdaptiveResolutionEnabled(adaptiveOn);
    m_controller.persistHdrSettings();
    showToast(adaptiveOn ? "Adaptive tone-map resolution enabled"
                         : "Adaptive tone-map resolution disabled",
              false, 2.0);
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Tone maps at a smaller size when the machine cannot keep up,\n"
        "and goes back to full size when it can. Costs sharpness under\n"
        "load; turning it off means late frames and dropped ones\n"
        "instead, which on heavy content looks like flashing.");
  }
  {
    // The HUD reports the size actually converted, so this is the honest
    // place to show what the adaptation is currently doing.
    const int pw = m_controller.getPlaybackWidth();
    const int ph = m_controller.getPlaybackHeight();
    if (adaptiveOn && pw > 0 && ph > 0) {
      ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.75f, 1.0f),
                         "  Tone mapping at %dx%d", pw, ph);
    }
  }

  if (m_hudFont)
    ImGui::PopFont();

  ImGui::End();
}

// Picture adjustment: brightness, contrast, saturation, white balance.
//
// Unlike the HDR panel next door, nothing here is gated on what the
// source is. The tone mapper's controls are peak-luminance figures for a
// curve that only exists on a PQ or HLG source, so on an SDR file they
// correctly read "not applicable"; these act on the encoded picture and
// so mean the same thing on every file the player can open.
void PlayerUI::drawColorPanel(int windowWidth, int windowHeight) {
  if (!m_showColorPanel)
    return;

  const float panelWidth = 380.0f;

  // Offset down from the HDR panel's corner so that opening both does not
  // stack one exactly on top of the other.
  ImGui::SetNextWindowPos(ImVec2(windowWidth - panelWidth - 20.0f, 100.0f),
                          ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(panelWidth, 0.0f), ImGuiCond_FirstUseEver);

  const float maxPanelHeight = std::max(160.0f, windowHeight - 80.0f);
  ImGui::SetNextWindowSizeConstraints(ImVec2(panelWidth, 0.0f),
                                      ImVec2(FLT_MAX, maxPanelHeight));

  // ImGuiWindowFlags_NoNav for the reason the HDR and playlist panels
  // have it: without it, focusing this window claims
  // io.WantCaptureKeyboard and swallows the global Space/seek bindings
  // while it is open.
  if (!ImGui::Begin("Picture Adjustment", &m_showColorPanel,
                    ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                        ImGuiWindowFlags_AlwaysAutoResize)) {
    ImGui::End();
    return;
  }

  if (m_hudFont)
    ImGui::PushFont(m_hudFont);

  ColorPipelineInfo colorInfo = m_controller.getColorInfo();
  naikav::video::ColorAdjustSettings settings =
      m_controller.getColorAdjustSettings();

  // Status first, same as the HDR panel: say what the pipeline is doing
  // before offering the controls that change it.
  ImGui::Text("Status: ");
  ImGui::SameLine();
  if (colorInfo.colorAdjusted) {
    ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f), "Active%s",
                       colorInfo.toneMapped ? "  [folded into tone mapping]"
                                            : (settings.isGpuModulationEligible()
                                                   ? "  [GPU accelerated]"
                                                   : "  [software pass]"));
  } else if (!settings.isNeutral()) {
    // Off neutral, but no converted frame has carried the settings yet --
    // between opening a file and the first frame, or after a conversion
    // failed and fell back to the unadjusted path. Saying "active" here
    // would be a claim the pipeline has not backed up.
    ImGui::TextColored(ImVec4(0.95f, 0.75f, 0.35f, 1.0f), "Pending");
  } else {
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "Neutral (no change)");
  }

  ImGui::Separator();

  // Every slider below applies live and defers the disk write, for the
  // reason PlayerController::setColorAdjustSettings() documents: the
  // picture has to track the drag, but persisting per drag frame would
  // mean one seek per drag frame while paused, which tears the pipeline
  // down and refills it dozens of times a second.
  bool changed = false;
  bool settled = false;

  ImGui::SetNextItemWidth(180.0f);
  changed |= ImGui::SliderFloat("Brightness", &settings.brightness,
                                naikav::video::kColorBrightnessMin,
                                naikav::video::kColorBrightnessMax, "%.0f");
  settled |= ImGui::IsItemDeactivatedAfterEdit();
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Shifts every code value up or down. Lifts or crushes\n"
                      "black along with everything else -- for opening up a\n"
                      "dark picture, contrast is usually the better control.");
  }

  ImGui::SetNextItemWidth(180.0f);
  changed |= ImGui::SliderFloat("Contrast", &settings.contrast,
                                naikav::video::kColorContrastMin,
                                naikav::video::kColorContrastMax, "%.2f");
  settled |= ImGui::IsItemDeactivatedAfterEdit();
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Stretches the picture away from mid grey. Above 1\n"
                      "clips highlights and shadows; below 1 flattens.");
  }

  ImGui::SetNextItemWidth(180.0f);
  changed |= ImGui::SliderFloat("Saturation", &settings.saturation,
                                naikav::video::kColorSaturationMin,
                                naikav::video::kColorSaturationMax, "%.2f");
  settled |= ImGui::IsItemDeactivatedAfterEdit();
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Distance of each pixel from its own brightness.\n"
                      "0 is monochrome, 1 leaves the picture alone.");
  }

  ImGui::Separator();

  // Logarithmic, because a linear kelvin slider spends two thirds of its
  // travel above neutral while the eye reads the scale closer to evenly
  // in mireds. Log on kelvin is a good enough stand-in for that, and it
  // is the same flag the HDR panel's source-peak slider uses.
  ImGui::SetNextItemWidth(180.0f);
  changed |= ImGui::SliderFloat("Temperature", &settings.temperatureK,
                                naikav::video::kColorTemperatureMin,
                                naikav::video::kColorTemperatureMax, "%.0f K",
                                ImGuiSliderFlags_Logarithmic);
  settled |= ImGui::IsItemDeactivatedAfterEdit();
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("White point to render as white. Lower is warmer and\n"
                      "higher is cooler -- the same direction as a camera's\n"
                      "white-balance dial, which is the opposite of what a\n"
                      "hotter number suggests.\n\n"
                      "6500 K is neutral and costs nothing.");
  }

  ImGui::SetNextItemWidth(180.0f);
  changed |= ImGui::SliderFloat("Tint", &settings.tint,
                                naikav::video::kColorTintMin,
                                naikav::video::kColorTintMax, "%.0f");
  settled |= ImGui::IsItemDeactivatedAfterEdit();
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("The green-magenta axis, at right angles to\n"
                      "temperature. Negative is green, positive magenta.");
  }

  if (changed) {
    m_controller.setColorAdjustSettings(settings);
  }
  if (settled) {
    m_controller.persistColorSettings();
  }

  ImGui::Separator();

  if (ImGui::Button("Reset to neutral")) {
    m_controller.resetColorAdjustSettings();
    m_controller.persistColorSettings();
    showToast("Picture adjustment reset", false, 2.0);
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip("Back to the identity, which also puts the pipeline\n"
                      "back on its cheaper path -- see the note below.");
  }

  // Worth stating plainly, because it is not guessable: on a source the
  // tone mapper handles this is free, folded into tables that were being
  // built anyway. On anything else it is the difference between handing
  // the decoder's own frame straight to the renderer and running a full
  // conversion pass over every frame.
  ImGui::Separator();
  if (settings.isNeutral()) {
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.75f, 1.0f),
                       "Neutral costs nothing -- frames take the same\n"
                       "path they would with this panel closed.");
  } else if (colorInfo.toneMapped) {
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.75f, 1.0f),
                       "Free on this file: folded into tone mapping.");
  } else if (settings.isGpuModulationEligible()) {
    ImGui::TextColored(ImVec4(0.0f, 0.83f, 0.4f, 1.0f),
                       "Hardware accelerated: white balance & tint\n"
                       "applied on GPU with zero CPU overhead.");
  } else {
    ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.75f, 1.0f),
                       "Costs one conversion pass per frame while off\n"
                       "neutral. Reset above to get that back.");
  }

  if (m_hudFont)
    ImGui::PopFont();

  ImGui::End();
}

void PlayerUI::applyTheme() {
  ImGuiStyle &style = ImGui::GetStyle();

  // Smooth elements rounding for premium feel
  style.WindowRounding = 14.0f;
  style.FrameRounding = 8.0f;
  style.GrabRounding = 12.0f;
  style.PopupRounding = 10.0f;
  style.WindowBorderSize = 1.0f; // Thin border for frosted glass effect
  style.FrameBorderSize = 0.0f;
  style.PopupBorderSize = 1.0f;
  style.ItemSpacing = ImVec2(10.0f, 8.0f);
  style.WindowPadding = ImVec2(12.0f, 12.0f);

  ImVec4 *colors = style.Colors;

  // Glassmorphic background and borders
  colors[ImGuiCol_WindowBg] =
      ImVec4(0.06f, 0.06f, 0.08f, 0.72f); // Translucent obsidian
  colors[ImGuiCol_ChildBg] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
  colors[ImGuiCol_PopupBg] =
      ImVec4(0.09f, 0.09f, 0.11f, 0.95f); // Solid dark for popups
  colors[ImGuiCol_Border] =
      ImVec4(0.35f, 0.35f, 0.40f, 0.25f); // Frosted/glowing glass border
  colors[ImGuiCol_BorderShadow] = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);

  // Sleek frame controls
  colors[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.12f, 0.14f, 0.80f);
  colors[ImGuiCol_FrameBgHovered] = ImVec4(0.18f, 0.18f, 0.22f, 0.85f);
  colors[ImGuiCol_FrameBgActive] = ImVec4(0.22f, 0.22f, 0.26f, 0.90f);

  // Modern button transitions
  colors[ImGuiCol_Button] = ImVec4(0.15f, 0.15f, 0.18f, 0.60f);
  colors[ImGuiCol_ButtonHovered] =
      ImVec4(0.12f, 0.53f, 0.90f, 0.85f); // Neon blue hover
  colors[ImGuiCol_ButtonActive] =
      ImVec4(0.00f, 0.83f, 0.88f, 1.00f); // Neon cyan active

  // Progress / Seeker grab colors
  colors[ImGuiCol_SliderGrab] = ImVec4(0.12f, 0.53f, 0.90f, 1.00f); // Neon blue
  colors[ImGuiCol_SliderGrabActive] =
      ImVec4(0.00f, 0.83f, 0.88f, 1.00f); // Neon cyan

  // Typography
  colors[ImGuiCol_Text] = ImVec4(0.98f, 0.98f, 0.98f, 1.00f);
  colors[ImGuiCol_TextDisabled] = ImVec4(0.60f, 0.60f, 0.65f, 1.00f);

  // Windows Title Bars
  colors[ImGuiCol_TitleBg] = ImVec4(0.06f, 0.06f, 0.08f, 0.80f);
  colors[ImGuiCol_TitleBgActive] = ImVec4(0.09f, 0.09f, 0.11f, 0.90f);
  colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.06f, 0.06f, 0.08f, 0.40f);

  // Scrollbars
  colors[ImGuiCol_ScrollbarBg] = ImVec4(0.04f, 0.04f, 0.06f, 0.30f);
  colors[ImGuiCol_ScrollbarGrab] = ImVec4(0.20f, 0.20f, 0.25f, 0.60f);
  colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.25f, 0.25f, 0.30f, 0.80f);
  colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.12f, 0.53f, 0.90f, 0.80f);
}

void PlayerUI::toggleMute() {
  if (m_isMuted) {
    m_isMuted = false;
    m_uiVolume = (m_savedVolume > 0.0f) ? m_savedVolume : 50.0f;
    m_controller.setVolume(m_uiVolume / 100.0f);
    showToast("Audio Unmuted (" + std::to_string(static_cast<int>(std::round(m_uiVolume))) + "%)", false, 2.0);
  } else {
    m_savedVolume = m_uiVolume;
    m_isMuted = true;
    m_uiVolume = 0.0f;
    m_controller.setVolume(0.0f);
    showToast("Audio Muted", false, 2.0);
  }
}

void PlayerUI::adjustVolume(float deltaPercent) {
  float newVol = std::clamp(m_uiVolume + deltaPercent, 0.0f, 100.0f);
  setVolumePercent(newVol);
  showToast("Volume: " + std::to_string(static_cast<int>(std::round(m_uiVolume))) + "%", false, 1.5);
}

void PlayerUI::setVolumePercent(float percent) {
  m_uiVolume = std::clamp(percent, 0.0f, 100.0f);
  if (m_uiVolume > 0.0f) {
    m_isMuted = false;
    m_savedVolume = m_uiVolume;
  } else {
    m_isMuted = true;
  }
  m_controller.setVolume(m_uiVolume / 100.0f);
}

void PlayerUI::showToast(const std::string &message, bool isError, double durationSeconds) {
  m_toast.message = message;
  m_toast.isError = isError;
  m_toast.totalDuration = durationSeconds;
  double now = SDL_GetTicks() / 1000.0;
  m_toast.expiryTime = now + durationSeconds;
}

void PlayerUI::drawToastNotification(int windowWidth, int windowHeight, double currentSystemTime) {
  (void)windowHeight;
  if (m_toast.message.empty() || currentSystemTime >= m_toast.expiryTime) {
    return;
  }

  float remaining = static_cast<float>(m_toast.expiryTime - currentSystemTime);
  float alpha = 1.0f;
  if (remaining < 0.6f) {
    alpha = std::clamp(remaining / 0.6f, 0.0f, 1.0f);
  }

  float cardW = std::min(600.0f, static_cast<float>(windowWidth) - 40.0f);
  float cardH = 46.0f;
  float posX = (windowWidth - cardW) * 0.5f;
  float posY = 58.0f;

  ImGui::SetNextWindowPos(ImVec2(posX, posY));
  ImGui::SetNextWindowSize(ImVec2(cardW, cardH));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f, 12.0f));

  ImVec4 bgCol = m_toast.isError ? ImVec4(0.18f, 0.06f, 0.07f, 0.92f * alpha)
                                 : ImVec4(0.06f, 0.12f, 0.16f, 0.92f * alpha);
  ImVec4 borderCol = m_toast.isError ? ImVec4(0.95f, 0.25f, 0.25f, 0.90f * alpha)
                                     : ImVec4(0.00f, 0.85f, 0.90f, 0.90f * alpha);

  ImGui::PushStyleColor(ImGuiCol_WindowBg, bgCol);
  ImGui::PushStyleColor(ImGuiCol_Border, borderCol);

  if (ImGui::Begin("ToastNotification", nullptr,
                   ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                       ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                       ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize)) {
    if (m_hudFont)
      ImGui::PushFont(m_hudFont);

    ImVec4 textCol = m_toast.isError ? ImVec4(1.0f, 0.45f, 0.45f, alpha)
                                     : ImVec4(0.35f, 0.95f, 1.0f, alpha);
    ImGui::TextColored(textCol, "%s  %s", m_toast.isError ? "[!]" : "[*]", m_toast.message.c_str());

    if (m_hudFont)
      ImGui::PopFont();
  }
  ImGui::End();

  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar(2);
}

void PlayerUI::drawSubtitleOverlay(int windowWidth, int windowHeight, double currentPts) {
  (void)currentPts;
  std::string subText = m_controller.getCurrentSubtitleText();
  if (subText.empty()) return;

  // Choose the font to use
  ImFont* font = m_subtitleFont ? m_subtitleFont : (m_titleFont ? m_titleFont : (m_mainFont ? m_mainFont : ImGui::GetFont()));
  float baseFontSize = font ? font->FontSize : 20.0f;

  // 1. Calculate the exact rendered video viewport bounds (letterbox & pillarbox aware)
  float videoW = static_cast<float>(windowWidth);
  float videoH = static_cast<float>(windowHeight);
  float videoX = 0.0f;
  float videoY = 0.0f;

  int vidW = m_controller.getVideoWidth();
  int vidH = m_controller.getVideoHeight();
  if (vidW > 0 && vidH > 0) {
    float videoAspect = static_cast<float>(vidW) / vidH;
    float windowAspect = static_cast<float>(windowWidth) / windowHeight;

    if (windowAspect > videoAspect) {
      // Pillarbox: video touches top & bottom, side black bars
      videoH = static_cast<float>(windowHeight);
      videoW = windowHeight * videoAspect;
      videoX = (windowWidth - videoW) * 0.5f;
      videoY = 0.0f;
    } else {
      // Letterbox: video touches left & right, top/bottom black bars
      videoW = static_cast<float>(windowWidth);
      videoH = windowWidth / videoAspect;
      videoX = 0.0f;
      videoY = (windowHeight - videoH) * 0.5f;
    }
  }

  // 2. Dynamic font scaling: ~4.6% of rendered video height (clamped between 22px and 72px)
  float targetFontSize = std::clamp(videoH * 0.046f, 22.0f, 72.0f);
  float fontScale = targetFontSize / baseFontSize;

  // 3. Maximum allowed width for subtitles (92% of active video width)
  float maxWrapWidth = std::max(100.0f, videoW * 0.92f);

  // 4. Split and wrap subtitle text into individual lines
  std::vector<std::string> lines;
  std::istringstream stream(subText);
  std::string rawLine;
  while (std::getline(stream, rawLine)) {
    if (!rawLine.empty() && rawLine.back() == '\r') {
      rawLine.pop_back();
    }
    if (rawLine.empty()) continue;

    // Word wrap long lines to fit within maxWrapWidth
    float unscaledMaxWrap = maxWrapWidth / fontScale;
    size_t start = 0;
    while (start < rawLine.size()) {
      size_t len = rawLine.size() - start;
      ImVec2 sz = font->CalcTextSizeA(baseFontSize, FLT_MAX, 0.0f, rawLine.c_str() + start, rawLine.c_str() + start + len);
      if (sz.x <= unscaledMaxWrap) {
        lines.push_back(rawLine.substr(start));
        break;
      }

      // Find last space before limit
      size_t lastSpace = std::string::npos;
      for (size_t i = start; i < rawLine.size(); ++i) {
        if (rawLine[i] == ' ') {
          ImVec2 curSz = font->CalcTextSizeA(baseFontSize, FLT_MAX, 0.0f, rawLine.c_str() + start, rawLine.c_str() + i);
          if (curSz.x <= unscaledMaxWrap) {
            lastSpace = i;
          } else {
            break;
          }
        }
      }

      if (lastSpace != std::string::npos && lastSpace > start) {
        lines.push_back(rawLine.substr(start, lastSpace - start));
        start = lastSpace + 1;
      } else {
        lines.push_back(rawLine.substr(start));
        break;
      }
    }
  }

  if (lines.empty()) return;

  // 5. Measure dimensions across all lines
  float maxLineWidth = 0.0f;
  std::vector<float> lineWidths;
  lineWidths.reserve(lines.size());

  for (const auto& line : lines) {
    ImVec2 sz = font->CalcTextSizeA(baseFontSize, FLT_MAX, 0.0f, line.c_str(), line.c_str() + line.size());
    float w = sz.x * fontScale;
    lineWidths.push_back(w);
    if (w > maxLineWidth) {
      maxLineWidth = w;
    }
  }

  float lineSpacing = 4.0f * fontScale;
  float singleLineH = targetFontSize;
  float totalTextHeight = lines.size() * singleLineH + (lines.size() > 1 ? (lines.size() - 1) * lineSpacing : 0.0f);

  float padX = std::clamp(18.0f * fontScale, 14.0f, 32.0f);
  float padY = std::clamp(10.0f * fontScale, 8.0f, 20.0f);
  float boxW = maxLineWidth + padX * 2.0f;
  float boxH = totalTextHeight + padY * 2.0f;

  // 6. Horizontal and vertical positioning relative to video bounds
  float posX = videoX + (videoW - boxW) * 0.5f;

  // Bottom margin: 4% of video height
  float bottomMargin = std::max(14.0f, videoH * 0.040f);
  float dockTop = static_cast<float>(windowHeight) - 105.0f;

  float posY = (videoY + videoH) - boxH - bottomMargin;
  // If controls dock is visible and overlaps with subtitle, lift subtitle slightly above dock
  if (m_controlsVisible && (posY + boxH > dockTop)) {
    posY = dockTop - boxH - 8.0f;
  }
  // Clamp within video top bound
  if (posY < videoY + 8.0f) {
    posY = videoY + 8.0f;
  }

  // 7. Render Subtitle Window with translucent backdrop and centered lines
  ImGui::SetNextWindowPos(ImVec2(posX, posY));
  ImGui::SetNextWindowSize(ImVec2(boxW, boxH));

  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, std::clamp(10.0f * fontScale, 8.0f, 16.0f));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padX, padY));
  ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, lineSpacing));
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.02f, 0.02f, 0.04f, 0.82f));
  ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.25f, 0.28f, 0.35f, 0.50f));

  ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                           ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                           ImGuiWindowFlags_NoBringToFrontOnFocus;

  if (ImGui::Begin("##SubtitleOverlay", nullptr, flags)) {
    ImGui::PushFont(font);
    ImGui::SetWindowFontScale(fontScale);

    float contentWidth = boxW - padX * 2.0f;
    for (size_t i = 0; i < lines.size(); ++i) {
      float lineW = lineWidths[i];
      float lineOffset = (contentWidth - lineW) * 0.5f;
      if (lineOffset > 0.0f) {
        ImGui::SetCursorPosX(padX + lineOffset);
      } else {
        ImGui::SetCursorPosX(padX);
      }
      ImGui::TextColored(ImVec4(0.98f, 0.98f, 0.98f, 1.0f), "%s", lines[i].c_str());
    }

    ImGui::SetWindowFontScale(1.0f);
    ImGui::PopFont();
  }
  ImGui::End();

  ImGui::PopStyleColor(2);
  ImGui::PopStyleVar(3);
}

void PlayerUI::openSubtitleFileDialog() {
  if (m_subtitleDialogCallback) {
    std::string path = m_subtitleDialogCallback();
    if (!path.empty()) {
      if (m_controller.loadExternalSubtitle(path)) {
        showToast("Loaded subtitle: " + m_controller.getActiveSubtitleTrackName(), false, 3.5);
      } else {
        showToast("Failed to parse subtitle file", true, 3.5);
      }
    }
  }
}

void PlayerUI::cycleSubtitleTrack() {
  auto tracks = m_controller.getSubtitleTracks();
  if (tracks.empty()) {
    showToast("No subtitle tracks available", false, 2.5);
    return;
  }

  int current = m_controller.getSelectedSubtitleTrack();
  int nextTrack = -1;

  if (current == -1) {
    nextTrack = tracks[0].isExternal ? -2 : tracks[0].id;
  } else {
    auto it = std::find_if(tracks.begin(), tracks.end(), [current](const naikav::subtitle::SubtitleTrackInfo& t) {
      return (current == -2 && t.isExternal) || t.id == current;
    });

    if (it != tracks.end() && (it + 1) != tracks.end()) {
      nextTrack = (it + 1)->isExternal ? -2 : (it + 1)->id;
    } else {
      nextTrack = -1; // Cycle to Off
    }
  }

  m_controller.selectSubtitleTrack(nextTrack);
  showToast("Subtitles: " + m_controller.getActiveSubtitleTrackName(), false, 2.5);
}

void PlayerUI::adjustSubtitleDelay(double deltaSeconds) {
  double current = m_controller.getSubtitleDelay();
  double updated = std::round((current + deltaSeconds) * 1000.0) / 1000.0;
  m_controller.setSubtitleDelay(updated);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "Subtitle Delay: %+.0f ms", updated * 1000.0);
  showToast(buf, false, 2.0);
}

void PlayerUI::openAudioFileDialog() {
  if (m_audioDialogCallback) {
    std::string path = m_audioDialogCallback();
    if (!path.empty()) {
      if (m_controller.loadExternalAudio(path)) {
        showToast("Loaded audio: " + m_controller.getActiveAudioTrackName(), false, 3.5);
      } else {
        showToast("Failed to load external audio file", true, 3.5);
      }
    }
  }
}

void PlayerUI::cycleAudioTrack() {
  auto tracks = m_controller.getAudioTracks();
  if (tracks.empty()) {
    showToast("No audio tracks available", false, 2.5);
    return;
  }

  int current = m_controller.getSelectedAudioTrack();
  int nextTrack = -1;

  if (current == -1) {
    nextTrack = tracks[0].id;
  } else {
    auto it = std::find_if(tracks.begin(), tracks.end(), [current](const naikav::audio::AudioTrackInfo& t) {
      return (current == -2 && t.isExternal) || t.id == current;
    });

    if (it != tracks.end() && (it + 1) != tracks.end()) {
      nextTrack = (it + 1)->isExternal ? -2 : (it + 1)->id;
    } else if (it == tracks.end()) {
      nextTrack = tracks[0].isExternal ? -2 : tracks[0].id;
    } else {
      nextTrack = -1; // Cycle back to Off after the last available track
    }
  }

  m_controller.selectAudioTrack(nextTrack);
  showToast("Audio Track: " + m_controller.getActiveAudioTrackName(), false, 2.5);
}

void PlayerUI::adjustPlaybackSpeed(float delta) {
  float current = m_controller.getPlaybackSpeed();
  float updated = std::round((current + delta) * 100.0f) / 100.0f;
  m_controller.setPlaybackSpeed(updated);
  char buf[64];
  std::snprintf(buf, sizeof(buf), "Audio Speed: %.2fx", m_controller.getPlaybackSpeed());
  showToast(buf, false, 2.0);
}

void PlayerUI::resetPlaybackSpeed() {
  m_controller.setPlaybackSpeed(1.0f);
  showToast("Audio Speed: 1.0x (Normal)", false, 2.0);
}

void PlayerUI::toggleLoop() {
  bool newLoop = !m_controller.isLoopEnabled();
  m_controller.setLoopEnabled(newLoop);
  showToast(newLoop ? "Loop: On (Repeat Continuous)" : "Loop: Off", false, 2.0);
}




