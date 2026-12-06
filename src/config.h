#pragma once

#include <string>
#include <vector>

enum class ScaleMode : int {
    Fill = 0,     // 填充裁剪 (无黑边)
    Fit = 1,      // 适应居中 (保留比例)
    Stretch = 2   // 拉伸铺满
};

enum class MultiMonitorMode : int {
    PerMonitorClone = 0, // 所有屏幕独立铺满(推荐)
    PrimaryOnly = 1,     // 仅主屏幕
    SpanVirtual = 2      // 跨屏拼接
};

enum class ThemeMode : int {
    Auto = 0,  // 跟随系统
    Light = 1, // 日间浅色
    Dark = 2   // 夜间深色
};

struct AppConfig {
    std::wstring currentVideo;
    std::vector<std::wstring> playlist;

    int volume = 0;               // 0 - 100
    bool muted = true;
    int playbackRatePct = 100;    // 50, 100, 150

    ScaleMode scaleMode = ScaleMode::Fill;
    MultiMonitorMode monitorMode = MultiMonitorMode::PerMonitorClone;
    ThemeMode themeMode = ThemeMode::Auto;

    bool pauseOnFullscreen = true;
    bool pauseOnMaximized = false;
    bool pauseOnBattery = false;
    bool autoStart = false;
    bool startMinimized = false;
    int rotateMinutes = 0;        // 0 = 关闭, 5, 15, 30

    bool overlayLocked = false;

    bool showDesktopClock = false;
    double clockXPct = 0.14;      // 0.05..0.95 (normalized center X)
    double clockYPct = 0.40;      // 0.05..0.95 (normalized center Y)
    int clockScalePct = 100;      // 50..200
    int clockOpacityPct = 82;     // 20..100

    bool showDesktopSignature = false;
    int signatureMode = 0;        // 0 = 文字, 1 = 透明PNG图片
    std::wstring desktopSignature = L"Dodoco & Klee";
    std::wstring signatureImagePath;
    double sigXPct = 0.84;        // 0.05..0.95 (normalized center X)
    double sigYPct = 0.88;        // 0.05..0.95 (normalized center Y)
    int sigScalePct = 100;        // 30..250
    int sigOpacityPct = 70;       // 15..100
    int sigRotationDeg = 0;       // -180..180

    std::wstring configPath;
};

namespace ConfigManager {
    std::wstring GetExeDirectory();
    std::wstring GetDefaultConfigPath();
    AppConfig Load();
    bool Save(const AppConfig& cfg);

    bool IsSystemLightTheme();
    bool IsAutoStartEnabled();
    bool SetAutoStartEnabled(bool enable);

    bool IsSupportedVideoFile(const std::wstring& path);
    void AddVideoIfUnique(std::vector<std::wstring>& list, const std::wstring& path);
    std::vector<std::wstring> ScanFolderForVideos(const std::wstring& folderPath, bool recursive = true);
    void AutoDiscoverInitialVideos(AppConfig& cfg);
}
