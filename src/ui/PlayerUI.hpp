
#pragma once

#include "player/PlayerController.hpp"
#include <string>
#include <functional>
#include <deque>
#include <vector>

#include <imgui.h>

struct ImFont;

class PlayerUI {
public:
    enum class IconType {
        Folder,
        Play,
        Pause,
        Stop,
        SeekBackward,
        SeekForward,
        VolumeMute,
        VolumeHigh,
        Loop,
        Subtitles,
        AudioTrack,
        Speed,
        Playlist
    };


private:
    PlayerController& m_controller;
    std::function<std::string()> m_fileDialogCallback;
    std::function<std::string()> m_subtitleDialogCallback;
    std::function<std::string()> m_audioDialogCallback;
    std::function<std::vector<std::string>()> m_multiFileDialogCallback;
    std::function<std::string()> m_folderDialogCallback;

    // Playlist panel state. Row reordering itself is stateless (native
    // ImGui drag-drop payload carries the source index) -- this just tracks
    // which row is selected so Delete can remove it while the popup has
    // focus.
    int m_playlistSelectedRow = -1;


    // UI state variables
    float m_uiVolume;
    bool m_isMuted;

    // Seek bar drag state. While the user is dragging, the slider's value
    // must NOT be re-synced from the live (advancing) playback clock every
    // frame, or the drag position gets fought by the ticking clock.
    bool m_seekDragActive;
    float m_seekDragValue;
    float m_savedVolume;
    bool m_showDiagnostics;
    bool m_showAudioSettings = false;
    bool m_showPlaylistPanel = false;
    bool m_showHdrPanel = false;
    bool m_showColorPanel = false;

    struct ClockOffsetSample {
        double timeStamp;
        float audioOffsetMs;
        float videoOffsetMs;
    };
    std::deque<ClockOffsetSample> m_offsetHistory;
    
    // Auto-hide controls timing
    double m_lastMouseMoveTime;
    bool m_controlsVisible;
    
    // Modal state
    bool m_showLoadFileDialog;
    char m_filePathBuffer[512];
    // Reason the last typed-path load failed, shown inside the "Load
    // Error" popup. Captured when the popup opens, since the controller's
    // copy is cleared by the next open attempt.
    std::string m_loadErrorReason;

    // Loaded fonts
    ImFont* m_mainFont = nullptr;
    ImFont* m_titleFont = nullptr;
    ImFont* m_hudFont = nullptr;
    ImFont* m_subtitleFont = nullptr;

    // FPS tracking
    std::deque<double> m_videoFrameTimes;
    double m_videoFPS;

    enum class VisualizerMode {
        NeonBars = 0,
        SmoothWave,
        RadialDisc,
        MirroredBars,
        COUNT
    };

    enum class VisualizerTheme {
        Cyberpunk = 0, // Cyan to Magenta
        SunsetFire,    // Amber to Hot Pink
        NeonEmerald,   // Mint to Emerald
        ElectricViolet // Blue to Purple
    };

    VisualizerMode m_visualizerMode = VisualizerMode::NeonBars;
    VisualizerTheme m_visualizerTheme = VisualizerTheme::Cyberpunk;

    static constexpr int kNumVisualizerBands = 64;
    std::vector<float> m_visualizerSmoothBands;
    std::vector<float> m_visualizerPeakCaps;
    std::vector<float> m_visualizerPeakVelocities;
    double m_visualizerLastTime = 0.0;

    struct ToastNotification {
        std::string message;
        double expiryTime = 0.0;
        double totalDuration = 3.5;
        bool isError = false;
    };
    ToastNotification m_toast;

    static std::string formatTime(double seconds);
    static void applyTheme();

    // Modular drawing helpers
    void openMediaFileDialog();
    void openSubtitleFileDialog();
    void openAudioFileDialog();
    void drawWelcomeHUD(int windowWidth, int windowHeight);
    void drawAudioVisualizer(int windowWidth, int windowHeight, double currentSystemTime);
    void drawSubtitleOverlay(int windowWidth, int windowHeight, double currentPts);
    void drawTitleBar(int windowWidth, int windowHeight);
    void drawControlsBar(int windowWidth, int windowHeight);
    void drawDiagnosticsHUD(int windowWidth, int windowHeight);
    void drawAudioSettingsPanel(int windowWidth, int windowHeight);
    void drawToastNotification(int windowWidth, int windowHeight, double currentSystemTime);
    // Persistent overlay panel (toolbar, reorderable list, per-row
    // controls), gated by m_showPlaylistPanel -- same flag-gated idiom as
    // drawAudioSettingsPanel/drawDiagnosticsHUD, toggled by the controls-bar
    // Playlist button and the `P` hotkey (see togglePlaylistPanel()).
    void drawPlaylistPanel(int windowWidth, int windowHeight);

    // HDR -> SDR tone mapping controls, gated by m_showHdrPanel and toggled
    // by the controls-bar HDR button and the `C` hotkey. These live here
    // rather than in the diagnostics HUD because they change what is on
    // screen: the HUD reports, this acts. The HUD keeps the matching
    // read-only "Tone Mapping:" status line.
    void drawHdrPanel(int windowWidth, int windowHeight);

    // Picture adjustment -- brightness, contrast, saturation, white
    // balance. Gated by m_showColorPanel and toggled by the controls-bar
    // Color button and `Shift+C`. Separate from the HDR panel next door
    // on purpose: everything in that one is inert on an SDR file, and
    // everything in this one applies to any source, so folding them
    // together would put controls that always work behind a heading that
    // usually says "not applicable".
    void drawColorPanel(int windowWidth, int windowHeight);

    static bool drawIconButton(const char* str_id, IconType icon, ImVec2 size);

public:
    explicit PlayerUI(PlayerController& controller);
    ~PlayerUI();

    void init();
    
    void toggleDiagnostics() {
        m_showDiagnostics = !m_showDiagnostics;
        m_controller.getPipelineMetrics().setProfilingEnabled(m_showDiagnostics);
    }
    bool isDiagnosticsVisible() const { return m_showDiagnostics; }
    void setDiagnosticsVisible(bool visible) {
        m_showDiagnostics = visible;
        m_controller.getPipelineMetrics().setProfilingEnabled(visible);
    }

    void toggleAudioSettings() { m_showAudioSettings = !m_showAudioSettings; }
    bool isAudioSettingsVisible() const { return m_showAudioSettings; }

    // Subtitle track cycling & delay adjustments
    void cycleSubtitleTrack();
    void adjustSubtitleDelay(double deltaSeconds);

    // Audio track cycling
    void cycleAudioTrack();

    // Audio / Playback speed helpers
    void adjustPlaybackSpeed(float delta);
    void resetPlaybackSpeed();

    // Loop helper
    void toggleLoop();


    // Volume and Mute helpers

    void toggleMute();
    void adjustVolume(float deltaPercent);
    void setVolumePercent(float percent);
    float getVolumePercent() const { return m_uiVolume; }
    bool isMuted() const { return m_isMuted; }

    // Toast notifications
    void showToast(const std::string& message, bool isError = false, double durationSeconds = 3.5);

    void registerVideoFrameRendered(double currentSystemTime);
    
    void setFileDialogCallback(std::function<std::string()> callback) {
        m_fileDialogCallback = callback;
    }
    void setSubtitleDialogCallback(std::function<std::string()> callback) {
        m_subtitleDialogCallback = callback;
    }
    void setAudioDialogCallback(std::function<std::string()> callback) {
        m_audioDialogCallback = callback;
    }
    void setMultiFileDialogCallback(std::function<std::vector<std::string>()> callback) {
        m_multiFileDialogCallback = callback;
    }
    void setFolderDialogCallback(std::function<std::string()> callback) {
        m_folderDialogCallback = callback;
    }

    void togglePlaylistPanel() { m_showPlaylistPanel = !m_showPlaylistPanel; }

    void toggleHdrPanel() { m_showHdrPanel = !m_showHdrPanel; }
    bool isHdrPanelVisible() const { return m_showHdrPanel; }

    void toggleColorPanel() { m_showColorPanel = !m_showColorPanel; }
    bool isColorPanelVisible() const { return m_showColorPanel; }

    // Draw the UI overlays. Called once per frame in the render loop.
    void draw(int windowWidth, int windowHeight, double currentSystemTime);

    // Notify UI that mouse moved to keep controls active
    void notifyMouseActivity(double currentSystemTime);

    // Get visibility state
    bool isControlsVisible() const { return m_controlsVisible; }

    bool hasActiveOverlay(double currentSystemTime) const {
        return m_controlsVisible || m_showDiagnostics || m_showAudioSettings ||
               m_showPlaylistPanel || m_showHdrPanel || m_showColorPanel ||
               m_showLoadFileDialog || m_seekDragActive ||
               (m_toast.expiryTime > currentSystemTime);
    }
};



