#pragma once

#include "config.h"
#include "desktop_host.h"
#include "smart_pause.h"
#include "video_engine.h"
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr UINT WM_APP_MEDIA_EVENT = WM_APP + 2;
constexpr UINT WM_APP_THUMB_READY = WM_APP + 3;
constexpr UINT WM_APP_SHOW_MANAGER = WM_APP + 4;

class UIManager {
public:
    static const wchar_t* kWindowClassName;

    UIManager() = default;
    ~UIManager();

    UIManager(const UIManager&) = delete;
    UIManager& operator=(const UIManager&) = delete;

    bool Initialize(HINSTANCE hInstance, bool startMinimized, int initialTab = 0, int themeOverride = -1);
    int RunMessageLoop();
    void Shutdown();

private:
    enum class PageTab : int {
        Wallpapers = 0,
        Widgets = 1,
        Settings = 2,
        Guide = 3
    };

    enum class IconKind {
        Clover,
        Gallery,
        Settings,
        Guide,
        Sun,
        Moon,
        AutoTheme,
        Prev,
        Next,
        Play,
        Pause,
        VolumeOn,
        VolumeMuted,
        Folder,
        Close,
        Plus
    };

    struct ThemePalette {
        bool isDark = true;
        D2D1_COLOR_F bgCanvas{};
        D2D1_COLOR_F bgSidebar{};
        D2D1_COLOR_F bgPlayerBar{};
        D2D1_COLOR_F bgCard{};
        D2D1_COLOR_F bgCardHover{};
        D2D1_COLOR_F bgCardActive{};
        D2D1_COLOR_F bgSubCard{};
        D2D1_COLOR_F bgBtn{};
        D2D1_COLOR_F bgBtnHover{};
        D2D1_COLOR_F border{};
        D2D1_COLOR_F borderHover{};
        D2D1_COLOR_F accentStart{};
        D2D1_COLOR_F accentEnd{};
        D2D1_COLOR_F accentTint{};
        D2D1_COLOR_F accentText{};
        D2D1_COLOR_F textPrimary{};
        D2D1_COLOR_F textSecondary{};
        D2D1_COLOR_F textMuted{};
        D2D1_COLOR_F shadow{};
        D2D1_COLOR_F statusGreen{};
        D2D1_COLOR_F statusAmber{};
        D2D1_COLOR_F statusRed{};
    };

    struct ControlHit {
        enum class Kind {
            None,
            NavTab,
            ThemeOption,
            BtnAddVideo,
            BtnAddFolder,
            EmptyDropAdd,
            BtnPrev,
            BtnPlayPause,
            BtnNext,
            BtnMute,
            VolumeSlider,
            ScaleMode,
            MonitorMode,
            SpeedOption,
            RotateOption,
            ToggleFullscreenPause,
            ToggleMaximizedPause,
            ToggleBatteryPause,
            BtnToggleOverlayLock,
            ToggleDesktopClock,
            SliderClockScale,
            SliderClockOpacity,
            BtnResetClockPos,
            ToggleDesktopSignature,
            SigModeOption,
            BtnEditSignature,
            BtnPickSignaturePng,
            SliderSigScale,
            SliderSigOpacity,
            SliderSigRotation,
            BtnResetSigRot,
            BtnResetSigPos,
            WidgetClockDrag,
            WidgetClockScale,
            WidgetSigDrag,
            WidgetSigScale,
            WidgetSigRotate,
            ToggleAutoStart,
            ToggleStartMinimized,
            BtnOpenConfigDir,
            BtnMinimizeTray,
            BtnExitApp,
            CardSelect,
            CardOpenFolder,
            CardRemove
        };
        Kind kind = Kind::None;
        int param = 0;
        RECT rect{};
    };

    struct ThumbPixels {
        int width = 0;
        int height = 0;
        std::vector<uint8_t> bgra;
    };

    struct ThumbResult {
        std::wstring path;
        ThumbPixels pixels;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void CreateTrayIcon();
    void RemoveTrayIcon();
    void UpdateTrayTooltip();
    void ShowTrayMenu();

    void ApplyWallpaper(const std::wstring& path);
    void NextWallpaper();
    void PrevWallpaper();
    void AddVideosFromDialog();
    void AddFolderFromDialog();
    void HandleDropFiles(HDROP hDrop);
    void RemoveVideoAt(int index);
    void OpenFileInExplorer(const std::wstring& path);
    void OpenConfigDirectory();

    void RebuildDesktopAndReattach();
    void SyncOverlayConfig();
    void PromptSignatureEdit();
    void PickSignaturePngFromDialog();
    void EvaluateSmartPause();
    void CheckAutoRotate();
    void ShowToast(const std::wstring& msg);

    void RequestThumbnail(const std::wstring& path);
    static DWORD WINAPI ThumbWorkerProc(LPVOID param);
    void ThumbWorkerLoop();

    // Direct2D & Theme helpers
    bool EnsureDeviceResources();
    void DiscardDeviceResources();
    bool IsEffectiveDarkMode() const;
    ThemePalette BuildPalette() const;
    void UpdateTitleBarTheme();
    ID2D1Bitmap* GetOrUploadThumb(const std::wstring& path);
    ID2D1Bitmap* GetOrBuildAmbientBlur(const std::wstring& path);
    Microsoft::WRL::ComPtr<ID2D1Bitmap> BuildRegionBackdropBlur(const RECT& region);

    Microsoft::WRL::ComPtr<IDWriteTextFormat> CreateTextFormat(
        float sizePx, DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL,
        DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
        DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
        bool ellipsis = false);

    void DrawText(const std::wstring& text, const D2D1_RECT_F& rect, D2D1_COLOR_F color,
                  float sizePx, DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL,
                  DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
                  DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                  bool ellipsis = false);

    void DrawVectorIcon(IconKind kind, const D2D1_RECT_F& r, D2D1_COLOR_F color, float strokeWidth = 1.7f);
    void DrawCardWithShadow(const D2D1_RECT_F& r, float radius, D2D1_COLOR_F fill, D2D1_COLOR_F border,
                            const ThemePalette& pal, float borderWidth = 1.0f);
    void DrawButton(const D2D1_RECT_F& r, const wchar_t* text, IconKind icon, bool hasIcon,
                    bool primary, bool hovered, bool active, const ThemePalette& pal,
                    ControlHit::Kind kind, int param = 0, float fontSize = 12.5f);
    void DrawToggleRow(float x, float y, float w, const wchar_t* title, const wchar_t* desc,
                       bool checked, bool hovered, const ThemePalette& pal, ControlHit::Kind kind);

    void Paint(HDC targetHdc = nullptr);
    void PaintNavSidebar(const ThemePalette& pal, float navW, float bodyH);
    void PaintWallpapersPage(const ThemePalette& pal, const RECT& area);
    void PaintWidgetsPage(const ThemePalette& pal, const RECT& area);
    void PaintSettingsPage(const ThemePalette& pal, const RECT& area);
    void PaintGuidePage(const ThemePalette& pal, const RECT& area);
    void PaintBottomPlayerBar(const ThemePalette& pal, float cw, float barTop, float barH);
    void PaintToast(const ThemePalette& pal, float cw, float barTop);
    void DrawSliderRow(float x, float y, float w, const wchar_t* label, const wchar_t* valueText,
                       float normVal, const ThemePalette& pal, ControlHit::Kind kind, RECT& outTrackRect);

    int HitTest(POINT pt, ControlHit& outHit) const;
    void UpdateVolumeFromMouseX(int x);
    int Dpi(int px) const { return MulDiv(px, m_dpi, 96); }
    float DpiF(float px) const { return px * (static_cast<float>(m_dpi) / 96.0f); }

    void ShowManagerWindow();
    void HideToTray(bool showHint);

    HINSTANCE m_hInstance = nullptr;
    HWND m_hwnd = nullptr;
    HICON m_iconLarge = nullptr;
    HICON m_iconSmall = nullptr;
    HCURSOR m_cursorArrow = nullptr;
    HCURSOR m_cursorHand = nullptr;
    UINT m_dpi = 96;
    UINT m_msgTaskbarCreated = 0;

    // Direct2D & DirectWrite
    Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;
    Microsoft::WRL::ComPtr<ID2D1DCRenderTarget> m_rt;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> m_brush;
    std::unordered_map<std::wstring, Microsoft::WRL::ComPtr<ID2D1Bitmap>> m_d2dThumbs;
    std::wstring m_ambientBlurPath;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> m_ambientBlurBmp;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> m_noiseBmp;
    std::wstring m_uiSigPngPath;
    int m_uiSigPngW = 0;
    int m_uiSigPngH = 0;
    std::vector<uint8_t> m_uiSigPngPbgra;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> m_uiSigPngBmp;
    HDC m_memDc = nullptr;
    HBITMAP m_memBmp = nullptr;
    HBITMAP m_memOldBmp = nullptr;
    uint8_t* m_memBits = nullptr;
    int m_memW = 0;
    int m_memH = 0;

    AppConfig m_cfg;
    DesktopHost m_desktopHost;
    VideoEngine m_videoEngine;
    SmartPauseMonitor m_smartPause;
    SmartPauseState m_lastSmartState;

    bool m_trayCreated = false;
    bool m_shownTrayHint = false;
    bool m_shuttingDown = false;
    int m_themeOverride = -1;
    ULONGLONG m_lastRotateTick = 0;

    PageTab m_activeTab = PageTab::Wallpapers;
    int m_scrollY[4] = {0, 0, 0, 0};
    int m_maxScrollY[4] = {0, 0, 0, 0};
    RECT m_volumeTrackRect{};
    RECT m_sliderRects[5]{}; // ClockScale, ClockOpacity, SigScale, SigOpacity, SigRotation
    RECT m_previewCanvasRect{};
    bool m_draggingVolume = false;
    ControlHit::Kind m_activeDragKind = ControlHit::Kind::None;
    POINT m_dragLastPt{};
    double m_dragStartXPct = 0.0;
    double m_dragStartYPct = 0.0;
    int m_hoverIndex = -1;
    std::vector<ControlHit> m_hits;

    std::wstring m_toastText;
    ULONGLONG m_toastExpireTick = 0;

    // Async thumbnail loading (CPU BGRA cache)
    std::mutex m_thumbMutex;
    std::unordered_map<std::wstring, ThumbPixels> m_thumbPixels;
    std::vector<std::wstring> m_thumbQueue;
    std::unordered_map<std::wstring, bool> m_thumbPending;
    HANDLE m_thumbThread = nullptr;
    HANDLE m_thumbEvent = nullptr;
    bool m_thumbStop = false;
};
