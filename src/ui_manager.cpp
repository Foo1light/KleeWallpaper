#include "ui_manager.h"
#include "resource.h"
#include <commdlg.h>
#include <dwmapi.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cwchar>

using Microsoft::WRL::ComPtr;

const wchar_t* UIManager::kWindowClassName = L"KleeWallpaper_ManagerWindow";

namespace {

enum TrayMenuId {
    IDM_OPEN_UI = 1001,
    IDM_TOGGLE_PAUSE = 1002,
    IDM_TOGGLE_MUTE = 1003,
    IDM_NEXT_WALLPAPER = 1004,
    IDM_TOGGLE_FULLSCREEN_PAUSE = 1005,
    IDM_TOGGLE_AUTOSTART = 1006,
    IDM_EXIT_APP = 1007
};

enum TimerId {
    TIMER_SMART_PAUSE = 1,
    TIMER_UI_REFRESH = 2,
    TIMER_TOAST = 3
};

inline D2D1_COLOR_F Rgba(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

std::wstring FormatFileSize(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return L"文件不存在";
    }
    ULONGLONG bytes = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    wchar_t buf[64]{};
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        swprintf_s(buf, L"%.1f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    } else {
        swprintf_s(buf, L"%.0f MB", bytes / (1024.0 * 1024.0));
    }
    return buf;
}

std::wstring GetFileNameNoExt(const std::wstring& path) {
    const wchar_t* name = PathFindFileNameW(path.c_str());
    if (!name) return path;
    std::wstring res = name;
    size_t dot = res.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        res.resize(dot);
    }
    return res;
}

bool ExtractBitmapPixels(HBITMAP hBmp, int& outW, int& outH, std::vector<uint8_t>& outBgra) {
    if (!hBmp) return false;
    BITMAP bm{};
    if (!GetObjectW(hBmp, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight <= 0) {
        return false;
    }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = bm.bmWidth;
    bi.bmiHeader.biHeight = -bm.bmHeight;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    outW = bm.bmWidth;
    outH = bm.bmHeight;
    outBgra.resize(static_cast<size_t>(outW) * outH * 4);

    HDC hdc = GetDC(nullptr);
    int res = GetDIBits(hdc, hBmp, 0, static_cast<UINT>(outH), outBgra.data(), &bi, DIB_RGB_COLORS);
    ReleaseDC(nullptr, hdc);
    if (res == 0) {
        outBgra.clear();
        return false;
    }
    for (size_t i = 3; i < outBgra.size(); i += 4) {
        outBgra[i] = 255;
    }
    return true;
}

// Fast 3-pass separable box blur (converges to Gaussian blur, O(W*H) independent of radius)
void BoxBlurH(const uint8_t* src, uint8_t* dst, int w, int h, int r) {
    int div = 2 * r + 1;
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = src + static_cast<size_t>(y) * w * 4;
        uint8_t* out = dst + static_cast<size_t>(y) * w * 4;
        int sb = 0, sg = 0, sr = 0;
        for (int k = -r; k <= r; ++k) {
            int cx = std::clamp(k, 0, w - 1);
            sb += row[cx * 4 + 0];
            sg += row[cx * 4 + 1];
            sr += row[cx * 4 + 2];
        }
        for (int x = 0; x < w; ++x) {
            out[x * 4 + 0] = static_cast<uint8_t>(sb / div);
            out[x * 4 + 1] = static_cast<uint8_t>(sg / div);
            out[x * 4 + 2] = static_cast<uint8_t>(sr / div);
            out[x * 4 + 3] = 255;

            int addX = std::clamp(x + r + 1, 0, w - 1);
            int remX = std::clamp(x - r, 0, w - 1);
            sb += row[addX * 4 + 0] - row[remX * 4 + 0];
            sg += row[addX * 4 + 1] - row[remX * 4 + 1];
            sr += row[addX * 4 + 2] - row[remX * 4 + 2];
        }
    }
}

void BoxBlurV(const uint8_t* src, uint8_t* dst, int w, int h, int r) {
    int div = 2 * r + 1;
    int stride = w * 4;
    for (int x = 0; x < w; ++x) {
        int sb = 0, sg = 0, sr = 0;
        for (int k = -r; k <= r; ++k) {
            int cy = std::clamp(k, 0, h - 1);
            const uint8_t* p = src + static_cast<size_t>(cy) * stride + x * 4;
            sb += p[0];
            sg += p[1];
            sr += p[2];
        }
        for (int y = 0; y < h; ++y) {
            uint8_t* o = dst + static_cast<size_t>(y) * stride + x * 4;
            o[0] = static_cast<uint8_t>(sb / div);
            o[1] = static_cast<uint8_t>(sg / div);
            o[2] = static_cast<uint8_t>(sr / div);
            o[3] = 255;

            int addY = std::clamp(y + r + 1, 0, h - 1);
            int remY = std::clamp(y - r, 0, h - 1);
            const uint8_t* pAdd = src + static_cast<size_t>(addY) * stride + x * 4;
            const uint8_t* pRem = src + static_cast<size_t>(remY) * stride + x * 4;
            sb += pAdd[0] - pRem[0];
            sg += pAdd[1] - pRem[1];
            sr += pAdd[2] - pRem[2];
        }
    }
}

void GaussianBlurBGRA(std::vector<uint8_t>& buf, int w, int h, int radius) {
    if (w <= 1 || h <= 1 || radius <= 0 || buf.size() < static_cast<size_t>(w) * h * 4) return;
    std::vector<uint8_t> tmp(buf.size());
    for (int pass = 0; pass < 3; ++pass) {
        BoxBlurH(buf.data(), tmp.data(), w, h, radius);
        BoxBlurV(tmp.data(), buf.data(), w, h, radius);
    }
}

} // namespace

UIManager::~UIManager() {
    Shutdown();
}

bool UIManager::Initialize(HINSTANCE hInstance, bool startMinimized, int initialTab, int themeOverride) {
    m_hInstance = hInstance;
    m_activeTab = static_cast<PageTab>(std::clamp(initialTab, 0, 3));
    m_themeOverride = themeOverride;

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), &m_d2dFactory))) {
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf())))) {
        return false;
    }

    m_cfg = ConfigManager::Load();
    if (m_themeOverride == 1) m_cfg.themeMode = ThemeMode::Light;
    else if (m_themeOverride == 2) m_cfg.themeMode = ThemeMode::Dark;

    m_lastRotateTick = GetTickCount64();

    m_iconLarge = static_cast<HICON>(LoadImageW(
        m_hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
    m_iconSmall = static_cast<HICON>(LoadImageW(
        m_hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
    m_cursorArrow = LoadCursorW(nullptr, IDC_ARROW);
    m_cursorHand = LoadCursorW(nullptr, IDC_HAND);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = m_hInstance;
    wc.hIcon = m_iconLarge;
    wc.hIconSm = m_iconSmall;
    wc.hCursor = m_cursorArrow;
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kWindowClassName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    m_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    int initW = 1040;
    int initH = 700;
    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);
    int posX = (screenW - initW) / 2;
    int posY = (screenH - initH) / 2;

    m_hwnd = CreateWindowExW(
        WS_EX_ACCEPTFILES,
        kWindowClassName,
        L"可莉壁纸",
        WS_OVERLAPPEDWINDOW,
        posX, posY, initW, initH,
        nullptr, nullptr, m_hInstance, this);

    if (!m_hwnd) return false;

    m_dpi = GetDpiForWindow(m_hwnd);
    if (m_dpi != 96) {
        int scaledW = Dpi(initW);
        int scaledH = Dpi(initH);
        SetWindowPos(m_hwnd, nullptr, (screenW - scaledW) / 2, (screenH - scaledH) / 2,
                     scaledW, scaledH, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    UpdateTitleBarTheme();
    CreateTrayIcon();

    m_thumbEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    m_thumbStop = false;
    m_thumbThread = CreateThread(nullptr, 0, ThumbWorkerProc, this, 0, nullptr);

    m_videoEngine.Initialize(m_hwnd, WM_APP_MEDIA_EVENT);
    m_videoEngine.SetVolume(m_cfg.volume);
    m_videoEngine.SetMuted(m_cfg.muted);
    m_videoEngine.SetPlaybackRate(m_cfg.playbackRatePct);
    m_videoEngine.SetScaleMode(m_cfg.scaleMode);
    SyncOverlayConfig();

    if (m_desktopHost.Initialize(m_hInstance, m_cfg.monitorMode)) {
        m_videoEngine.AttachOutputs(m_desktopHost.GetWindows());
    }

    m_smartPause.Initialize(m_hwnd);

    if (!m_cfg.currentVideo.empty()) {
        m_videoEngine.LoadVideo(m_cfg.currentVideo);
    }

    SetTimer(m_hwnd, TIMER_SMART_PAUSE, 500, nullptr);
    SetTimer(m_hwnd, TIMER_UI_REFRESH, 1500, nullptr);
    UpdateTrayTooltip();

    if (!(startMinimized || m_cfg.startMinimized)) {
        ShowManagerWindow();
    }

    return true;
}

int UIManager::RunMessageLoop() {
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void UIManager::Shutdown() {
    if (m_shuttingDown) return;
    m_shuttingDown = true;

    if (m_hwnd && IsWindow(m_hwnd)) {
        KillTimer(m_hwnd, TIMER_SMART_PAUSE);
        KillTimer(m_hwnd, TIMER_UI_REFRESH);
        KillTimer(m_hwnd, TIMER_TOAST);
    }

    m_smartPause.Shutdown();
    m_videoEngine.Shutdown();
    m_desktopHost.Destroy();
    RemoveTrayIcon();

    {
        std::lock_guard<std::mutex> lock(m_thumbMutex);
        m_thumbStop = true;
    }
    if (m_thumbEvent) SetEvent(m_thumbEvent);
    if (m_thumbThread) {
        WaitForSingleObject(m_thumbThread, 2000);
        CloseHandle(m_thumbThread);
        m_thumbThread = nullptr;
    }
    if (m_thumbEvent) {
        CloseHandle(m_thumbEvent);
        m_thumbEvent = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(m_thumbMutex);
        m_thumbPixels.clear();
        m_thumbQueue.clear();
    }

    DiscardDeviceResources();
    m_dwriteFactory.Reset();
    m_d2dFactory.Reset();

    if (m_iconLarge) { DestroyIcon(m_iconLarge); m_iconLarge = nullptr; }
    if (m_iconSmall) { DestroyIcon(m_iconSmall); m_iconSmall = nullptr; }
}

bool UIManager::IsEffectiveDarkMode() const {
    if (m_cfg.themeMode == ThemeMode::Dark) return true;
    if (m_cfg.themeMode == ThemeMode::Light) return false;
    return !ConfigManager::IsSystemLightTheme();
}

// Harmonious Morandi-Coral Editorial Palette (Soft Contrast + Atmospheric Glass)
UIManager::ThemePalette UIManager::BuildPalette() const {
    ThemePalette p;
    p.isDark = IsEffectiveDarkMode();
    if (p.isDark) {
        // Dusk Charcoal + Soft Slate + Deeper Moonlit Indigo (~12% deeper for stronger contrast & richness)
        p.bgCanvas     = Rgba(19, 21, 27);
        p.bgSidebar    = Rgba(24, 27, 34, 0.84f);
        p.bgPlayerBar  = Rgba(28, 31, 40, 0.56f);
        p.bgCard       = Rgba(32, 35, 44, 0.80f);
        p.bgCardHover  = Rgba(40, 44, 55, 0.88f);
        p.bgCardActive = Rgba(37, 42, 54, 0.86f);
        p.bgSubCard    = Rgba(39, 43, 54, 0.74f);
        p.bgBtn        = Rgba(41, 45, 57, 0.78f);
        p.bgBtnHover   = Rgba(51, 56, 70, 0.90f);
        p.border       = Rgba(255, 255, 255, 0.09f);
        p.borderHover  = Rgba(255, 255, 255, 0.20f);
        p.accentStart  = Rgba(78, 98, 150);            // Deeper Moonlit Slate-Indigo (-12% lightness)
        p.accentEnd    = Rgba(96, 118, 172);           // Rich Twilight Indigo
        p.accentTint   = Rgba(86, 108, 166, 0.20f);
        p.accentText   = Rgba(182, 198, 236);          // Crisp Silver-Blue on tinted pill
        p.textPrimary  = Rgba(235, 237, 242);
        p.textSecondary= Rgba(162, 168, 180);
        p.textMuted    = Rgba(114, 120, 134);
        p.shadow       = Rgba(0, 0, 0, 0.24f);
        p.statusGreen  = Rgba(88, 198, 146);
        p.statusAmber  = Rgba(228, 176, 88);
        p.statusRed    = Rgba(220, 102, 108);
    } else {
        // Warm Porcelain Linen + Frosted Ivory + Muted Terracotta-Rose
        p.bgCanvas     = Rgba(243, 239, 234);
        p.bgSidebar    = Rgba(247, 243, 238, 0.84f);
        p.bgPlayerBar  = Rgba(254, 252, 249, 0.62f);
        p.bgCard       = Rgba(255, 253, 250, 0.84f);
        p.bgCardHover  = Rgba(255, 255, 253, 0.94f);
        p.bgCardActive = Rgba(255, 247, 245, 0.92f);
        p.bgSubCard    = Rgba(239, 234, 227, 0.72f);
        p.bgBtn        = Rgba(252, 249, 245, 0.86f);
        p.bgBtnHover   = Rgba(242, 236, 229, 0.94f);
        p.border       = Rgba(182, 171, 160, 0.36f);
        p.borderHover  = Rgba(166, 152, 140, 0.56f);
        p.accentStart  = Rgba(198, 88, 72);            // Harmonious Muted Terracotta
        p.accentEnd    = Rgba(216, 118, 84);           // Soft Apricot-Amber
        p.accentTint   = Rgba(198, 88, 72, 0.12f);
        p.accentText   = Rgba(178, 68, 54);            // Soft Terracotta text on tinted pill
        p.textPrimary  = Rgba(46, 41, 39);             // Warm Deep Umber
        p.textSecondary= Rgba(112, 104, 99);
        p.textMuted    = Rgba(156, 147, 141);
        p.shadow       = Rgba(60, 45, 35, 0.04f);
        p.statusGreen  = Rgba(58, 150, 108);
        p.statusAmber  = Rgba(196, 134, 42);
        p.statusRed    = Rgba(190, 62, 54);
    }
    return p;
}

void UIManager::UpdateTitleBarTheme() {
    if (!m_hwnd) return;
    BOOL dark = IsEffectiveDarkMode() ? TRUE : FALSE;
    constexpr DWORD kDwmDarkMode = 20;
    constexpr DWORD kDwmDarkModePre20H1 = 19;
    if (FAILED(DwmSetWindowAttribute(m_hwnd, kDwmDarkMode, &dark, sizeof(dark)))) {
        DwmSetWindowAttribute(m_hwnd, kDwmDarkModePre20H1, &dark, sizeof(dark));
    }
}

bool UIManager::EnsureDeviceResources() {
    if (m_rt) return true;
    if (!m_d2dFactory || !m_hwnd) return false;

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);

    if (FAILED(m_d2dFactory->CreateDCRenderTarget(&props, &m_rt))) {
        return false;
    }

    m_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    m_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    m_rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &m_brush);

    // Build subtle 64x64 monochrome frosted acrylic micro-grain texture
    const int ns = 64;
    std::vector<uint8_t> noise(ns * ns * 4);
    uint32_t seed = 0x9E3779B9u;
    for (int i = 0; i < ns * ns; ++i) {
        seed = seed * 1664525u + 1013904223u;
        uint8_t v = static_cast<uint8_t>(110 + ((seed >> 24) & 0x3F));
        uint8_t a = static_cast<uint8_t>(6 + ((seed >> 16) & 0x07));
        noise[i * 4 + 0] = static_cast<uint8_t>((v * a) / 255);
        noise[i * 4 + 1] = static_cast<uint8_t>((v * a) / 255);
        noise[i * 4 + 2] = static_cast<uint8_t>((v * a) / 255);
        noise[i * 4 + 3] = a;
    }
    D2D1_BITMAP_PROPERTIES nbp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    m_rt->CreateBitmap(D2D1::SizeU(ns, ns), noise.data(), ns * 4, nbp, &m_noiseBmp);
    return true;
}

void UIManager::DiscardDeviceResources() {
    m_d2dThumbs.clear();
    m_uiSigPngBmp.Reset();
    m_ambientBlurBmp.Reset();
    m_ambientBlurPath.clear();
    m_noiseBmp.Reset();
    m_brush.Reset();
    m_rt.Reset();
    if (m_memDc) {
        if (m_memOldBmp) {
            SelectObject(m_memDc, m_memOldBmp);
            m_memOldBmp = nullptr;
        }
        if (m_memBmp) {
            DeleteObject(m_memBmp);
            m_memBmp = nullptr;
        }
        DeleteDC(m_memDc);
        m_memDc = nullptr;
    }
    m_memBits = nullptr;
    m_memW = 0;
    m_memH = 0;
}

ID2D1Bitmap* UIManager::GetOrBuildAmbientBlur(const std::wstring& path) {
    if (path.empty() || !m_rt) return nullptr;
    if (m_ambientBlurBmp && _wcsicmp(m_ambientBlurPath.c_str(), path.c_str()) == 0) {
        return m_ambientBlurBmp.Get();
    }

    ThumbPixels srcCopy;
    {
        std::lock_guard<std::mutex> lock(m_thumbMutex);
        auto it = m_thumbPixels.find(path);
        if (it == m_thumbPixels.end() || it->second.bgra.empty()) {
            return nullptr;
        }
        srcCopy = it->second;
    }

    const int dw = 160;
    const int dh = 90;
    std::vector<uint8_t> smallBuf(static_cast<size_t>(dw) * dh * 4);
    for (int y = 0; y < dh; ++y) {
        int sy = std::min(srcCopy.height - 1, (y * srcCopy.height) / dh);
        for (int x = 0; x < dw; ++x) {
            int sx = std::min(srcCopy.width - 1, (x * srcCopy.width) / dw);
            const uint8_t* sp = srcCopy.bgra.data() + (static_cast<size_t>(sy) * srcCopy.width + sx) * 4;
            uint8_t* dp = smallBuf.data() + (static_cast<size_t>(y) * dw + x) * 4;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp[3] = 255;
        }
    }
    GaussianBlurBGRA(smallBuf, dw, dh, 12);

    ComPtr<ID2D1Bitmap> bmp;
    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    if (SUCCEEDED(m_rt->CreateBitmap(D2D1::SizeU(dw, dh), smallBuf.data(), dw * 4, bp, &bmp)) && bmp) {
        m_ambientBlurPath = path;
        m_ambientBlurBmp = std::move(bmp);
        return m_ambientBlurBmp.Get();
    }
    return nullptr;
}

ComPtr<ID2D1Bitmap> UIManager::BuildRegionBackdropBlur(const RECT& region) {
    ComPtr<ID2D1Bitmap> bmp;
    if (!m_rt || !m_memBits || m_memW <= 0 || m_memH <= 0) return bmp;

    int rx = std::max(0L, region.left);
    int ry = std::max(0L, region.top);
    int rr = std::min(static_cast<LONG>(m_memW), region.right);
    int rb = std::min(static_cast<LONG>(m_memH), region.bottom);
    int rw = rr - rx;
    int rh = rb - ry;
    if (rw <= 8 || rh <= 8) return bmp;

    int dw = std::max(16, rw / 3);
    int dh = std::max(8, rh / 3);
    std::vector<uint8_t> smallBuf(static_cast<size_t>(dw) * dh * 4);
    for (int y = 0; y < dh; ++y) {
        int sy = ry + (y * rh) / dh;
        for (int x = 0; x < dw; ++x) {
            int sx = rx + (x * rw) / dw;
            const uint8_t* sp = m_memBits + (static_cast<size_t>(sy) * m_memW + sx) * 4;
            uint8_t* dp = smallBuf.data() + (static_cast<size_t>(y) * dw + x) * 4;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
            dp[3] = 255;
        }
    }
    GaussianBlurBGRA(smallBuf, dw, dh, 11);

    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    m_rt->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(dw), static_cast<UINT32>(dh)),
                       smallBuf.data(), static_cast<UINT32>(dw * 4), bp, &bmp);
    return bmp;
}

ID2D1Bitmap* UIManager::GetOrUploadThumb(const std::wstring& path) {
    auto it = m_d2dThumbs.find(path);
    if (it != m_d2dThumbs.end()) {
        return it->second.Get();
    }
    if (!m_rt) return nullptr;

    ThumbPixels pxCopy;
    {
        std::lock_guard<std::mutex> lock(m_thumbMutex);
        auto pIt = m_thumbPixels.find(path);
        if (pIt == m_thumbPixels.end() || pIt->second.bgra.empty()) {
            return nullptr;
        }
        pxCopy = pIt->second;
    }

    ComPtr<ID2D1Bitmap> bmp;
    D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
    HRESULT hr = m_rt->CreateBitmap(
        D2D1::SizeU(static_cast<UINT32>(pxCopy.width), static_cast<UINT32>(pxCopy.height)),
        pxCopy.bgra.data(),
        static_cast<UINT32>(pxCopy.width * 4),
        bp,
        &bmp);
    if (SUCCEEDED(hr) && bmp) {
        ID2D1Bitmap* raw = bmp.Get();
        m_d2dThumbs[path] = std::move(bmp);
        return raw;
    }
    return nullptr;
}

ComPtr<IDWriteTextFormat> UIManager::CreateTextFormat(
    float sizePx, DWRITE_FONT_WEIGHT weight,
    DWRITE_TEXT_ALIGNMENT align, DWRITE_PARAGRAPH_ALIGNMENT valign, bool ellipsis) {
    ComPtr<IDWriteTextFormat> fmt;
    if (!m_dwriteFactory) return fmt;
    m_dwriteFactory->CreateTextFormat(
        L"Microsoft YaHei UI",
        nullptr,
        weight,
        DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        DpiF(sizePx),
        L"zh-CN",
        &fmt);
    if (fmt) {
        fmt->SetTextAlignment(align);
        fmt->SetParagraphAlignment(valign);
        if (ellipsis) {
            fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> sign;
            if (SUCCEEDED(m_dwriteFactory->CreateEllipsisTrimmingSign(fmt.Get(), &sign)) && sign) {
                fmt->SetTrimming(&trim, sign.Get());
            }
        }
    }
    return fmt;
}

void UIManager::DrawText(const std::wstring& text, const D2D1_RECT_F& rect, D2D1_COLOR_F color,
                         float sizePx, DWRITE_FONT_WEIGHT weight,
                         DWRITE_TEXT_ALIGNMENT align, DWRITE_PARAGRAPH_ALIGNMENT valign, bool ellipsis) {
    if (!m_rt || !m_brush) return;
    auto fmt = CreateTextFormat(sizePx, weight, align, valign, ellipsis);
    if (!fmt) return;
    m_brush->SetColor(color);
    m_rt->DrawText(text.c_str(), static_cast<UINT32>(text.size()), fmt.Get(), rect, m_brush.Get());
}

void UIManager::DrawVectorIcon(IconKind kind, const D2D1_RECT_F& r, D2D1_COLOR_F color, float strokeWidth) {
    if (!m_rt || !m_brush || !m_d2dFactory) return;
    m_brush->SetColor(color);
    float cx = (r.left + r.right) * 0.5f;
    float cy = (r.top + r.bottom) * 0.5f;
    float w = r.right - r.left;
    float h = r.bottom - r.top;
    float s = std::min(w, h) * 0.5f;
    float sw = DpiF(strokeWidth);

    ComPtr<ID2D1StrokeStyle> roundStroke;
    D2D1_STROKE_STYLE_PROPERTIES ssp = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    m_d2dFactory->CreateStrokeStyle(ssp, nullptr, 0, &roundStroke);
    ID2D1StrokeStyle* st = roundStroke.Get();

    switch (kind) {
    case IconKind::Clover: {
        float off = s * 0.36f;
        float rad = s * 0.34f;
        const float angles[4] = {0.7854f, 2.3562f, 3.9270f, 5.4978f};
        for (int i = 0; i < 4; ++i) {
            float px = cx + off * std::cos(angles[i]);
            float py = cy - s * 0.05f + off * std::sin(angles[i]);
            m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), rad, rad), m_brush.Get());
        }
        m_rt->DrawLine(D2D1::Point2F(cx, cy + s * 0.1f), D2D1::Point2F(cx + s * 0.1f, cy + s * 0.85f), m_brush.Get(), sw, st);
        break;
    }
    case IconKind::Gallery: {
        float box = s * 0.62f;
        float gap = s * 0.18f;
        float rad = DpiF(1.8f);
        m_rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - box - gap * 0.5f, cy - box - gap * 0.5f, cx - gap * 0.5f, cy - gap * 0.5f), rad, rad), m_brush.Get(), sw, st);
        m_rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + gap * 0.5f, cy - box - gap * 0.5f, cx + box + gap * 0.5f, cy - gap * 0.5f), rad, rad), m_brush.Get(), sw, st);
        m_rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - box - gap * 0.5f, cy + gap * 0.5f, cx - gap * 0.5f, cy + box + gap * 0.5f), rad, rad), m_brush.Get(), sw, st);
        m_rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + gap * 0.5f, cy + gap * 0.5f, cx + box + gap * 0.5f, cy + box + gap * 0.5f), rad, rad), m_brush.Get(), sw, st);
        break;
    }
    case IconKind::Settings: {
        for (int i = -1; i <= 1; ++i) {
            float y = cy + i * s * 0.52f;
            m_rt->DrawLine(D2D1::Point2F(cx - s * 0.78f, y), D2D1::Point2F(cx + s * 0.78f, y), m_brush.Get(), sw, st);
            float kx = cx + (i == 0 ? s * 0.28f : -s * 0.25f);
            m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(kx, y), sw * 1.25f, sw * 1.25f), m_brush.Get());
        }
        break;
    }
    case IconKind::Guide: {
        m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.78f, s * 0.78f), m_brush.Get(), sw, st);
        m_rt->DrawLine(D2D1::Point2F(cx, cy - s * 0.1f), D2D1::Point2F(cx, cy + s * 0.36f), m_brush.Get(), sw, st);
        m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - s * 0.38f), sw * 0.6f, sw * 0.6f), m_brush.Get());
        break;
    }
    case IconKind::Sun: {
        float cr = s * 0.36f;
        m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), cr, cr), m_brush.Get(), sw, st);
        for (int i = 0; i < 8; ++i) {
            float a = i * 0.785398f;
            m_rt->DrawLine(
                D2D1::Point2F(cx + s * 0.56f * std::cos(a), cy + s * 0.56f * std::sin(a)),
                D2D1::Point2F(cx + s * 0.80f * std::cos(a), cy + s * 0.80f * std::sin(a)),
                m_brush.Get(), sw * 0.9f, st);
        }
        break;
    }
    case IconKind::Moon: {
        ComPtr<ID2D1EllipseGeometry> g1, g2;
        ComPtr<ID2D1PathGeometry> moon;
        float r1 = s * 0.72f;
        float r2 = s * 0.62f;
        if (SUCCEEDED(m_d2dFactory->CreateEllipseGeometry(D2D1::Ellipse({cx, cy}, r1, r1), &g1)) &&
            SUCCEEDED(m_d2dFactory->CreateEllipseGeometry(D2D1::Ellipse({cx + s * 0.42f, cy - s * 0.24f}, r2, r2), &g2)) &&
            SUCCEEDED(m_d2dFactory->CreatePathGeometry(&moon))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(moon->Open(&sink))) {
                g1->CombineWithGeometry(g2.Get(), D2D1_COMBINE_MODE_EXCLUDE, nullptr, sink.Get());
                sink->Close();
                m_rt->FillGeometry(moon.Get(), m_brush.Get());
            }
        }
        break;
    }
    case IconKind::AutoTheme: {
        m_rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), s * 0.72f, s * 0.72f), m_brush.Get(), sw, st);
        ComPtr<ID2D1PathGeometry> path;
        if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&path))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(path->Open(&sink))) {
                float r1 = s * 0.70f;
                sink->BeginFigure(D2D1::Point2F(cx, cy - r1), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx, cy + r1), D2D1::SizeF(r1, r1), 0, D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                m_rt->FillGeometry(path.Get(), m_brush.Get());
            }
        }
        break;
    }
    case IconKind::Play: {
        ComPtr<ID2D1PathGeometry> path;
        if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&path))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(path->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx - s * 0.42f, cy - s * 0.62f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx + s * 0.62f, cy));
                sink->AddLine(D2D1::Point2F(cx - s * 0.42f, cy + s * 0.62f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                m_rt->FillGeometry(path.Get(), m_brush.Get());
            }
        }
        break;
    }
    case IconKind::Pause: {
        float barW = std::max(DpiF(2.5f), s * 0.30f);
        float barH = s * 1.12f;
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - s * 0.46f, cy - barH * 0.5f, cx - s * 0.46f + barW, cy + barH * 0.5f), 1.5f, 1.5f), m_brush.Get());
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + s * 0.46f - barW, cy - barH * 0.5f, cx + s * 0.46f, cy + barH * 0.5f), 1.5f, 1.5f), m_brush.Get());
        break;
    }
    case IconKind::Prev: {
        m_rt->DrawLine(D2D1::Point2F(cx - s * 0.58f, cy - s * 0.55f), D2D1::Point2F(cx - s * 0.58f, cy + s * 0.55f), m_brush.Get(), sw * 1.05f, st);
        ComPtr<ID2D1PathGeometry> path;
        if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&path))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(path->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx + s * 0.55f, cy - s * 0.55f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx - s * 0.36f, cy));
                sink->AddLine(D2D1::Point2F(cx + s * 0.55f, cy + s * 0.55f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                m_rt->FillGeometry(path.Get(), m_brush.Get());
            }
        }
        break;
    }
    case IconKind::Next: {
        m_rt->DrawLine(D2D1::Point2F(cx + s * 0.58f, cy - s * 0.55f), D2D1::Point2F(cx + s * 0.58f, cy + s * 0.55f), m_brush.Get(), sw * 1.05f, st);
        ComPtr<ID2D1PathGeometry> path;
        if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&path))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(path->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx - s * 0.55f, cy - s * 0.55f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx + s * 0.36f, cy));
                sink->AddLine(D2D1::Point2F(cx - s * 0.55f, cy + s * 0.55f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                m_rt->FillGeometry(path.Get(), m_brush.Get());
            }
        }
        break;
    }
    case IconKind::VolumeOn:
    case IconKind::VolumeMuted: {
        ComPtr<ID2D1PathGeometry> path;
        if (SUCCEEDED(m_d2dFactory->CreatePathGeometry(&path))) {
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(path->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx - s * 0.72f, cy - s * 0.28f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx - s * 0.36f, cy - s * 0.28f));
                sink->AddLine(D2D1::Point2F(cx + s * 0.08f, cy - s * 0.65f));
                sink->AddLine(D2D1::Point2F(cx + s * 0.08f, cy + s * 0.65f));
                sink->AddLine(D2D1::Point2F(cx - s * 0.36f, cy + s * 0.28f));
                sink->AddLine(D2D1::Point2F(cx - s * 0.72f, cy + s * 0.28f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                m_rt->FillGeometry(path.Get(), m_brush.Get());
            }
        }
        if (kind == IconKind::VolumeOn) {
            m_rt->DrawLine(D2D1::Point2F(cx + s * 0.34f, cy - s * 0.30f), D2D1::Point2F(cx + s * 0.44f, cy), m_brush.Get(), sw, st);
            m_rt->DrawLine(D2D1::Point2F(cx + s * 0.44f, cy), D2D1::Point2F(cx + s * 0.34f, cy + s * 0.30f), m_brush.Get(), sw, st);
            m_rt->DrawLine(D2D1::Point2F(cx + s * 0.60f, cy - s * 0.52f), D2D1::Point2F(cx + s * 0.76f, cy), m_brush.Get(), sw, st);
            m_rt->DrawLine(D2D1::Point2F(cx + s * 0.76f, cy), D2D1::Point2F(cx + s * 0.60f, cy + s * 0.52f), m_brush.Get(), sw, st);
        } else {
            m_rt->DrawLine(D2D1::Point2F(cx + s * 0.32f, cy - s * 0.28f), D2D1::Point2F(cx + s * 0.76f, cy + s * 0.28f), m_brush.Get(), sw, st);
            m_rt->DrawLine(D2D1::Point2F(cx + s * 0.76f, cy - s * 0.28f), D2D1::Point2F(cx + s * 0.32f, cy + s * 0.28f), m_brush.Get(), sw, st);
        }
        break;
    }
    case IconKind::Folder: {
        D2D1_ROUNDED_RECT fr = D2D1::RoundedRect(D2D1::RectF(cx - s * 0.76f, cy - s * 0.40f, cx + s * 0.76f, cy + s * 0.60f), DpiF(2.0f), DpiF(2.0f));
        m_rt->DrawRoundedRectangle(fr, m_brush.Get(), sw, st);
        m_rt->DrawLine(D2D1::Point2F(cx - s * 0.74f, cy - s * 0.40f), D2D1::Point2F(cx - s * 0.16f, cy - s * 0.62f), m_brush.Get(), sw, st);
        break;
    }
    case IconKind::Close: {
        float d = s * 0.50f;
        m_rt->DrawLine(D2D1::Point2F(cx - d, cy - d), D2D1::Point2F(cx + d, cy + d), m_brush.Get(), sw, st);
        m_rt->DrawLine(D2D1::Point2F(cx + d, cy - d), D2D1::Point2F(cx - d, cy + d), m_brush.Get(), sw, st);
        break;
    }
    case IconKind::Plus: {
        float d = s * 0.58f;
        m_rt->DrawLine(D2D1::Point2F(cx - d, cy), D2D1::Point2F(cx + d, cy), m_brush.Get(), sw, st);
        m_rt->DrawLine(D2D1::Point2F(cx, cy - d), D2D1::Point2F(cx, cy + d), m_brush.Get(), sw, st);
        break;
    }
    }
}

// AniFlow Card: clean 1px border, architectural 1px bottom hairline shadow
void UIManager::DrawCardWithShadow(const D2D1_RECT_F& r, float radius, D2D1_COLOR_F fill, D2D1_COLOR_F border,
                                   const ThemePalette& pal, float borderWidth) {
    if (!m_rt || !m_brush) return;
    if (!pal.isDark) {
        D2D1_RECT_F sh = {r.left, r.top + DpiF(1), r.right, r.bottom + DpiF(1)};
        m_brush->SetColor(pal.shadow);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(sh, radius, radius), m_brush.Get());
    }
    m_brush->SetColor(fill);
    m_rt->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), m_brush.Get());

    m_brush->SetColor(border);
    m_rt->DrawRoundedRectangle(D2D1::RoundedRect(r, radius, radius), m_brush.Get(), borderWidth);
}

// AniFlow Button: solid ink primary or crisp bordered secondary/ghost, no loud gradients
void UIManager::DrawButton(const D2D1_RECT_F& r, const wchar_t* text, IconKind icon, bool hasIcon,
                           bool primary, bool hovered, bool active, const ThemePalette& pal,
                           ControlHit::Kind kind, int param, float fontSize) {
    if (!m_rt || !m_brush) return;
    float rad = DpiF(8);

    D2D1_COLOR_F bg{};
    D2D1_COLOR_F bd{};
    D2D1_COLOR_F fg{};
    bool drawBorder = true;

    if (primary) {
        auto lift = [](D2D1_COLOR_F c, float d) {
            return D2D1::ColorF(std::min(1.0f, c.r + d), std::min(1.0f, c.g + d), std::min(1.0f, c.b + d), c.a);
        };
        D2D1_COLOR_F c1 = hovered ? lift(pal.accentStart, 0.06f) : pal.accentStart;
        D2D1_COLOR_F c2 = hovered ? lift(pal.accentEnd, 0.06f) : pal.accentEnd;
        D2D1_GRADIENT_STOP stops[2] = {{0.0f, c1}, {1.0f, c2}};
        ComPtr<ID2D1GradientStopCollection> sc;
        m_rt->CreateGradientStopCollection(stops, 2, &sc);
        ComPtr<ID2D1LinearGradientBrush> grad;
        if (sc && SUCCEEDED(m_rt->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties({r.left, r.top}, {r.right, r.bottom}),
                sc.Get(), &grad))) {
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), grad.Get());
        } else {
            m_brush->SetColor(c1);
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), m_brush.Get());
        }
        fg = Rgba(255, 252, 249);
        drawBorder = false;
    } else if (active) {
        bg = pal.accentTint;
        bd = D2D1::ColorF(pal.accentStart.r, pal.accentStart.g, pal.accentStart.b, 0.48f);
        fg = pal.accentText;
        m_brush->SetColor(bg);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), m_brush.Get());
    } else {
        bg = hovered ? pal.bgBtnHover : pal.bgBtn;
        bd = hovered ? pal.borderHover : pal.border;
        fg = pal.textPrimary;
        m_brush->SetColor(bg);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), m_brush.Get());
    }

    if (drawBorder) {
        m_brush->SetColor(bd);
        m_rt->DrawRoundedRectangle(D2D1::RoundedRect(r, rad, rad), m_brush.Get(), 1.0f);
    }

    DWRITE_FONT_WEIGHT fw = (primary || active) ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_MEDIUM;

    if (hasIcon && (!text || !*text)) {
        float sz = DpiF(13.5f);
        float cx = (r.left + r.right) * 0.5f;
        float cy = (r.top + r.bottom) * 0.5f;
        DrawVectorIcon(icon, {cx - sz * 0.5f, cy - sz * 0.5f, cx + sz * 0.5f, cy + sz * 0.5f}, fg, 1.6f);
    } else if (hasIcon) {
        float iconSz = DpiF(13);
        float gap = DpiF(6);
        float textW = 0.0f;
        auto fmt = CreateTextFormat(fontSize, fw, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
        if (fmt && m_dwriteFactory) {
            ComPtr<IDWriteTextLayout> layout;
            float maxW = std::max(10.0f, (r.right - r.left) - iconSz - gap - DpiF(12));
            if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(text, static_cast<UINT32>(wcslen(text)), fmt.Get(), maxW, r.bottom - r.top, &layout)) && layout) {
                DWRITE_TEXT_METRICS tm{};
                if (SUCCEEDED(layout->GetMetrics(&tm))) {
                    textW = tm.widthIncludingTrailingWhitespace;
                }
            }
        }
        float totalW = iconSz + gap + textW;
        float startX = std::max(r.left + DpiF(8), ((r.left + r.right) - totalW) * 0.5f);
        float cy = (r.top + r.bottom) * 0.5f;
        DrawVectorIcon(icon, {startX, cy - iconSz * 0.5f, startX + iconSz, cy + iconSz * 0.5f}, fg, 1.6f);
        D2D1_RECT_F txtR = {startX + iconSz + gap, r.top, r.right - DpiF(6), r.bottom};
        DrawText(text, txtR, fg, fontSize, fw, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    } else if (text && *text) {
        DrawText(text, r, fg, fontSize, fw, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    }

    ControlHit hit;
    hit.kind = kind;
    hit.param = param;
    hit.rect = {static_cast<LONG>(r.left), static_cast<LONG>(r.top),
                static_cast<LONG>(r.right), static_cast<LONG>(r.bottom)};
    m_hits.push_back(hit);
}

void UIManager::DrawToggleRow(float x, float y, float w, const wchar_t* title, const wchar_t* desc,
                              bool checked, bool hovered, const ThemePalette& pal, ControlHit::Kind kind) {
    float rowH = DpiF(58);
    if (hovered) {
        m_brush->SetColor(pal.bgCardHover);
        m_rt->FillRectangle({x + DpiF(1), y + DpiF(1), x + w - DpiF(1), y + rowH - DpiF(1)}, m_brush.Get());
    }

    float swW = DpiF(40);
    float swH = DpiF(22);
    float textW = w - swW - DpiF(52);
    DrawText(title, {x + DpiF(20), y + DpiF(9), x + DpiF(20) + textW, y + DpiF(29)},
             pal.textPrimary, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    DrawText(desc, {x + DpiF(20), y + DpiF(31), x + DpiF(20) + textW, y + DpiF(50)},
             pal.textSecondary, 11.5f, DWRITE_FONT_WEIGHT_NORMAL,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);

    float sx = x + w - swW - DpiF(20);
    float sy = y + (rowH - swH) * 0.5f;
    m_brush->SetColor(checked ? pal.accentStart : (pal.isDark ? Rgba(58, 58, 58) : Rgba(214, 214, 210)));
    m_rt->FillRoundedRectangle(D2D1::RoundedRect({sx, sy, sx + swW, sy + swH}, swH * 0.5f, swH * 0.5f), m_brush.Get());

    float knobR = DpiF(8);
    float knobCx = checked ? (sx + swW - DpiF(11)) : (sx + DpiF(11));
    float knobCy = sy + swH * 0.5f;
    m_brush->SetColor(D2D1::ColorF(1, 0.99f, 0.98f, 1));
    m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), knobR, knobR), m_brush.Get());

    ControlHit hit;
    hit.kind = kind;
    hit.rect = {static_cast<LONG>(x), static_cast<LONG>(y),
                static_cast<LONG>(x + w), static_cast<LONG>(y + rowH)};
    m_hits.push_back(hit);
}

void UIManager::PaintNavSidebar(const ThemePalette& pal, float navW, float bodyH) {
    m_brush->SetColor(pal.bgSidebar);
    m_rt->FillRectangle({0, 0, navW, bodyH}, m_brush.Get());
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({navW, 0}, {navW, bodyH}, m_brush.Get(), 1.0f);

    float pad = DpiF(18);
    float itemW = navW - pad * 2.0f;

    // AniFlow-style Sidebar Header (border-b border-border px-5 py-4)
    float headH = DpiF(68);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({0, headH}, {navW, headH}, m_brush.Get(), 1.0f);

    D2D1_RECT_F badgeR = {pad, DpiF(18), pad + DpiF(32), DpiF(50)};
    D2D1_GRADIENT_STOP stops[2] = {{0.0f, pal.accentStart}, {1.0f, pal.accentEnd}};
    ComPtr<ID2D1GradientStopCollection> sc;
    m_rt->CreateGradientStopCollection(stops, 2, &sc);
    ComPtr<ID2D1LinearGradientBrush> grad;
    if (sc && SUCCEEDED(m_rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties({badgeR.left, badgeR.top}, {badgeR.right, badgeR.bottom}),
            sc.Get(), &grad))) {
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(badgeR, DpiF(8), DpiF(8)), grad.Get());
    } else {
        m_brush->SetColor(pal.accentStart);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(badgeR, DpiF(8), DpiF(8)), m_brush.Get());
    }
    DrawVectorIcon(IconKind::Clover, {badgeR.left + DpiF(6), badgeR.top + DpiF(6), badgeR.right - DpiF(6), badgeR.bottom - DpiF(6)},
                   Rgba(255, 249, 240), 1.7f);

    DrawText(L"可莉壁纸", {pad + DpiF(42), DpiF(15), navW - pad, DpiF(35)},
             pal.textPrimary, 14.5f, DWRITE_FONT_WEIGHT_BOLD);

    D2D1_COLOR_F dotCol = pal.statusGreen;
    std::wstring stText = L"硬件加速中";
    if (!m_videoEngine.GetLastErrorText().empty()) {
        dotCol = pal.statusRed;
        stText = L"解码受限";
    } else if (m_cfg.currentVideo.empty()) {
        dotCol = pal.textMuted;
        stText = L"等待选择壁纸";
    } else if (m_videoEngine.IsUserPaused()) {
        dotCol = pal.textMuted;
        stText = L"已手动暂停";
    } else if (m_videoEngine.IsSmartPaused()) {
        dotCol = pal.statusAmber;
        stText = L"智能暂停省电";
    }

    m_brush->SetColor(dotCol);
    m_rt->FillEllipse(D2D1::Ellipse({pad + DpiF(46), DpiF(44)}, DpiF(3.5f), DpiF(3.5f)), m_brush.Get());
    DrawText(stText, {pad + DpiF(54), DpiF(35), navW - pad, DpiF(53)},
             pal.textSecondary, 11.5f, DWRITE_FONT_WEIGHT_NORMAL,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);

    // Grouped Navigation (just like AniFlow sidebar.tsx)
    float navY = headH + DpiF(18);
    DrawText(L"壁纸库", {pad + DpiF(6), navY, navW - pad, navY + DpiF(16)},
             pal.textMuted, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    navY += DpiF(20);

    const wchar_t* tabNames[4] = {L"我的壁纸", L"桌面组件", L"播放与外观", L"新手指南"};
    const IconKind tabIcons[4] = {IconKind::Gallery, IconKind::Clover, IconKind::Settings, IconKind::Guide};
    float itemH = DpiF(36);

    for (int i = 0; i < 4; ++i) {
        if (i == 1) {
            navY += DpiF(14);
            DrawText(L"个性与设置", {pad + DpiF(6), navY, navW - pad, navY + DpiF(16)},
                     pal.textMuted, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            navY += DpiF(20);
        }

        D2D1_RECT_F itemR = {pad, navY, pad + itemW, navY + itemH};
        bool active = (static_cast<int>(m_activeTab) == i);
        bool hovered = (m_hoverIndex == static_cast<int>(m_hits.size()));

        if (active) {
            m_brush->SetColor(pal.accentTint);
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(itemR, DpiF(8), DpiF(8)), m_brush.Get());
            m_brush->SetColor(pal.accentStart);
            m_rt->FillRoundedRectangle(D2D1::RoundedRect({itemR.left + DpiF(3), itemR.top + DpiF(9), itemR.left + DpiF(6.5f), itemR.bottom - DpiF(9)}, DpiF(1.75f), DpiF(1.75f)), m_brush.Get());
        } else if (hovered) {
            m_brush->SetColor(pal.bgBtnHover);
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(itemR, DpiF(8), DpiF(8)), m_brush.Get());
        }

        D2D1_COLOR_F fg = active ? pal.accentText : pal.textPrimary;
        float icSz = DpiF(14);
        float cy = (itemR.top + itemR.bottom) * 0.5f;
        DrawVectorIcon(tabIcons[i], {itemR.left + DpiF(14), cy - icSz * 0.5f, itemR.left + DpiF(14) + icSz, cy + icSz * 0.5f},
                       active ? pal.accentStart : pal.textSecondary, 1.6f);

        DrawText(tabNames[i], {itemR.left + DpiF(36), itemR.top, itemR.right - (i == 0 ? DpiF(34) : DpiF(10)), itemR.bottom},
                 fg, 13.0f, active ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                 DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        if (i == 0) {
            wchar_t cntBuf[16]{};
            swprintf_s(cntBuf, L"%zu", m_cfg.playlist.size());
            DrawText(cntBuf, {itemR.right - DpiF(34), itemR.top, itemR.right - DpiF(10), itemR.bottom},
                     active ? pal.accentText : pal.textSecondary, 11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                     DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }

        ControlHit hit{ControlHit::Kind::NavTab, i,
                       {static_cast<LONG>(itemR.left), static_cast<LONG>(itemR.top),
                        static_cast<LONG>(itemR.right), static_cast<LONG>(itemR.bottom)}};
        m_hits.push_back(hit);
        navY += itemH + DpiF(4);
    }

    // Sidebar Bottom Footer (border-t border-border)
    float footTop = bodyH - DpiF(162);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({0, footTop}, {navW, footTop}, m_brush.Get(), 1.0f);

    float ty = footTop + DpiF(12);
    DrawText(L"主题模式", {pad, ty, pad + itemW, ty + DpiF(16)},
             pal.textMuted, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    float segY = ty + DpiF(20);
    float segW = (itemW - DpiF(8)) / 3.0f;
    const wchar_t* thLabels[3] = {L"自动", L"日间", L"夜间"};
    for (int i = 0; i < 3; ++i) {
        DrawButton({pad + i * (segW + DpiF(4)), segY, pad + i * (segW + DpiF(4)) + segW, segY + DpiF(26)},
                   thLabels[i], IconKind::AutoTheme, false, false,
                   m_hoverIndex == static_cast<int>(m_hits.size()),
                   static_cast<int>(m_cfg.themeMode) == i, pal,
                   ControlHit::Kind::ThemeOption, i, 11.5f);
    }

    PROCESS_MEMORY_COUNTERS pmc{};
    double memMb = 0.0;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        memMb = pmc.WorkingSetSize / (1024.0 * 1024.0);
    }
    wchar_t memBuf[64]{};
    swprintf_s(memBuf, L"内存 %.0f MB · 纯净无广", memMb);
    DrawText(memBuf, {pad, segY + DpiF(32), pad + itemW, segY + DpiF(48)},
             pal.textMuted, 11.0f);

    float btnY = segY + DpiF(54);
    float halfW = (itemW - DpiF(6)) * 0.5f;
    DrawButton({pad, btnY, pad + halfW, btnY + DpiF(28)}, L"收起托盘", IconKind::Close, false,
               false, m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
               ControlHit::Kind::BtnMinimizeTray, 0, 11.5f);
    DrawButton({pad + halfW + DpiF(6), btnY, pad + itemW, btnY + DpiF(28)}, L"彻底退出", IconKind::Close, false,
               false, m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
               ControlHit::Kind::BtnExitApp, 0, 11.5f);
}

void UIManager::PaintWallpapersPage(const ThemePalette& pal, const RECT& area) {
    float pad = DpiF(30);
    float left = area.left + pad;
    float right = area.right - pad;
    float top = area.top + DpiF(24);
    float usableW = right - left;

    // AniFlow PageHeader with bottom hairline divider
    DrawText(L"我的动态壁纸", {left, top, right - DpiF(240), top + DpiF(28)},
             pal.textPrimary, 20.0f, DWRITE_FONT_WEIGHT_BOLD);
    DrawText(L"点击卡片立即切换桌面背景，支持直接拖入 MP4 / MKV 视频或文件夹。",
             {left, top + DpiF(30), right - DpiF(240), top + DpiF(50)},
             pal.textSecondary, 12.5f);

    float btnAddW = DpiF(108);
    float btnDirW = DpiF(106);
    float btnH = DpiF(34);
    DrawButton({right - btnAddW - btnDirW - DpiF(8), top + DpiF(8), right - btnDirW - DpiF(8), top + DpiF(8) + btnH},
               L"添加视频", IconKind::Plus, true, true,
               m_hoverIndex == static_cast<int>(m_hits.size()), false, pal, ControlHit::Kind::BtnAddVideo, 0, 12.5f);
    DrawButton({right - btnDirW, top + DpiF(8), right, top + DpiF(8) + btnH},
               L"导入文件夹", IconKind::Folder, true, false,
               m_hoverIndex == static_cast<int>(m_hits.size()), false, pal, ControlHit::Kind::BtnAddFolder, 0, 12.5f);

    float headerBottom = top + DpiF(60);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({left, headerBottom}, {right, headerBottom}, m_brush.Get(), 1.0f);

    int barH = Dpi(92); // Floating frosted dock (64px) + bottom margin (14px) + clearance (14px)
    int gridTop = static_cast<int>(headerBottom + DpiF(20));
    int gridBottom = area.bottom;
    int gridVisBottom = area.bottom - barH;
    int gridH = gridVisBottom - gridTop;
    if (usableW <= DpiF(120) || gridH <= Dpi(80)) return;

    m_rt->PushAxisAlignedClip({left - DpiF(2), static_cast<float>(gridTop), right + DpiF(2), static_cast<float>(gridBottom)},
                              D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (m_cfg.playlist.empty()) {
        m_maxScrollY[0] = 0;
        m_scrollY[0] = 0;

        float heroH = std::min(DpiF(230), gridH * 0.56f);
        D2D1_RECT_F heroR = {left, static_cast<float>(gridTop), right, static_cast<float>(gridTop) + heroH};
        bool heroHover = (m_hoverIndex == static_cast<int>(m_hits.size()));

        m_brush->SetColor(heroHover ? pal.bgCardHover : pal.bgCard);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(heroR, DpiF(10), DpiF(10)), m_brush.Get());

        ComPtr<ID2D1StrokeStyle> dashStyle;
        D2D1_STROKE_STYLE_PROPERTIES dsp = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_DASH);
        m_d2dFactory->CreateStrokeStyle(dsp, nullptr, 0, &dashStyle);
        m_brush->SetColor(heroHover ? pal.accentStart : pal.borderHover);
        m_rt->DrawRoundedRectangle(D2D1::RoundedRect(heroR, DpiF(10), DpiF(10)), m_brush.Get(), 1.2f, dashStyle.Get());

        DrawText(L"拖入 MP4 / MKV 视频，立即设为动态壁纸",
                 {heroR.left + DpiF(20), heroR.top + heroH * 0.18f, heroR.right - DpiF(20), heroR.top + heroH * 0.36f},
                 pal.textPrimary, 16.0f, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        DrawText(L"支持 MP4、MKV、MOV、WMV、AVI、WEBM · 本地硬件解码、零广告、不卡游戏",
                 {heroR.left + DpiF(20), heroR.top + heroH * 0.38f, heroR.right - DpiF(20), heroR.top + heroH * 0.54f},
                 pal.textSecondary, 12.0f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        ControlHit dropHit{ControlHit::Kind::EmptyDropAdd, 0,
                           {static_cast<LONG>(heroR.left), static_cast<LONG>(heroR.top),
                            static_cast<LONG>(heroR.right), static_cast<LONG>(heroR.bottom)}};
        m_hits.push_back(dropHit);

        float ctaW = DpiF(132);
        float ctaX = (heroR.left + heroR.right) * 0.5f - ctaW - DpiF(7);
        float ctaY = heroR.top + heroH * 0.62f;
        DrawButton({ctaX, ctaY, ctaX + ctaW, ctaY + DpiF(34)}, L"选择视频文件", IconKind::Plus, true, true,
                   m_hoverIndex == static_cast<int>(m_hits.size()), false, pal, ControlHit::Kind::BtnAddVideo);
        DrawButton({ctaX + ctaW + DpiF(14), ctaY, ctaX + ctaW * 2 + DpiF(14), ctaY + DpiF(34)}, L"导入文件夹", IconKind::Folder, true, false,
                   m_hoverIndex == static_cast<int>(m_hits.size()), false, pal, ControlHit::Kind::BtnAddFolder);

        float stepTop = heroR.bottom + DpiF(16);
        float stepH = static_cast<float>(gridBottom) - stepTop;
        if (stepH >= DpiF(92)) {
            stepH = std::min(stepH, DpiF(118));
            float gap = DpiF(14);
            float sw = (usableW - gap * 2.0f) / 3.0f;
            const wchar_t* stepTitles[3] = {L"01 · 添加视频", L"02 · 点击应用", L"03 · 托盘运行"};
            const wchar_t* stepDescs[3] = {
                L"选择或拖入视频文件，列表自动持久化在同目录配置中。",
                L"点击卡片即刻铺满桌面；全屏运行游戏时自动暂停省电。",
                L"关闭窗口仅收起到右下角托盘，不占用前台界面显存。"
            };
            for (int i = 0; i < 3; ++i) {
                float sx = left + i * (sw + gap);
                D2D1_RECT_F sr = {sx, stepTop, sx + sw, stepTop + stepH};
                DrawCardWithShadow(sr, DpiF(8), pal.bgCard, pal.border, pal);
                DrawText(stepTitles[i], {sr.left + DpiF(16), sr.top + DpiF(14), sr.right - DpiF(16), sr.top + DpiF(34)},
                         pal.textPrimary, 13.0f, DWRITE_FONT_WEIGHT_BOLD);
                DrawText(stepDescs[i], {sr.left + DpiF(16), sr.top + DpiF(38), sr.right - DpiF(16), sr.bottom - DpiF(10)},
                         pal.textSecondary, 11.5f);
            }
        }
    } else {
        int gap = Dpi(16);
        int sbW = Dpi(6);
        int gridInnerW = static_cast<int>(usableW) - sbW - Dpi(6);
        int cols = std::max(2, gridInnerW / Dpi(235));
        int cardW = (gridInnerW - (cols - 1) * gap) / cols;
        int thumbH = (cardW * 9) / 16;
        int cardH = thumbH + Dpi(56);

        int rows = (static_cast<int>(m_cfg.playlist.size()) + cols - 1) / cols;
        int totalH = rows * cardH + std::max(0, rows - 1) * gap;
        m_maxScrollY[0] = std::max(0, totalH - gridH);
        m_scrollY[0] = std::clamp(m_scrollY[0], 0, m_maxScrollY[0]);

        for (int i = 0; i < static_cast<int>(m_cfg.playlist.size()); ++i) {
            int r = i / cols;
            int c = i % cols;
            int x = static_cast<int>(left) + c * (cardW + gap);
            int y = gridTop + r * (cardH + gap) - m_scrollY[0];
            if (y + cardH < gridTop || y > gridBottom) continue;

            const std::wstring& path = m_cfg.playlist[i];
            bool isActive = (_wcsicmp(path.c_str(), m_cfg.currentVideo.c_str()) == 0);
            int cardHitIdx = static_cast<int>(m_hits.size());
            bool cardHover = (m_hoverIndex == cardHitIdx);

            D2D1_RECT_F cardR = {static_cast<float>(x), static_cast<float>(y),
                                 static_cast<float>(x + cardW), static_cast<float>(y + cardH)};
            DrawCardWithShadow(cardR, DpiF(8),
                               cardHover ? pal.bgCardHover : pal.bgCard,
                               isActive ? pal.accentStart : (cardHover ? pal.borderHover : pal.border),
                               pal, isActive ? 1.8f : 1.0f);

            float inset = DpiF(4);
            D2D1_RECT_F thumbR = {cardR.left + inset, cardR.top + inset, cardR.right - inset, cardR.top + inset + thumbH - DpiF(4)};
            float thW = thumbR.right - thumbR.left;
            float thH = thumbR.bottom - thumbR.top;
            ID2D1Bitmap* bmp = GetOrUploadThumb(path);
            if (bmp) {
                D2D1_SIZE_F bmpSz = bmp->GetSize();
                ComPtr<ID2D1BitmapBrush> bmpBrush;
                D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
                    D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                D2D1_BRUSH_PROPERTIES bp = D2D1::BrushProperties(
                    1.0f,
                    D2D1::Matrix3x2F::Scale(thW / std::max(1.0f, bmpSz.width), thH / std::max(1.0f, bmpSz.height)) *
                    D2D1::Matrix3x2F::Translation(thumbR.left, thumbR.top));
                if (SUCCEEDED(m_rt->CreateBitmapBrush(bmp, &bbp, &bp, &bmpBrush)) && bmpBrush) {
                    m_rt->FillRoundedRectangle(D2D1::RoundedRect(thumbR, DpiF(5), DpiF(5)), bmpBrush.Get());
                }
            } else {
                m_brush->SetColor(pal.bgSubCard);
                m_rt->FillRoundedRectangle(D2D1::RoundedRect(thumbR, DpiF(5), DpiF(5)), m_brush.Get());
                DrawText(L"加载缩略图中...", thumbR, pal.textMuted, 11.5f,
                         DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }

            if (isActive) {
                D2D1_RECT_F tagR = {thumbR.left + DpiF(8), thumbR.top + DpiF(8), thumbR.left + DpiF(76), thumbR.top + DpiF(30)};
                // Frosted Gaussian glass pill over the thumbnail
                m_rt->Flush();
                RECT tagPx{static_cast<LONG>(tagR.left), static_cast<LONG>(tagR.top),
                           static_cast<LONG>(tagR.right), static_cast<LONG>(tagR.bottom)};
                if (auto tagBlur = BuildRegionBackdropBlur(tagPx)) {
                    ComPtr<ID2D1BitmapBrush> tbBrush;
                    D2D1_SIZE_F bsz = tagBlur->GetSize();
                    D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
                        D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    D2D1_BRUSH_PROPERTIES bp = D2D1::BrushProperties(
                        1.0f,
                        D2D1::Matrix3x2F::Scale((tagR.right - tagR.left) / std::max(1.0f, bsz.width),
                                                (tagR.bottom - tagR.top) / std::max(1.0f, bsz.height)) *
                        D2D1::Matrix3x2F::Translation(tagR.left, tagR.top));
                    if (SUCCEEDED(m_rt->CreateBitmapBrush(tagBlur.Get(), &bbp, &bp, &tbBrush)) && tbBrush) {
                        m_rt->FillRoundedRectangle(D2D1::RoundedRect(tagR, DpiF(11), DpiF(11)), tbBrush.Get());
                    }
                }
                m_brush->SetColor(pal.isDark ? Rgba(22, 24, 30, 0.56f) : Rgba(255, 252, 248, 0.68f));
                m_rt->FillRoundedRectangle(D2D1::RoundedRect(tagR, DpiF(11), DpiF(11)), m_brush.Get());
                m_brush->SetColor(pal.isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.65f));
                m_rt->DrawRoundedRectangle(D2D1::RoundedRect(tagR, DpiF(11), DpiF(11)), m_brush.Get(), 1.0f);
                m_brush->SetColor(pal.statusGreen);
                m_rt->FillEllipse(D2D1::Ellipse({tagR.left + DpiF(13), (tagR.top + tagR.bottom) * 0.5f}, DpiF(3.5f), DpiF(3.5f)), m_brush.Get());
                DrawText(L"使用中", {tagR.left + DpiF(18), tagR.top, tagR.right - DpiF(4), tagR.bottom},
                         pal.textPrimary, 11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                         DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            } else if (cardHover) {
                D2D1_RECT_F ovR = {thumbR.left, thumbR.bottom - DpiF(28), thumbR.right, thumbR.bottom};
                m_rt->Flush();
                RECT ovPx{static_cast<LONG>(ovR.left), static_cast<LONG>(ovR.top),
                          static_cast<LONG>(ovR.right), static_cast<LONG>(ovR.bottom)};
                if (auto ovBlur = BuildRegionBackdropBlur(ovPx)) {
                    m_rt->DrawBitmap(ovBlur.Get(), ovR);
                }
                m_brush->SetColor(Rgba(20, 18, 22, 0.45f));
                m_rt->FillRoundedRectangle(D2D1::RoundedRect(ovR, DpiF(4), DpiF(4)), m_brush.Get());
                DrawText(L"点击设为桌面壁纸", ovR, Rgba(255, 252, 248), 11.5f,
                         DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }

            std::wstring title = GetFileNameNoExt(path);
            std::wstring sizeTxt = FormatFileSize(path);
            float btnAreaW = DpiF(78);
            float footTop = static_cast<float>(y + thumbH + Dpi(5));
            DrawText(title, {cardR.left + DpiF(12), footTop, cardR.right - btnAreaW - DpiF(8), footTop + DpiF(20)},
                     pal.textPrimary, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
            DrawText(sizeTxt, {cardR.left + DpiF(12), footTop + DpiF(21), cardR.right - btnAreaW - DpiF(8), footTop + DpiF(39)},
                     pal.textSecondary, 11.0f, DWRITE_FONT_WEIGHT_NORMAL,
                     DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);

            ControlHit cardHit{ControlHit::Kind::CardSelect, i,
                               {x, std::max(gridTop, y), x + cardW, std::min(gridVisBottom, y + cardH)}};
            m_hits.push_back(cardHit);

            float locW = DpiF(40);
            float rmW = DpiF(24);
            float miniH = DpiF(24);
            float miniY = footTop + DpiF(8);
            float rmX = cardR.right - DpiF(10) - rmW;
            float locX = rmX - DpiF(5) - locW;

            if (miniY + miniH >= gridTop && miniY <= gridVisBottom) {
                DrawButton({locX, miniY, locX + locW, miniY + miniH}, L"定位", IconKind::Folder, false,
                           false, m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
                           ControlHit::Kind::CardOpenFolder, i, 11.0f);

                D2D1_RECT_F rmR = {rmX, miniY, rmX + rmW, miniY + miniH};
                bool rmHover = (m_hoverIndex == static_cast<int>(m_hits.size()));
                m_brush->SetColor(rmHover ? pal.statusRed : pal.bgBtn);
                m_rt->FillRoundedRectangle(D2D1::RoundedRect(rmR, DpiF(6), DpiF(6)), m_brush.Get());
                m_brush->SetColor(rmHover ? pal.statusRed : pal.border);
                m_rt->DrawRoundedRectangle(D2D1::RoundedRect(rmR, DpiF(6), DpiF(6)), m_brush.Get(), 1.0f);
                DrawVectorIcon(IconKind::Close, {rmR.left + DpiF(6), rmR.top + DpiF(6), rmR.right - DpiF(6), rmR.bottom - DpiF(6)},
                               rmHover ? D2D1::ColorF(1, 1, 1, 1) : pal.textSecondary, 1.5f);
                ControlHit rmHit{ControlHit::Kind::CardRemove, i,
                                 {static_cast<LONG>(rmR.left), static_cast<LONG>(rmR.top),
                                  static_cast<LONG>(rmR.right), static_cast<LONG>(rmR.bottom)}};
                m_hits.push_back(rmHit);
            }
        }

        if (m_maxScrollY[0] > 0) {
            float sbX = right - DpiF(5);
            float ratioVis = static_cast<float>(gridH) / static_cast<float>(totalH);
            float thumbSize = std::max(DpiF(28), gridH * ratioVis);
            float scrollFrac = static_cast<float>(m_scrollY[0]) / static_cast<float>(m_maxScrollY[0]);
            float thumbY = gridTop + scrollFrac * (gridH - thumbSize);
            m_brush->SetColor(pal.borderHover);
            m_rt->FillRoundedRectangle(D2D1::RoundedRect({sbX, thumbY, sbX + DpiF(5), thumbY + thumbSize}, DpiF(2.5f), DpiF(2.5f)), m_brush.Get());
        }
    }

    m_rt->PopAxisAlignedClip();
}

void UIManager::DrawSliderRow(float x, float y, float w, const wchar_t* label, const wchar_t* valueText,
                              float normVal, const ThemePalette& pal, ControlHit::Kind kind, RECT& outTrackRect) {
    float rowH = DpiF(38);
    float norm = std::clamp(normVal, 0.0f, 1.0f);

    DrawText(label, {x + DpiF(20), y, x + DpiF(156), y + rowH},
             pal.textPrimary, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    float trackLeft = x + DpiF(162);
    float trackRight = x + w - DpiF(92);
    float trackW = std::max(DpiF(40), trackRight - trackLeft);
    float cy = y + rowH * 0.5f;
    float trackH = DpiF(5);

    m_brush->SetColor(pal.isDark ? Rgba(56, 62, 76) : Rgba(222, 215, 208));
    m_rt->FillRoundedRectangle(D2D1::RoundedRect({trackLeft, cy - trackH * 0.5f, trackLeft + trackW, cy + trackH * 0.5f},
                                                 trackH * 0.5f, trackH * 0.5f), m_brush.Get());

    float thumbX = trackLeft + trackW * norm;
    m_brush->SetColor(pal.accentStart);
    m_rt->FillRoundedRectangle(D2D1::RoundedRect({trackLeft, cy - trackH * 0.5f, thumbX, cy + trackH * 0.5f},
                                                 trackH * 0.5f, trackH * 0.5f), m_brush.Get());

    bool hovered = (m_hoverIndex == static_cast<int>(m_hits.size())) || (m_activeDragKind == kind);
    float thumbR = hovered ? DpiF(7.5f) : DpiF(6.5f);
    m_brush->SetColor(Rgba(255, 253, 250));
    m_rt->FillEllipse(D2D1::Ellipse({thumbX, cy}, thumbR, thumbR), m_brush.Get());
    m_brush->SetColor(pal.accentStart);
    m_rt->DrawEllipse(D2D1::Ellipse({thumbX, cy}, thumbR, thumbR), m_brush.Get(), DpiF(1.8f));

    DrawText(valueText, {trackRight + DpiF(8), y, x + w - DpiF(20), y + rowH},
             pal.textSecondary, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
             DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    outTrackRect = {static_cast<LONG>(trackLeft), static_cast<LONG>(y),
                    static_cast<LONG>(trackLeft + trackW), static_cast<LONG>(y + rowH)};
    ControlHit hit;
    hit.kind = kind;
    hit.rect = {static_cast<LONG>(trackLeft - DpiF(8)), static_cast<LONG>(y + DpiF(2)),
                static_cast<LONG>(trackLeft + trackW + DpiF(8)), static_cast<LONG>(y + rowH - DpiF(2))};
    m_hits.push_back(hit);
}

void UIManager::PaintWidgetsPage(const ThemePalette& pal, const RECT& area) {
    float pad = DpiF(30);
    float availW = (area.right - area.left) - pad * 2.0f;
    float usableW = std::min(availW, DpiF(820));
    float left = area.left + pad + std::max(0.0f, (availW - usableW) * 0.5f);
    float right = left + usableW;
    float top = area.top + DpiF(24);

    // Header + Lock / Unlock Immersion Toggle Button
    DrawText(L"桌面自由组件", {left, top, right - DpiF(206), top + DpiF(28)},
             pal.textPrimary, 20.0f, DWRITE_FONT_WEIGHT_BOLD);
    DrawText(L"可在预览画布直接拖拽移动、缩放与旋转，调整好后点击锁定即可获得完全无打扰的沉浸桌面。",
             {left, top + DpiF(30), right - DpiF(206), top + DpiF(50)},
             pal.textSecondary, 12.0f, DWRITE_FONT_WEIGHT_NORMAL,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_NEAR, true);

    DrawButton({right - DpiF(196), top + DpiF(6), right, top + DpiF(42)},
               m_cfg.overlayLocked ? L"已锁定沉浸 · 点击解锁" : L"锁定组件 · 开启沉浸",
               IconKind::Clover, false,
               !m_cfg.overlayLocked,
               m_hoverIndex == static_cast<int>(m_hits.size()),
               m_cfg.overlayLocked,
               pal, ControlHit::Kind::BtnToggleOverlayLock, 0, 12.0f);

    float headerBottom = top + DpiF(60);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({left, headerBottom}, {right, headerBottom}, m_brush.Get(), 1.0f);

    int dockReserve = Dpi(92);
    int viewTop = static_cast<int>(headerBottom + DpiF(16));
    int viewBottom = area.bottom;
    int viewVisH = (area.bottom - dockReserve) - viewTop;
    if (usableW <= DpiF(180) || viewVisH <= Dpi(80)) return;

    float x = left;
    float w = usableW - DpiF(12);

    float canvasW = std::min(w - DpiF(32), DpiF(580));
    float canvasH = std::round(canvasW * 9.0f / 16.0f);
    float c0H = DpiF(54) + canvasH + DpiF(16);
    float c1H = DpiF(204);
    float c2H = DpiF(288);
    int totalH = static_cast<int>(c0H + DpiF(16) + c1H + DpiF(16) + c2H + DpiF(28));

    m_maxScrollY[1] = std::max(0, totalH - viewVisH);
    m_scrollY[1] = std::clamp(m_scrollY[1], 0, m_maxScrollY[1]);

    m_rt->PushAxisAlignedClip({left - DpiF(2), static_cast<float>(viewTop), left + usableW + DpiF(14), static_cast<float>(viewBottom)},
                              D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    float y = static_cast<float>(viewTop - m_scrollY[1]);

    // Card 0: Interactive 16:9 Live Preview Canvas
    DrawCardWithShadow({x, y, x + w, y + c0H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"桌面实时排版画布 (16:9)", {x + DpiF(20), y + DpiF(14), x + w - DpiF(290), y + DpiF(34)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    DrawText(m_cfg.overlayLocked ? L"已锁定位置 · 悬停组件无任何交互反应"
                                 : L"画布内拖拽移动 · 拖右下蓝点缩放 · 拖顶部圆点旋转",
             {x + DpiF(210), y + DpiF(16), x + w - DpiF(20), y + DpiF(34)},
             m_cfg.overlayLocked ? pal.statusGreen : pal.textSecondary, 11.5f, DWRITE_FONT_WEIGHT_NORMAL,
             DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    float cx0 = x + (w - canvasW) * 0.5f;
    float cy0 = y + DpiF(46);
    D2D1_RECT_F cv = {cx0, cy0, cx0 + canvasW, cy0 + canvasH};
    m_previewCanvasRect = {static_cast<LONG>(cv.left), static_cast<LONG>(cv.top),
                           static_cast<LONG>(cv.right), static_cast<LONG>(cv.bottom)};

    m_rt->PushAxisAlignedClip(cv, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    m_brush->SetColor(Rgba(16, 18, 24));
    m_rt->FillRectangle(cv, m_brush.Get());
    if (!m_cfg.currentVideo.empty()) {
        if (ID2D1Bitmap* thumb = GetOrUploadThumb(m_cfg.currentVideo)) {
            m_rt->DrawBitmap(thumb, cv, 0.94f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
    }
    m_brush->SetColor(Rgba(8, 10, 14, 0.16f));
    m_rt->FillRectangle(cv, m_brush.Get());

    float basePreviewScale = canvasH / 1080.0f;

    int visClipTop = viewTop;
    int visClipBottom = area.bottom - dockReserve;
    auto pushCanvasHit = [&](ControlHit::Kind kind, D2D1_RECT_F hr) {
        RECT r = {static_cast<LONG>(hr.left), static_cast<LONG>(hr.top),
                  static_cast<LONG>(hr.right), static_cast<LONG>(hr.bottom)};
        r.left = std::max(r.left, m_previewCanvasRect.left);
        r.right = std::min(r.right, m_previewCanvasRect.right);
        r.top = std::max(r.top, std::max(m_previewCanvasRect.top, static_cast<LONG>(visClipTop)));
        r.bottom = std::min(r.bottom, std::min(m_previewCanvasRect.bottom, static_cast<LONG>(visClipBottom)));
        if (r.right > r.left && r.bottom > r.top) {
            m_hits.push_back({kind, 0, r});
        }
    };

    // Preview Clock
    if (m_cfg.showDesktopClock) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t timeBuf[16]{};
        swprintf_s(timeBuf, L"%02u:%02u", st.wHour, st.wMinute);
        const wchar_t* weekdays[7] = {L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"};
        wchar_t dateBuf[64]{};
        swprintf_s(dateBuf, L"%u年%u月%u日 · %s", st.wYear, st.wMonth, st.wDay,
                   weekdays[std::clamp<int>(st.wDayOfWeek, 0, 6)]);

        float cs = basePreviewScale * (std::clamp(m_cfg.clockScalePct, 50, 200) / 100.0f);
        float cAlpha = std::clamp(m_cfg.clockOpacityPct, 20, 100) / 100.0f;
        float boxW = std::max(DpiF(46), 300.0f * cs);
        float boxH = std::max(DpiF(22), 114.0f * cs);
        float ccx = cv.left + canvasW * static_cast<float>(std::clamp(m_cfg.clockXPct, 0.04, 0.96));
        float ccy = cv.top + canvasH * static_cast<float>(std::clamp(m_cfg.clockYPct, 0.04, 0.96));
        D2D1_RECT_F cBox = {ccx - boxW * 0.5f, ccy - boxH * 0.5f, ccx + boxW * 0.5f, ccy + boxH * 0.5f};

        ComPtr<IDWriteTextFormat> tFmt, dFmt;
        m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_LIGHT,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          std::max(10.0f, 78.0f * cs), L"zh-CN", &tFmt);
        m_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          std::max(5.0f, 16.5f * cs), L"zh-CN", &dFmt);
        if (tFmt && dFmt) {
            tFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            dFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            m_brush->SetColor(D2D1::ColorF(0.04f, 0.04f, 0.05f, 0.36f * cAlpha));
            m_rt->DrawText(timeBuf, static_cast<UINT32>(wcslen(timeBuf)), tFmt.Get(),
                           {cBox.left + 1.0f, cBox.top + 1.0f, cBox.right + 1.0f, cBox.top + 90.0f * cs + 1.0f}, m_brush.Get());
            m_rt->DrawText(dateBuf, static_cast<UINT32>(wcslen(dateBuf)), dFmt.Get(),
                           {cBox.left + 1.0f, cBox.top + 88.0f * cs + 1.0f, cBox.right + 1.0f, cBox.bottom + 1.0f}, m_brush.Get());

            m_brush->SetColor(D2D1::ColorF(0.97f, 0.96f, 0.94f, cAlpha));
            m_rt->DrawText(timeBuf, static_cast<UINT32>(wcslen(timeBuf)), tFmt.Get(),
                           {cBox.left, cBox.top, cBox.right, cBox.top + 90.0f * cs}, m_brush.Get());
            m_brush->SetColor(D2D1::ColorF(0.94f, 0.93f, 0.90f, 0.90f * cAlpha));
            m_rt->DrawText(dateBuf, static_cast<UINT32>(wcslen(dateBuf)), dFmt.Get(),
                           {cBox.left, cBox.top + 88.0f * cs, cBox.right, cBox.bottom}, m_brush.Get());
        }

        if (!m_cfg.overlayLocked) {
            bool activeDrag = (m_activeDragKind == ControlHit::Kind::WidgetClockDrag ||
                               m_activeDragKind == ControlHit::Kind::WidgetClockScale);
            POINT curPt{};
            GetCursorPos(&curPt);
            ScreenToClient(m_hwnd, &curPt);
            bool ptInClock = activeDrag ||
                (curPt.x >= cBox.left - DpiF(4) && curPt.x <= cBox.right + DpiF(8) &&
                 curPt.y >= cBox.top - DpiF(4) && curPt.y <= cBox.bottom + DpiF(8));

            m_brush->SetColor(ptInClock ? pal.accentStart : Rgba(255, 255, 255, 0.65f));
            m_rt->DrawRoundedRectangle(D2D1::RoundedRect(cBox, DpiF(4), DpiF(4)), m_brush.Get(), ptInClock ? 1.6f : 1.0f);

            float hR = DpiF(5);
            D2D1_RECT_F sGrip = {cBox.right - hR, cBox.bottom - hR, cBox.right + hR, cBox.bottom + hR};
            m_brush->SetColor(pal.accentStart);
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(sGrip, DpiF(2), DpiF(2)), m_brush.Get());
            m_brush->SetColor(Rgba(255, 255, 255));
            m_rt->DrawRoundedRectangle(D2D1::RoundedRect(sGrip, DpiF(2), DpiF(2)), m_brush.Get(), 1.2f);

            pushCanvasHit(ControlHit::Kind::WidgetClockDrag, cBox);
            pushCanvasHit(ControlHit::Kind::WidgetClockScale, {cBox.right - DpiF(10), cBox.bottom - DpiF(10), cBox.right + DpiF(10), cBox.bottom + DpiF(10)});
        }
    }

    // Preview Signature (Text or Transparent PNG + Rotation)
    if (m_cfg.showDesktopSignature) {
        if (m_cfg.signatureMode == 1 && !m_cfg.signatureImagePath.empty() &&
            (_wcsicmp(m_uiSigPngPath.c_str(), m_cfg.signatureImagePath.c_str()) != 0 || (!m_uiSigPngBmp && !m_uiSigPngPbgra.empty()))) {
            if (_wcsicmp(m_uiSigPngPath.c_str(), m_cfg.signatureImagePath.c_str()) != 0) {
                m_uiSigPngPath = m_cfg.signatureImagePath;
                m_uiSigPngBmp.Reset();
                m_uiSigPngW = 0;
                m_uiSigPngH = 0;
                m_uiSigPngPbgra.clear();
                VideoEngine::LoadImagePBGRA(m_uiSigPngPath, 1024, m_uiSigPngW, m_uiSigPngH, m_uiSigPngPbgra);
            }
            if (!m_uiSigPngBmp && !m_uiSigPngPbgra.empty() && m_uiSigPngW > 0 && m_uiSigPngH > 0) {
                D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                m_rt->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(m_uiSigPngW), static_cast<UINT32>(m_uiSigPngH)),
                                   m_uiSigPngPbgra.data(), static_cast<UINT32>(m_uiSigPngW * 4), bp, &m_uiSigPngBmp);
            }
        }

        float ss = basePreviewScale * (std::clamp(m_cfg.sigScalePct, 30, 250) / 100.0f);
        float sAlpha = std::clamp(m_cfg.sigOpacityPct, 15, 100) / 100.0f;
        float scx = cv.left + canvasW * static_cast<float>(std::clamp(m_cfg.sigXPct, 0.04, 0.96));
        float scy = cv.top + canvasH * static_cast<float>(std::clamp(m_cfg.sigYPct, 0.04, 0.96));
        float rot = static_cast<float>(std::clamp(m_cfg.sigRotationDeg, -180, 180));

        float sBoxW = DpiF(84);
        float sBoxH = DpiF(28);
        bool hasContent = false;

        if (m_cfg.signatureMode == 1 && m_uiSigPngBmp && m_uiSigPngW > 0 && m_uiSigPngH > 0) {
            sBoxW = std::max(DpiF(24), 220.0f * ss);
            sBoxH = std::max(DpiF(20), sBoxW * (static_cast<float>(m_uiSigPngH) / static_cast<float>(m_uiSigPngW)));
            hasContent = true;
        } else if (m_cfg.signatureMode == 0 && !m_cfg.desktopSignature.empty()) {
            ComPtr<IDWriteTextFormat> sFmt;
            m_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                              DWRITE_FONT_STYLE_ITALIC, DWRITE_FONT_STRETCH_NORMAL,
                                              std::max(6.0f, 18.0f * ss), L"zh-CN", &sFmt);
            if (sFmt) {
                sFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                sFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                ComPtr<IDWriteTextLayout> tl;
                if (SUCCEEDED(m_dwriteFactory->CreateTextLayout(m_cfg.desktopSignature.c_str(),
                                                                static_cast<UINT32>(m_cfg.desktopSignature.size()),
                                                                sFmt.Get(), 420.0f * ss, 60.0f * ss, &tl)) && tl) {
                    DWRITE_TEXT_METRICS tm{};
                    tl->GetMetrics(&tm);
                    sBoxW = std::max(DpiF(42), tm.widthIncludingTrailingWhitespace + DpiF(14));
                    sBoxH = std::max(DpiF(20), tm.height + DpiF(10));
                }
            }
            hasContent = true;
        }

        if (hasContent) {
            D2D1_RECT_F sBox = {scx - sBoxW * 0.5f, scy - sBoxH * 0.5f, scx + sBoxW * 0.5f, scy + sBoxH * 0.5f};
            m_rt->SetTransform(D2D1::Matrix3x2F::Rotation(rot, {scx, scy}));

            if (m_cfg.signatureMode == 1 && m_uiSigPngBmp) {
                m_rt->DrawBitmap(m_uiSigPngBmp.Get(), sBox, sAlpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            } else {
                ComPtr<IDWriteTextFormat> sFmt;
                m_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                  DWRITE_FONT_STYLE_ITALIC, DWRITE_FONT_STRETCH_NORMAL,
                                                  std::max(6.0f, 18.0f * ss), L"zh-CN", &sFmt);
                if (sFmt) {
                    sFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                    sFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    m_brush->SetColor(D2D1::ColorF(0.03f, 0.03f, 0.04f, 0.35f * sAlpha));
                    m_rt->DrawText(m_cfg.desktopSignature.c_str(), static_cast<UINT32>(m_cfg.desktopSignature.size()),
                                   sFmt.Get(), {sBox.left + 1.0f, sBox.top + 1.0f, sBox.right + 1.0f, sBox.bottom + 1.0f}, m_brush.Get());
                    m_brush->SetColor(D2D1::ColorF(0.95f, 0.94f, 0.91f, sAlpha));
                    m_rt->DrawText(m_cfg.desktopSignature.c_str(), static_cast<UINT32>(m_cfg.desktopSignature.size()),
                                   sFmt.Get(), sBox, m_brush.Get());
                }
            }

            if (!m_cfg.overlayLocked) {
                double rad = rot * 3.14159265358979 / 180.0;
                double csR = std::cos(rad);
                double snR = std::sin(rad);
                auto rotPt = [&](float dx, float dy) -> D2D1_POINT_2F {
                    return {static_cast<float>(scx + dx * csR - dy * snR),
                            static_cast<float>(scy + dx * snR + dy * csR)};
                };

                POINT curPt{};
                GetCursorPos(&curPt);
                ScreenToClient(m_hwnd, &curPt);
                bool sigActive = (m_activeDragKind == ControlHit::Kind::WidgetSigDrag ||
                                  m_activeDragKind == ControlHit::Kind::WidgetSigScale ||
                                  m_activeDragKind == ControlHit::Kind::WidgetSigRotate);
                float stalkLen = DpiF(18);
                D2D1_POINT_2F pTopMid = {scx, sBox.top};
                D2D1_POINT_2F pRotLocal = {scx, sBox.top - stalkLen};
                D2D1_POINT_2F pRotWorld = rotPt(0.0f, -sBoxH * 0.5f - stalkLen);
                D2D1_POINT_2F pScaleWorld = rotPt(sBoxW * 0.5f, sBoxH * 0.5f);

                bool ptNearSig = sigActive ||
                    (std::abs(curPt.x - scx) <= sBoxW * 0.65f + DpiF(14) &&
                     std::abs(curPt.y - scy) <= sBoxH * 0.65f + stalkLen + DpiF(10));

                m_brush->SetColor(ptNearSig ? pal.accentStart : Rgba(255, 255, 255, 0.72f));
                m_rt->DrawRoundedRectangle(D2D1::RoundedRect(sBox, DpiF(4), DpiF(4)), m_brush.Get(), ptNearSig ? 1.6f : 1.0f);

                m_rt->DrawLine(pTopMid, pRotLocal, m_brush.Get(), 1.3f);
                m_brush->SetColor(pal.accentStart);
                m_rt->FillEllipse(D2D1::Ellipse(pRotLocal, DpiF(5), DpiF(5)), m_brush.Get());
                m_brush->SetColor(Rgba(255, 255, 255));
                m_rt->DrawEllipse(D2D1::Ellipse(pRotLocal, DpiF(5), DpiF(5)), m_brush.Get(), 1.2f);

                float gR = DpiF(5);
                D2D1_RECT_F sGrip = {sBox.right - gR, sBox.bottom - gR, sBox.right + gR, sBox.bottom + gR};
                m_brush->SetColor(pal.accentStart);
                m_rt->FillRoundedRectangle(D2D1::RoundedRect(sGrip, DpiF(2), DpiF(2)), m_brush.Get());
                m_brush->SetColor(Rgba(255, 255, 255));
                m_rt->DrawRoundedRectangle(D2D1::RoundedRect(sGrip, DpiF(2), DpiF(2)), m_brush.Get(), 1.2f);

                m_rt->SetTransform(D2D1::Matrix3x2F::Identity());

                float halfBound = std::max(sBoxW, sBoxH) * 0.5f + DpiF(6);
                pushCanvasHit(ControlHit::Kind::WidgetSigDrag,
                              {scx - halfBound, scy - halfBound, scx + halfBound, scy + halfBound});
                pushCanvasHit(ControlHit::Kind::WidgetSigScale,
                              {pScaleWorld.x - DpiF(11), pScaleWorld.y - DpiF(11), pScaleWorld.x + DpiF(11), pScaleWorld.y + DpiF(11)});
                pushCanvasHit(ControlHit::Kind::WidgetSigRotate,
                              {pRotWorld.x - DpiF(11), pRotWorld.y - DpiF(11), pRotWorld.x + DpiF(11), pRotWorld.y + DpiF(11)});
            } else {
                m_rt->SetTransform(D2D1::Matrix3x2F::Identity());
            }
        } else {
            m_rt->SetTransform(D2D1::Matrix3x2F::Identity());
        }
    }

    m_rt->PopAxisAlignedClip();
    m_brush->SetColor(pal.border);
    m_rt->DrawRectangle(cv, m_brush.Get(), 1.0f);

    // Card 1: Minimalist Clock Controls
    y += c0H + DpiF(16);
    DrawCardWithShadow({x, y, x + w, y + c1H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"桌面极简时钟与日期", {x + DpiF(20), y + DpiF(14), x + w - DpiF(140), y + DpiF(32)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    DrawText(L"纸墨风排版 · 可自由拖拽摆放并无级缩放大小。",
             {x + DpiF(20), y + DpiF(34), x + w - DpiF(140), y + DpiF(50)},
             pal.textSecondary, 11.5f);
    DrawButton({x + w - DpiF(130), y + DpiF(14), x + w - DpiF(20), y + DpiF(42)},
               L"重置时钟位置", IconKind::Clover, false, false,
               m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
               ControlHit::Kind::BtnResetClockPos, 0, 11.5f);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, y + DpiF(56)}, {x + w, y + DpiF(56)}, m_brush.Get(), 1.0f);

    float cy1 = y + DpiF(56);
    DrawToggleRow(x, cy1, w,
                  L"在桌面显示极简时钟与日期",
                  L"仅随系统分钟变化刷新 1 次，几乎不额外占用 CPU/GPU 资源",
                  m_cfg.showDesktopClock, m_hoverIndex == static_cast<int>(m_hits.size()),
                  pal, ControlHit::Kind::ToggleDesktopClock);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, cy1 + DpiF(58)}, {x + w, cy1 + DpiF(58)}, m_brush.Get(), 1.0f);

    wchar_t buf[32]{};
    swprintf_s(buf, L"%d%%", m_cfg.clockScalePct);
    DrawSliderRow(x, cy1 + DpiF(62), w, L"时钟大小", buf,
                  static_cast<float>(std::clamp(m_cfg.clockScalePct, 50, 200) - 50) / 150.0f,
                  pal, ControlHit::Kind::SliderClockScale, m_sliderRects[0]);

    swprintf_s(buf, L"%d%%", m_cfg.clockOpacityPct);
    DrawSliderRow(x, cy1 + DpiF(100), w, L"时钟透明度", buf,
                  static_cast<float>(std::clamp(m_cfg.clockOpacityPct, 20, 100) - 20) / 80.0f,
                  pal, ControlHit::Kind::SliderClockOpacity, m_sliderRects[1]);

    // Card 2: Signature (Text OR Transparent PNG + Rotation + Scale)
    y += c1H + DpiF(16);
    DrawCardWithShadow({x, y, x + w, y + c2H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"桌面个人署名 / 透明 PNG 签名图", {x + DpiF(20), y + DpiF(14), x + w - DpiF(216), y + DpiF(32)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    DrawText(L"支持纯文字语录或叠加透明背景 PNG 艺术签名，自由调整缩放与旋转角度。",
             {x + DpiF(20), y + DpiF(34), x + w - DpiF(216), y + DpiF(50)},
             pal.textSecondary, 11.5f);

    DrawButton({x + w - DpiF(204), y + DpiF(14), x + w - DpiF(116), y + DpiF(42)},
               L"旋转归零", IconKind::Clover, false, false,
               m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
               ControlHit::Kind::BtnResetSigRot, 0, 11.5f);
    DrawButton({x + w - DpiF(108), y + DpiF(14), x + w - DpiF(20), y + DpiF(42)},
               L"重置位置", IconKind::Clover, false, false,
               m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
               ControlHit::Kind::BtnResetSigPos, 0, 11.5f);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, y + DpiF(56)}, {x + w, y + DpiF(56)}, m_brush.Get(), 1.0f);

    float cy2 = y + DpiF(56);
    std::wstring sigDesc = (m_cfg.signatureMode == 1)
        ? (m_cfg.signatureImagePath.empty() ? L"当前未选择透明 PNG 图片 · 点击下方按钮导入"
                                            : (L"当前图片：" + GetFileNameNoExt(m_cfg.signatureImagePath)))
        : (m_cfg.desktopSignature.empty() ? L"当前署名文字为空 · 点击下方编辑内容"
                                          : (L"当前文字：" + m_cfg.desktopSignature));
    DrawToggleRow(x, cy2, w,
                  L"显示个人桌面署名 / 图片",
                  sigDesc.c_str(),
                  m_cfg.showDesktopSignature, m_hoverIndex == static_cast<int>(m_hits.size()),
                  pal, ControlHit::Kind::ToggleDesktopSignature);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, cy2 + DpiF(58)}, {x + w, cy2 + DpiF(58)}, m_brush.Get(), 1.0f);

    float modeY = cy2 + DpiF(68);
    DrawText(L"署名样式", {x + DpiF(20), modeY, x + DpiF(156), modeY + DpiF(30)},
             pal.textPrimary, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    float segX = x + DpiF(162);
    float btnPickW = DpiF(126);
    float segModeW = ((x + w - DpiF(20) - btnPickW - DpiF(10)) - segX - DpiF(6)) * 0.5f;
    DrawButton({segX, modeY, segX + segModeW, modeY + DpiF(30)}, L"文字署名", IconKind::Clover, false,
               false, m_hoverIndex == static_cast<int>(m_hits.size()), m_cfg.signatureMode == 0,
               pal, ControlHit::Kind::SigModeOption, 0, 12.0f);
    DrawButton({segX + segModeW + DpiF(6), modeY, segX + segModeW * 2.0f + DpiF(6), modeY + DpiF(30)}, L"透明 PNG 图片", IconKind::Clover, false,
               false, m_hoverIndex == static_cast<int>(m_hits.size()), m_cfg.signatureMode == 1,
               pal, ControlHit::Kind::SigModeOption, 1, 12.0f);

    if (m_cfg.signatureMode == 1) {
        DrawButton({x + w - DpiF(20) - btnPickW, modeY, x + w - DpiF(20), modeY + DpiF(30)},
                   L"选择透明 PNG", IconKind::Folder, true, false,
                   m_hoverIndex == static_cast<int>(m_hits.size()), false,
                   pal, ControlHit::Kind::BtnPickSignaturePng, 0, 11.5f);
    } else {
        DrawButton({x + w - DpiF(20) - btnPickW, modeY, x + w - DpiF(20), modeY + DpiF(30)},
                   L"编辑署名文字", IconKind::Clover, false, false,
                   m_hoverIndex == static_cast<int>(m_hits.size()), false,
                   pal, ControlHit::Kind::BtnEditSignature, 0, 11.5f);
    }

    swprintf_s(buf, L"%d%%", m_cfg.sigScalePct);
    DrawSliderRow(x, cy2 + DpiF(106), w, L"署名大小", buf,
                  static_cast<float>(std::clamp(m_cfg.sigScalePct, 30, 250) - 30) / 220.0f,
                  pal, ControlHit::Kind::SliderSigScale, m_sliderRects[2]);

    swprintf_s(buf, L"%d%%", m_cfg.sigOpacityPct);
    DrawSliderRow(x, cy2 + DpiF(144), w, L"署名透明度", buf,
                  static_cast<float>(std::clamp(m_cfg.sigOpacityPct, 15, 100) - 15) / 85.0f,
                  pal, ControlHit::Kind::SliderSigOpacity, m_sliderRects[3]);

    swprintf_s(buf, L"%+d°", m_cfg.sigRotationDeg);
    DrawSliderRow(x, cy2 + DpiF(182), w, L"旋转角度", buf,
                  static_cast<float>(std::clamp(m_cfg.sigRotationDeg, -180, 180) + 180) / 360.0f,
                  pal, ControlHit::Kind::SliderSigRotation, m_sliderRects[4]);

    if (m_maxScrollY[1] > 0) {
        float sbX = left + usableW - DpiF(5);
        float ratioVis = static_cast<float>(viewVisH) / static_cast<float>(totalH);
        float thumbSize = std::max(DpiF(28), viewVisH * ratioVis);
        float scrollFrac = static_cast<float>(m_scrollY[1]) / static_cast<float>(m_maxScrollY[1]);
        float thumbY = viewTop + scrollFrac * (viewVisH - thumbSize);
        m_brush->SetColor(pal.borderHover);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect({sbX, thumbY, sbX + DpiF(5), thumbY + thumbSize}, DpiF(2.5f), DpiF(2.5f)), m_brush.Get());
    }

    m_rt->PopAxisAlignedClip();
}

void UIManager::PaintSettingsPage(const ThemePalette& pal, const RECT& area) {
    float pad = DpiF(30);
    float availW = (area.right - area.left) - pad * 2.0f;
    float usableW = std::min(availW, DpiF(820));
    float left = area.left + pad + std::max(0.0f, (availW - usableW) * 0.5f);
    float right = left + usableW;
    float top = area.top + DpiF(24);

    // AniFlow PageHeader
    DrawText(L"播放与外观设置", {left, top, right, top + DpiF(28)},
             pal.textPrimary, 20.0f, DWRITE_FONT_WEIGHT_BOLD);
    DrawText(L"所有修改立即生效并自动保存 · 设好后关闭窗口即可留在系统托盘运行。",
             {left, top + DpiF(30), right, top + DpiF(50)},
             pal.textSecondary, 12.5f);

    float headerBottom = top + DpiF(60);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({left, headerBottom}, {right, headerBottom}, m_brush.Get(), 1.0f);

    int dockReserve = Dpi(92);
    int viewTop = static_cast<int>(headerBottom + DpiF(20));
    int viewBottom = area.bottom;
    int viewVisH = (area.bottom - dockReserve) - viewTop;
    if (usableW <= DpiF(180) || viewVisH <= Dpi(80)) return;

    // Exact sum: c0(124) + 16 + c1(290) + 16 + c2(236) + 16 + c4(178) + 28 = 904
    int totalH = Dpi(904);
    m_maxScrollY[2] = std::max(0, totalH - viewVisH);
    m_scrollY[2] = std::clamp(m_scrollY[2], 0, m_maxScrollY[2]);

    m_rt->PushAxisAlignedClip({left - DpiF(2), static_cast<float>(viewTop), left + usableW + DpiF(14), static_cast<float>(viewBottom)},
                              D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    float x = left;
    float w = usableW - DpiF(12);
    float y = static_cast<float>(viewTop - m_scrollY[2]);

    // Card 0: Theme & Appearance (AniFlow Card + CardHead)
    float c0H = DpiF(124);
    DrawCardWithShadow({x, y, x + w, y + c0H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"外观主题", {x + DpiF(20), y + DpiF(14), x + w - DpiF(20), y + DpiF(32)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    DrawText(L"支持日间纸感与夜间深色模式切换，也可跟随 Windows 系统自动变化。",
             {x + DpiF(20), y + DpiF(34), x + w - DpiF(20), y + DpiF(52)},
             pal.textSecondary, 11.5f);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, y + DpiF(60)}, {x + w, y + DpiF(60)}, m_brush.Get(), 1.0f);

    float segX = x + DpiF(160);
    float segAreaW = w - DpiF(180);
    float seg3W = (segAreaW - DpiF(12)) / 3.0f;
    float thY = y + DpiF(76);

    DrawText(L"色彩模式", {x + DpiF(20), thY, segX - DpiF(8), thY + DpiF(32)},
             pal.textPrimary, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const wchar_t* thNames[3] = {L"跟随系统", L"日间浅色", L"夜间深色"};
    const IconKind thIcons[3] = {IconKind::AutoTheme, IconKind::Sun, IconKind::Moon};
    for (int i = 0; i < 3; ++i) {
        float bx = segX + i * (seg3W + DpiF(6));
        DrawButton({bx, thY, bx + seg3W, thY + DpiF(32)}, thNames[i], thIcons[i], true,
                   false, m_hoverIndex == static_cast<int>(m_hits.size()),
                   static_cast<int>(m_cfg.themeMode) == i, pal, ControlHit::Kind::ThemeOption, i, 12.0f);
    }

    // Card 1: Display & Playback (CardHead + divide-y rows)
    y += c0H + DpiF(16);
    float c1H = DpiF(290);
    DrawCardWithShadow({x, y, x + w, y + c1H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"画面与播放控制", {x + DpiF(20), y + DpiF(14), x + w - DpiF(20), y + DpiF(32)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    DrawText(L"调节桌面画面裁剪方式、多屏策略、倍速与定时轮播。",
             {x + DpiF(20), y + DpiF(34), x + w - DpiF(20), y + DpiF(52)},
             pal.textSecondary, 11.5f);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, y + DpiF(60)}, {x + w, y + DpiF(60)}, m_brush.Get(), 1.0f);

    float rowY = y + DpiF(74);
    DrawText(L"画面适配方式", {x + DpiF(20), rowY, segX - DpiF(8), rowY + DpiF(30)},
             pal.textPrimary, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const wchar_t* scaleLabels[3] = {L"填充铺满 (推荐)", L"完整显示", L"拉伸铺满"};
    for (int i = 0; i < 3; ++i) {
        float bx = segX + i * (seg3W + DpiF(6));
        DrawButton({bx, rowY, bx + seg3W, rowY + DpiF(30)}, scaleLabels[i], IconKind::Clover, false,
                   false, m_hoverIndex == static_cast<int>(m_hits.size()),
                   static_cast<int>(m_cfg.scaleMode) == i, pal, ControlHit::Kind::ScaleMode, i, 12.0f);
    }
    DrawText(L"填充铺满会自动裁剪边缘以保证桌面无黑边", {segX, rowY + DpiF(34), segX + segAreaW, rowY + DpiF(50)},
             pal.textSecondary, 11.5f);

    rowY += DpiF(58);
    DrawText(L"多显示器模式", {x + DpiF(20), rowY, segX - DpiF(8), rowY + DpiF(30)},
             pal.textPrimary, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const wchar_t* monLabels[3] = {L"所有屏幕铺满", L"仅主屏幕", L"跨屏拼接"};
    for (int i = 0; i < 3; ++i) {
        float bx = segX + i * (seg3W + DpiF(6));
        DrawButton({bx, rowY, bx + seg3W, rowY + DpiF(30)}, monLabels[i], IconKind::Clover, false,
                   false, m_hoverIndex == static_cast<int>(m_hits.size()),
                   static_cast<int>(m_cfg.monitorMode) == i, pal, ControlHit::Kind::MonitorMode, i, 12.0f);
    }
    DrawText(L"多屏用户推荐「所有屏幕铺满」，单解码器同步驱动多个显示器", {segX, rowY + DpiF(34), segX + segAreaW, rowY + DpiF(50)},
             pal.textSecondary, 11.5f);

    rowY += DpiF(58);
    DrawText(L"播放倍速", {x + DpiF(20), rowY, segX - DpiF(8), rowY + DpiF(30)},
             pal.textPrimary, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const int speeds[3] = {50, 100, 150};
    const wchar_t* speedLabels[3] = {L"0.5x 慢放", L"1.0x 原速", L"1.5x 加速"};
    for (int i = 0; i < 3; ++i) {
        float bx = segX + i * (seg3W + DpiF(6));
        DrawButton({bx, rowY, bx + seg3W, rowY + DpiF(30)}, speedLabels[i], IconKind::Clover, false,
                   false, m_hoverIndex == static_cast<int>(m_hits.size()),
                   m_cfg.playbackRatePct == speeds[i], pal, ControlHit::Kind::SpeedOption, speeds[i], 12.0f);
    }

    rowY += DpiF(46);
    DrawText(L"定时自动轮播", {x + DpiF(20), rowY, segX - DpiF(8), rowY + DpiF(30)},
             pal.textPrimary, 13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    const int rotMins[4] = {0, 5, 15, 30};
    const wchar_t* rotLabels[4] = {L"关闭", L"每 5 分钟", L"每 15 分钟", L"每 30 分钟"};
    float seg4W = (segAreaW - DpiF(18)) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        float bx = segX + i * (seg4W + DpiF(6));
        DrawButton({bx, rowY, bx + seg4W, rowY + DpiF(30)}, rotLabels[i], IconKind::Clover, false,
                   false, m_hoverIndex == static_cast<int>(m_hits.size()),
                   m_cfg.rotateMinutes == rotMins[i], pal, ControlHit::Kind::RotateOption, rotMins[i], 12.0f);
    }

    // Card 2: Smart Power Saving (CardHead + divide-y rows)
    y += c1H + DpiF(16);
    float c2H = DpiF(236);
    DrawCardWithShadow({x, y, x + w, y + c2H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"智能省资源与防卡顿", {x + DpiF(20), y + DpiF(14), x + w - DpiF(20), y + DpiF(32)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    DrawText(L"在游戏、全屏观影或低电量时自动休眠渲染，CPU 与 GPU 占用归零。",
             {x + DpiF(20), y + DpiF(34), x + w - DpiF(20), y + DpiF(52)},
             pal.textSecondary, 11.5f);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, y + DpiF(60)}, {x + w, y + DpiF(60)}, m_brush.Get(), 1.0f);

    float tY = y + DpiF(61);
    DrawToggleRow(x, tY, w,
                  L"全屏运行游戏或视频时自动暂停",
                  L"检测到全屏窗口、锁屏或息屏时立即暂停，不影响游戏帧率",
                  m_cfg.pauseOnFullscreen, m_hoverIndex == static_cast<int>(m_hits.size()),
                  pal, ControlHit::Kind::ToggleFullscreenPause);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, tY + DpiF(58)}, {x + w, tY + DpiF(58)}, m_brush.Get(), 1.0f);

    tY += DpiF(58);
    DrawToggleRow(x, tY, w,
                  L"普通窗口最大化时自动暂停",
                  L"浏览器或办公软件最大化遮挡桌面时暂停壁纸，进一步降低功耗",
                  m_cfg.pauseOnMaximized, m_hoverIndex == static_cast<int>(m_hits.size()),
                  pal, ControlHit::Kind::ToggleMaximizedPause);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, tY + DpiF(58)}, {x + w, tY + DpiF(58)}, m_brush.Get(), 1.0f);

    tY += DpiF(58);
    DrawToggleRow(x, tY, w,
                  L"笔记本使用电池供电时暂停",
                  L"拔掉电源适配器后自动暂停动态壁纸，插回电源自动恢复",
                  m_cfg.pauseOnBattery, m_hoverIndex == static_cast<int>(m_hits.size()),
                  pal, ControlHit::Kind::ToggleBatteryPause);

    // Card 4: Startup & Portable Config
    y += c2H + DpiF(16);
    float c4H = DpiF(178);
    DrawCardWithShadow({x, y, x + w, y + c4H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"开机启动与便携配置", {x + DpiF(20), y + DpiF(14), x + w - DpiF(176), y + DpiF(32)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    DrawText(L"所有配置均保存在同目录 KleeWallpaper.ini，单文件可随时复制分享。",
             {x + DpiF(20), y + DpiF(34), x + w - DpiF(176), y + DpiF(52)},
             pal.textSecondary, 11.5f);
    DrawButton({x + w - DpiF(168), y + DpiF(15), x + w - DpiF(16), y + DpiF(45)},
               L"打开配置文件目录", IconKind::Folder, true, false,
               m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
               ControlHit::Kind::BtnOpenConfigDir, 0, 11.5f);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, y + DpiF(60)}, {x + w, y + DpiF(60)}, m_brush.Get(), 1.0f);

    float sY = y + DpiF(61);
    DrawToggleRow(x, sY, w,
                  L"开机自动启动",
                  L"开机后静默启动到系统托盘，并自动恢复上次选择的动态壁纸",
                  m_cfg.autoStart, m_hoverIndex == static_cast<int>(m_hits.size()),
                  pal, ControlHit::Kind::ToggleAutoStart);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, sY + DpiF(58)}, {x + w, sY + DpiF(58)}, m_brush.Get(), 1.0f);

    sY += DpiF(58);
    DrawToggleRow(x, sY, w,
                  L"启动后直接隐藏到托盘",
                  L"平时打开软件不弹出设置窗口，直接播放壁纸，双击右下角托盘图标打开",
                  m_cfg.startMinimized, m_hoverIndex == static_cast<int>(m_hits.size()),
                  pal, ControlHit::Kind::ToggleStartMinimized);

    if (m_maxScrollY[2] > 0) {
        float sbX = left + usableW - DpiF(5);
        float ratioVis = static_cast<float>(viewVisH) / static_cast<float>(totalH);
        float thumbSize = std::max(DpiF(28), viewVisH * ratioVis);
        float scrollFrac = static_cast<float>(m_scrollY[2]) / static_cast<float>(m_maxScrollY[2]);
        float thumbY = viewTop + scrollFrac * (viewVisH - thumbSize);
        m_brush->SetColor(pal.borderHover);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect({sbX, thumbY, sbX + DpiF(5), thumbY + thumbSize}, DpiF(2.5f), DpiF(2.5f)), m_brush.Get());
    }

    m_rt->PopAxisAlignedClip();
}

void UIManager::PaintGuidePage(const ThemePalette& pal, const RECT& area) {
    float pad = DpiF(30);
    float availW = (area.right - area.left) - pad * 2.0f;
    float usableW = std::min(availW, DpiF(820));
    float left = area.left + pad + std::max(0.0f, (availW - usableW) * 0.5f);
    float right = left + usableW;
    float top = area.top + DpiF(24);

    DrawText(L"新手指南与常见问题", {left, top, right, top + DpiF(28)},
             pal.textPrimary, 20.0f, DWRITE_FONT_WEIGHT_BOLD);
    DrawText(L"30 秒轻松上手可莉壁纸 · 纯净无广告、单文件直接分享给朋友。",
             {left, top + DpiF(30), right, top + DpiF(50)},
             pal.textSecondary, 12.5f);

    float headerBottom = top + DpiF(60);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({left, headerBottom}, {right, headerBottom}, m_brush.Get(), 1.0f);

    int dockReserve = Dpi(92);
    int viewTop = static_cast<int>(headerBottom + DpiF(20));
    int viewBottom = area.bottom;
    int viewVisH = (area.bottom - dockReserve) - viewTop;
    if (usableW <= DpiF(180) || viewVisH <= Dpi(80)) return;

    // Exact sum: c1(154) + 16 + c2(116) + 16 + c3(322) + 28 bottom margin = 652
    int totalH = Dpi(652);
    m_maxScrollY[3] = std::max(0, totalH - viewVisH);
    m_scrollY[3] = std::clamp(m_scrollY[3], 0, m_maxScrollY[3]);

    m_rt->PushAxisAlignedClip({left - DpiF(2), static_cast<float>(viewTop), left + usableW + DpiF(14), static_cast<float>(viewBottom)},
                              D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    float x = left;
    float w = usableW - DpiF(12);
    float y = static_cast<float>(viewTop - m_scrollY[3]);

    float c1H = DpiF(154);
    DrawCardWithShadow({x, y, x + w, y + c1H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"三步快速上手", {x + DpiF(20), y + DpiF(14), x + w - DpiF(20), y + DpiF(32)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, y + DpiF(44)}, {x + w, y + DpiF(44)}, m_brush.Get(), 1.0f);

    float stepW = (w - DpiF(60)) / 3.0f;
    const wchar_t* sTitles[3] = {L"01 · 放入视频", L"02 · 点击换壁纸", L"03 · 收起窗口"};
    const wchar_t* sBodys[3] = {
        L"点击「添加视频」或直接把 MP4/MKV 拖进窗口，软件会自动生成缩略图。",
        L"在「我的壁纸」中点击任意卡片即可立即应用到桌面背景。",
        L"平时设置完关闭窗口会自动缩到系统托盘运行，完全不挡桌面操作。"
    };
    for (int i = 0; i < 3; ++i) {
        float sx = x + DpiF(20) + i * (stepW + DpiF(10));
        D2D1_RECT_F sr = {sx, y + DpiF(58), sx + stepW, y + DpiF(140)};
        m_brush->SetColor(pal.bgSubCard);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(sr, DpiF(6), DpiF(6)), m_brush.Get());
        DrawText(sTitles[i], {sr.left + DpiF(12), sr.top + DpiF(10), sr.right - DpiF(12), sr.top + DpiF(28)},
                 pal.textPrimary, 12.5f, DWRITE_FONT_WEIGHT_BOLD);
        DrawText(sBodys[i], {sr.left + DpiF(12), sr.top + DpiF(32), sr.right - DpiF(12), sr.bottom - DpiF(8)},
                 pal.textSecondary, 11.5f);
    }

    y += c1H + DpiF(16);
    float c2H = DpiF(116);
    DrawCardWithShadow({x, y, x + w, y + c2H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"常用快捷键（窗口内生效）", {x + DpiF(20), y + DpiF(14), x + w - DpiF(20), y + DpiF(32)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, y + DpiF(44)}, {x + w, y + DpiF(44)}, m_brush.Get(), 1.0f);

    const wchar_t* keys[4] = {L"Space 空格", L"← / → 方向键", L"M 键", L"F1 键"};
    const wchar_t* keyDesc[4] = {L"暂停 / 恢复壁纸", L"切换上一张 / 下一张", L"快速静音 / 取消静音", L"打开新手指南"};
    float kW = (w - DpiF(64)) / 4.0f;
    for (int i = 0; i < 4; ++i) {
        float kx = x + DpiF(20) + i * (kW + DpiF(8));
        D2D1_RECT_F kr = {kx, y + DpiF(56), kx + kW, y + DpiF(102)};
        m_brush->SetColor(pal.bgSubCard);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(kr, DpiF(6), DpiF(6)), m_brush.Get());
        DrawText(keys[i], {kr.left + DpiF(10), kr.top + DpiF(6), kr.right - DpiF(10), kr.top + DpiF(24)},
                 pal.textPrimary, 12.0f, DWRITE_FONT_WEIGHT_BOLD);
        DrawText(keyDesc[i], {kr.left + DpiF(10), kr.top + DpiF(25), kr.right - DpiF(10), kr.top + DpiF(42)},
                 pal.textSecondary, 11.0f);
    }

    y += c2H + DpiF(16);
    float c3H = DpiF(322);
    DrawCardWithShadow({x, y, x + w, y + c3H}, DpiF(8), pal.bgCard, pal.border, pal);
    DrawText(L"常见问题解答 (FAQ)", {x + DpiF(20), y + DpiF(14), x + w - DpiF(20), y + DpiF(32)},
             pal.textPrimary, 14.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    m_brush->SetColor(pal.border);
    m_rt->DrawLine({x, y + DpiF(44)}, {x + w, y + DpiF(44)}, m_brush.Get(), 1.0f);

    const wchar_t* qs[4] = {
        L"Q1：为什么刚打开默认是静音的？",
        L"Q2：开着动态壁纸打游戏或看电影会卡顿吗？",
        L"Q3：如何彻底退出软件并恢复原来的静态壁纸？",
        L"Q4：怎么把这个软件分享给朋友？"
    };
    const wchar_t* as[4] = {
        L"为避免开机或换壁纸时突然出声打扰，默认静音。在底部控制栏点击「静音」按钮或拖动音量条即可开启声音。",
        L"不会。软件使用显卡 D3D11 硬件解码，且默认开启「全屏程序自动暂停」——进入全屏游戏/视频时渲染线程立即休眠，占用降为 0。",
        L"点击左侧底部的「彻底退出」，或右键点击屏幕右下角系统托盘图标选择「彻底退出并恢复桌面」，桌面会自动恢复。",
        L"本软件是绿色单文件版，只需把 可莉壁纸.exe 发给朋友，无需安装任何运行库；配置文件 KleeWallpaper.ini 会自动生成在同目录。"
    };

    float qY = y + DpiF(54);
    for (int i = 0; i < 4; ++i) {
        DrawText(qs[i], {x + DpiF(20), qY, x + w - DpiF(20), qY + DpiF(20)},
                 pal.textPrimary, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        DrawText(as[i], {x + DpiF(20), qY + DpiF(22), x + w - DpiF(20), qY + DpiF(56)},
                 pal.textSecondary, 11.5f);
        if (i < 3) {
            m_brush->SetColor(pal.border);
            m_rt->DrawLine({x + DpiF(20), qY + DpiF(60)}, {x + w - DpiF(20), qY + DpiF(60)}, m_brush.Get(), 1.0f);
        }
        qY += DpiF(66);
    }

    if (m_maxScrollY[3] > 0) {
        float sbX = left + usableW - DpiF(5);
        float ratioVis = static_cast<float>(viewVisH) / static_cast<float>(totalH);
        float thumbSize = std::max(DpiF(28), viewVisH * ratioVis);
        float scrollFrac = static_cast<float>(m_scrollY[3]) / static_cast<float>(m_maxScrollY[3]);
        float thumbY = viewTop + scrollFrac * (viewVisH - thumbSize);
        m_brush->SetColor(pal.borderHover);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect({sbX, thumbY, sbX + DpiF(5), thumbY + thumbSize}, DpiF(2.5f), DpiF(2.5f)), m_brush.Get());
    }

    m_rt->PopAxisAlignedClip();
}

void UIManager::PaintBottomPlayerBar(const ThemePalette& pal, float cw, float barTop, float barH) {
    // Floating Frosted Acrylic Glass Dock over the main workspace (creates rich layered depth)
    float navW = DpiF(214);
    float dockLeft = navW + DpiF(22);
    float dockRight = cw - DpiF(22);
    float dockH = DpiF(64);
    float dockTop = barTop + (barH - dockH) - DpiF(14);
    float dockBottom = dockTop + dockH;
    float dockW = dockRight - dockLeft;
    float rad = DpiF(14);
    D2D1_RECT_F dockR = {dockLeft, dockTop, dockRight, dockBottom};

    // Soft floating elevation shadows beneath the glass dock
    m_brush->SetColor(pal.isDark ? Rgba(0, 0, 0, 0.34f) : Rgba(45, 35, 28, 0.10f));
    m_rt->FillRoundedRectangle(D2D1::RoundedRect({dockLeft + DpiF(1), dockTop + DpiF(4), dockRight - DpiF(1), dockBottom + DpiF(7)}, rad, rad), m_brush.Get());
    m_brush->SetColor(pal.isDark ? Rgba(0, 0, 0, 0.22f) : Rgba(45, 35, 28, 0.06f));
    m_rt->FillRoundedRectangle(D2D1::RoundedRect({dockLeft, dockTop + DpiF(1), dockRight, dockBottom + DpiF(2)}, rad, rad), m_brush.Get());

    // Capture real scene behind the floating dock & apply strong Gaussian blur
    m_rt->Flush();
    RECT dockPx{static_cast<LONG>(dockLeft), static_cast<LONG>(dockTop),
                static_cast<LONG>(dockRight), static_cast<LONG>(dockBottom)};
    if (auto blurBmp = BuildRegionBackdropBlur(dockPx)) {
        ComPtr<ID2D1BitmapBrush> bb;
        D2D1_SIZE_F bsz = blurBmp->GetSize();
        D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
            D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        D2D1_BRUSH_PROPERTIES bp = D2D1::BrushProperties(
            1.0f,
            D2D1::Matrix3x2F::Scale(dockW / std::max(1.0f, bsz.width), dockH / std::max(1.0f, bsz.height)) *
            D2D1::Matrix3x2F::Translation(dockLeft, dockTop));
        if (SUCCEEDED(m_rt->CreateBitmapBrush(blurBmp.Get(), &bbp, &bp, &bb)) && bb) {
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(dockR, rad, rad), bb.Get());
        }
    }

    // Frosted glass translucent tint
    m_brush->SetColor(pal.bgPlayerBar);
    m_rt->FillRoundedRectangle(D2D1::RoundedRect(dockR, rad, rad), m_brush.Get());

    // Top-to-bottom specular frosted glass sheen
    D2D1_GRADIENT_STOP sheenStops[2] = {
        {0.0f, pal.isDark ? Rgba(255, 255, 255, 0.09f) : Rgba(255, 255, 255, 0.55f)},
        {1.0f, pal.isDark ? Rgba(255, 255, 255, 0.00f) : Rgba(255, 255, 255, 0.05f)}
    };
    ComPtr<ID2D1GradientStopCollection> sc;
    m_rt->CreateGradientStopCollection(sheenStops, 2, &sc);
    ComPtr<ID2D1LinearGradientBrush> sheenBrush;
    if (sc && SUCCEEDED(m_rt->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties({dockLeft, dockTop}, {dockLeft, dockBottom}),
            sc.Get(), &sheenBrush))) {
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(dockR, rad, rad), sheenBrush.Get());
    }

    // Subtle frosted micro-grain texture (real acrylic feel)
    if (m_noiseBmp) {
        ComPtr<ID2D1BitmapBrush> nb;
        D2D1_BITMAP_BRUSH_PROPERTIES nbp = D2D1::BitmapBrushProperties(
            D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        if (SUCCEEDED(m_rt->CreateBitmapBrush(m_noiseBmp.Get(), &nbp, nullptr, &nb)) && nb) {
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(dockR, rad, rad), nb.Get());
        }
    }

    // Crisp luminous outer glass rim + inner top specular highlight
    m_brush->SetColor(pal.isDark ? Rgba(255, 255, 255, 0.16f) : Rgba(255, 255, 255, 0.85f));
    m_rt->DrawRoundedRectangle(D2D1::RoundedRect({dockLeft + 0.5f, dockTop + 0.5f, dockRight - 0.5f, dockBottom - 0.5f}, rad, rad), m_brush.Get(), 1.0f);
    m_brush->SetColor(pal.isDark ? Rgba(0, 0, 0, 0.35f) : Rgba(180, 170, 160, 0.38f));
    m_rt->DrawRoundedRectangle(D2D1::RoundedRect(dockR, rad, rad), m_brush.Get(), 1.0f);

    float thumbX = dockLeft + DpiF(14);
    float thumbW = DpiF(70);
    float thumbH = DpiF(40);
    float thumbY = dockTop + (dockH - thumbH) * 0.5f;
    D2D1_RECT_F thumbR = {thumbX, thumbY, thumbX + thumbW, thumbY + thumbH};

    ID2D1Bitmap* bmp = !m_cfg.currentVideo.empty() ? GetOrUploadThumb(m_cfg.currentVideo) : nullptr;
    if (bmp) {
        D2D1_SIZE_F bmpSz = bmp->GetSize();
        ComPtr<ID2D1BitmapBrush> bmpBrush;
        D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
            D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        D2D1_BRUSH_PROPERTIES bp = D2D1::BrushProperties(
            1.0f,
            D2D1::Matrix3x2F::Scale(thumbW / std::max(1.0f, bmpSz.width), thumbH / std::max(1.0f, bmpSz.height)) *
            D2D1::Matrix3x2F::Translation(thumbR.left, thumbR.top));
        if (SUCCEEDED(m_rt->CreateBitmapBrush(bmp, &bbp, &bp, &bmpBrush)) && bmpBrush) {
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(thumbR, DpiF(6), DpiF(6)), bmpBrush.Get());
        }
    } else {
        m_brush->SetColor(pal.bgSubCard);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect(thumbR, DpiF(6), DpiF(6)), m_brush.Get());
    }
    m_brush->SetColor(pal.border);
    m_rt->DrawRoundedRectangle(D2D1::RoundedRect(thumbR, DpiF(6), DpiF(6)), m_brush.Get(), 1.0f);

    std::wstring nowTitle = m_cfg.currentVideo.empty() ? L"暂未选择壁纸" : GetFileNameNoExt(m_cfg.currentVideo);
    std::wstring nowStatus;
    std::wstring err = m_videoEngine.GetLastErrorText();
    if (!err.empty()) {
        nowStatus = err;
    } else if (m_cfg.currentVideo.empty()) {
        nowStatus = L"点击「添加视频」即可开始";
    } else if (m_videoEngine.IsUserPaused()) {
        nowStatus = L"已手动暂停";
    } else if (m_videoEngine.IsSmartPaused()) {
        nowStatus = L"智能暂停: " + m_lastSmartState.reason;
    } else {
        DWORD vw = m_videoEngine.GetNativeWidth();
        DWORD vh = m_videoEngine.GetNativeHeight();
        if (vw > 0 && vh > 0) {
            wchar_t buf[64]{};
            swprintf_s(buf, L"硬件加速播放中 · %lux%lu", vw, vh);
            nowStatus = buf;
        } else {
            nowStatus = L"正在加载视频...";
        }
    }

    float btnPrevW = DpiF(34);
    float btnPlayW = DpiF(90);
    float btnNextW = DpiF(34);
    float transportW = btnPrevW + btnPlayW + btnNextW + DpiF(16);
    float centerX = dockLeft + (dockW - transportW) * 0.5f;
    float ctrlY = dockTop + (dockH - DpiF(34)) * 0.5f;

    float leftTextX = thumbX + thumbW + DpiF(12);
    float leftTextRight = std::max(leftTextX + DpiF(80), centerX - DpiF(14));
    DrawText(nowTitle, {leftTextX, dockTop + DpiF(12), leftTextRight, dockTop + DpiF(32)},
             pal.textPrimary, 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
    DrawText(nowStatus, {leftTextX, dockTop + DpiF(33), leftTextRight, dockTop + DpiF(51)},
             pal.textSecondary, 11.5f, DWRITE_FONT_WEIGHT_NORMAL,
             DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);

    DrawButton({centerX, ctrlY, centerX + btnPrevW, ctrlY + DpiF(34)}, L"", IconKind::Prev, true,
               false, m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
               ControlHit::Kind::BtnPrev, 0, 12.0f);
    DrawButton({centerX + btnPrevW + DpiF(8), ctrlY, centerX + btnPrevW + btnPlayW + DpiF(8), ctrlY + DpiF(34)},
               m_videoEngine.IsUserPaused() ? L"播放" : L"暂停",
               m_videoEngine.IsUserPaused() ? IconKind::Play : IconKind::Pause, true,
               true, m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
               ControlHit::Kind::BtnPlayPause, 0, 12.5f);
    DrawButton({centerX + btnPrevW + btnPlayW + DpiF(16), ctrlY, centerX + transportW, ctrlY + DpiF(34)},
               L"", IconKind::Next, true,
               false, m_hoverIndex == static_cast<int>(m_hits.size()), false, pal,
               ControlHit::Kind::BtnNext, 0, 12.0f);

    float pctW = DpiF(40);
    float sliderW = DpiF(118);
    float muteW = DpiF(68);
    float rightEdge = dockRight - DpiF(16);
    float sliderX = rightEdge - pctW - sliderW;
    float muteX = sliderX - muteW - DpiF(10);
    float muteY = dockTop + (dockH - DpiF(30)) * 0.5f;

    DrawButton({muteX, muteY, muteX + muteW, muteY + DpiF(30)},
               m_cfg.muted ? L"静音" : L"声音",
               m_cfg.muted ? IconKind::VolumeMuted : IconKind::VolumeOn, true,
               false, m_hoverIndex == static_cast<int>(m_hits.size()), m_cfg.muted, pal,
               ControlHit::Kind::BtnMute, 0, 12.0f);

    float trackY = dockTop + (dockH - DpiF(4)) * 0.5f;
    m_volumeTrackRect = {static_cast<LONG>(sliderX), static_cast<LONG>(dockTop + Dpi(12)),
                         static_cast<LONG>(sliderX + sliderW), static_cast<LONG>(dockBottom - Dpi(12))};

    m_brush->SetColor(pal.isDark ? Rgba(58, 62, 74) : Rgba(218, 210, 202));
    m_rt->FillRoundedRectangle(D2D1::RoundedRect({sliderX, trackY, sliderX + sliderW, trackY + DpiF(4)}, DpiF(2), DpiF(2)), m_brush.Get());
    float ratio = m_cfg.volume / 100.0f;
    if (ratio > 0.01f) {
        m_brush->SetColor(m_cfg.muted ? pal.textMuted : pal.accentStart);
        m_rt->FillRoundedRectangle(D2D1::RoundedRect({sliderX, trackY, sliderX + sliderW * ratio, trackY + DpiF(4)}, DpiF(2), DpiF(2)), m_brush.Get());
    }
    float knobCx = sliderX + sliderW * ratio;
    float knobCy = trackY + DpiF(2);
    m_brush->SetColor(pal.accentStart);
    m_rt->FillEllipse(D2D1::Ellipse({knobCx, knobCy}, DpiF(6.5f), DpiF(6.5f)), m_brush.Get());
    m_brush->SetColor(Rgba(255, 252, 249));
    m_rt->FillEllipse(D2D1::Ellipse({knobCx, knobCy}, DpiF(3.8f), DpiF(3.8f)), m_brush.Get());

    ControlHit volHit{ControlHit::Kind::VolumeSlider, 0, m_volumeTrackRect};
    m_hits.push_back(volHit);

    wchar_t pctBuf[16]{};
    swprintf_s(pctBuf, L"%d%%", m_cfg.muted ? 0 : m_cfg.volume);
    DrawText(pctBuf, {sliderX + sliderW, muteY, rightEdge, muteY + DpiF(30)},
             pal.textSecondary, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
             DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
}

void UIManager::PaintToast(const ThemePalette& pal, float cw, float barTop) {
    if (m_toastText.empty() || GetTickCount64() >= m_toastExpireTick) return;
    float pillW = std::min(cw - DpiF(80), DpiF(340));
    float pillH = DpiF(36);
    float pillX = (cw - pillW) * 0.5f;
    float pillY = barTop - pillH - DpiF(14);
    D2D1_RECT_F pillR = {pillX, pillY, pillX + pillW, pillY + pillH};

    m_rt->Flush();
    RECT toastPx{static_cast<LONG>(pillR.left), static_cast<LONG>(pillR.top),
                 static_cast<LONG>(pillR.right), static_cast<LONG>(pillR.bottom)};
    if (auto blurBmp = BuildRegionBackdropBlur(toastPx)) {
        ComPtr<ID2D1BitmapBrush> tb;
        D2D1_SIZE_F bsz = blurBmp->GetSize();
        D2D1_BITMAP_BRUSH_PROPERTIES bbp = D2D1::BitmapBrushProperties(
            D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        D2D1_BRUSH_PROPERTIES bp = D2D1::BrushProperties(
            1.0f,
            D2D1::Matrix3x2F::Scale(pillW / std::max(1.0f, bsz.width), pillH / std::max(1.0f, bsz.height)) *
            D2D1::Matrix3x2F::Translation(pillR.left, pillR.top));
        if (SUCCEEDED(m_rt->CreateBitmapBrush(blurBmp.Get(), &bbp, &bp, &tb)) && tb) {
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(pillR, pillH * 0.5f, pillH * 0.5f), tb.Get());
        }
    }

    m_brush->SetColor(pal.isDark ? Rgba(34, 37, 46, 0.72f) : Rgba(255, 252, 248, 0.78f));
    m_rt->FillRoundedRectangle(D2D1::RoundedRect(pillR, pillH * 0.5f, pillH * 0.5f), m_brush.Get());
    m_brush->SetColor(pal.borderHover);
    m_rt->DrawRoundedRectangle(D2D1::RoundedRect(pillR, pillH * 0.5f, pillH * 0.5f), m_brush.Get(), 1.0f);
    DrawText(m_toastText, pillR, pal.textPrimary, 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD,
             DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
}

void UIManager::Paint(HDC targetHdc) {
    if (!EnsureDeviceResources()) return;

    RECT rc{};
    GetClientRect(m_hwnd, &rc);
    int iw = rc.right - rc.left;
    int ih = rc.bottom - rc.top;
    if (iw <= 0 || ih <= 0) return;

    if (!m_memDc || m_memW != iw || m_memH != ih) {
        if (m_memDc) {
            if (m_memOldBmp) SelectObject(m_memDc, m_memOldBmp);
            if (m_memBmp) DeleteObject(m_memBmp);
            DeleteDC(m_memDc);
        }
        m_memDc = CreateCompatibleDC(targetHdc);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = iw;
        bmi.bmiHeader.biHeight = -ih;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        m_memBmp = CreateDIBSection(m_memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        m_memBits = static_cast<uint8_t*>(bits);
        m_memOldBmp = m_memBmp ? static_cast<HBITMAP>(SelectObject(m_memDc, m_memBmp)) : nullptr;
        m_memW = iw;
        m_memH = ih;
    }

    if (!m_memDc || !m_memBmp) return;
    if (FAILED(m_rt->BindDC(m_memDc, &rc))) {
        DiscardDeviceResources();
        return;
    }

    float cw = static_cast<float>(iw);
    float ch = static_cast<float>(ih);

    ThemePalette pal = BuildPalette();
    m_hits.clear();

    m_rt->BeginDraw();
    m_rt->Clear(pal.bgCanvas);

    // Subtle Gaussian-blurred atmospheric wallpaper wash across the entire canvas
    if (!m_cfg.currentVideo.empty()) {
        if (ID2D1Bitmap* amb = GetOrBuildAmbientBlur(m_cfg.currentVideo)) {
            m_rt->DrawBitmap(amb, {0, 0, cw, ch}, pal.isDark ? 0.24f : 0.14f,
                             D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        }
    }

    float barH = DpiF(78);
    float barTop = ch - barH;
    float navW = DpiF(214);

    // Draw main content first (extending to ch behind the floating frosted glass dock!)
    RECT contentArea = {static_cast<LONG>(navW), 0, rc.right, rc.bottom};
    if (m_activeTab == PageTab::Wallpapers) {
        PaintWallpapersPage(pal, contentArea);
    } else if (m_activeTab == PageTab::Widgets) {
        PaintWidgetsPage(pal, contentArea);
    } else if (m_activeTab == PageTab::Settings) {
        PaintSettingsPage(pal, contentArea);
    } else {
        PaintGuidePage(pal, contentArea);
    }

    PaintNavSidebar(pal, navW, ch);
    PaintBottomPlayerBar(pal, cw, barTop, barH);
    PaintToast(pal, cw, barTop);

    HRESULT hr = m_rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        DiscardDeviceResources();
        return;
    }

    if (targetHdc) {
        BitBlt(targetHdc, 0, 0, iw, ih, m_memDc, 0, 0, SRCCOPY);
    }
}

void UIManager::CreateTrayIcon() {
    if (m_trayCreated || !m_hwnd) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = m_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = m_iconSmall ? m_iconSmall : m_iconLarge;
    wcscpy_s(nid.szTip, L"可莉壁纸");
    if (Shell_NotifyIconW(NIM_ADD, &nid)) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
        m_trayCreated = true;
    }
}

void UIManager::RemoveTrayIcon() {
    if (!m_trayCreated || !m_hwnd) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = m_hwnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    m_trayCreated = false;
}

void UIManager::UpdateTrayTooltip() {
    if (!m_trayCreated || !m_hwnd) return;
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = m_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_TIP;

    std::wstring status;
    if (m_cfg.currentVideo.empty()) {
        status = L"未选择壁纸（双击打开管理）";
    } else {
        std::wstring name = GetFileNameNoExt(m_cfg.currentVideo);
        if (m_videoEngine.IsUserPaused()) {
            status = L"已暂停 · " + name;
        } else if (m_videoEngine.IsSmartPaused()) {
            status = L"智能暂停 · " + name;
        } else {
            status = L"播放中 · " + name;
        }
    }
    std::wstring tip = std::wstring(L"可莉壁纸 - ") + status;
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void UIManager::ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING, IDM_OPEN_UI, L"打开可莉壁纸");
    SetMenuDefaultItem(menu, IDM_OPEN_UI, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING, IDM_TOGGLE_PAUSE,
                m_videoEngine.IsUserPaused() ? L"恢复壁纸播放" : L"暂停壁纸播放");
    AppendMenuW(menu, MF_STRING, IDM_TOGGLE_MUTE,
                m_cfg.muted ? L"取消静音" : L"静音壁纸");
    AppendMenuW(menu, MF_STRING | (m_cfg.playlist.size() > 1 ? MF_ENABLED : MF_GRAYED),
                IDM_NEXT_WALLPAPER, L"切换下一张壁纸");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING | (m_cfg.pauseOnFullscreen ? MF_CHECKED : MF_UNCHECKED),
                IDM_TOGGLE_FULLSCREEN_PAUSE, L"全屏时智能暂停");
    AppendMenuW(menu, MF_STRING | (m_cfg.autoStart ? MF_CHECKED : MF_UNCHECKED),
                IDM_TOGGLE_AUTOSTART, L"开机自动启动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT_APP, L"彻底退出并恢复桌面");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(m_hwnd);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, m_hwnd, nullptr);
    DestroyMenu(menu);

    switch (cmd) {
    case IDM_OPEN_UI:
        ShowManagerWindow();
        break;
    case IDM_TOGGLE_PAUSE:
        m_videoEngine.SetUserPaused(!m_videoEngine.IsUserPaused());
        UpdateTrayTooltip();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        break;
    case IDM_TOGGLE_MUTE:
        m_cfg.muted = !m_cfg.muted;
        m_videoEngine.SetMuted(m_cfg.muted);
        ConfigManager::Save(m_cfg);
        InvalidateRect(m_hwnd, nullptr, FALSE);
        break;
    case IDM_NEXT_WALLPAPER:
        NextWallpaper();
        break;
    case IDM_TOGGLE_FULLSCREEN_PAUSE:
        m_cfg.pauseOnFullscreen = !m_cfg.pauseOnFullscreen;
        ConfigManager::Save(m_cfg);
        EvaluateSmartPause();
        InvalidateRect(m_hwnd, nullptr, FALSE);
        break;
    case IDM_TOGGLE_AUTOSTART:
        m_cfg.autoStart = !m_cfg.autoStart;
        ConfigManager::SetAutoStartEnabled(m_cfg.autoStart);
        InvalidateRect(m_hwnd, nullptr, FALSE);
        break;
    case IDM_EXIT_APP:
        DestroyWindow(m_hwnd);
        break;
    default:
        break;
    }
}

void UIManager::ShowManagerWindow() {
    UpdateTitleBarTheme();
    for (const auto& p : m_cfg.playlist) {
        RequestThumbnail(p);
    }
    if (IsIconic(m_hwnd)) {
        ShowWindow(m_hwnd, SW_RESTORE);
    } else {
        ShowWindow(m_hwnd, SW_SHOW);
    }
    SetForegroundWindow(m_hwnd);
    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void UIManager::SyncOverlayConfig() {
    OverlayConfig oc;
    oc.showClock = m_cfg.showDesktopClock;
    oc.clockXPct = m_cfg.clockXPct;
    oc.clockYPct = m_cfg.clockYPct;
    oc.clockScalePct = m_cfg.clockScalePct;
    oc.clockOpacityPct = m_cfg.clockOpacityPct;
    oc.showSignature = m_cfg.showDesktopSignature;
    oc.signatureMode = m_cfg.signatureMode;
    oc.signatureText = m_cfg.desktopSignature;
    oc.signatureImagePath = m_cfg.signatureImagePath;
    oc.sigXPct = m_cfg.sigXPct;
    oc.sigYPct = m_cfg.sigYPct;
    oc.sigScalePct = m_cfg.sigScalePct;
    oc.sigOpacityPct = m_cfg.sigOpacityPct;
    oc.sigRotationDeg = m_cfg.sigRotationDeg;
    m_videoEngine.SetOverlayConfig(oc);
}

void UIManager::PickSignaturePngFromDialog() {
    wchar_t fileBuf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_hwnd;
    ofn.lpstrFilter = L"透明署名图片 (*.png;*.webp;*.bmp)\0*.png;*.webp;*.bmp\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuf;
    ofn.nMaxFile = _countof(fileBuf);
    ofn.lpstrTitle = L"选择透明背景艺术签名图片";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        m_cfg.signatureImagePath = fileBuf;
        m_cfg.signatureMode = 1;
        m_cfg.showDesktopSignature = true;
        m_uiSigPngPath.clear();
        m_uiSigPngBmp.Reset();
        m_uiSigPngPbgra.clear();
        ConfigManager::Save(m_cfg);
        SyncOverlayConfig();
        ShowToast(L"已载入透明图片署名：" + GetFileNameNoExt(fileBuf));
    }
}

namespace {
struct SigPromptState {
    HWND edit = nullptr;
    HWND okBtn = nullptr;
    HWND cancelBtn = nullptr;
    HFONT font = nullptr;
    std::wstring text;
    bool accepted = false;
    bool done = false;
};

LRESULT CALLBACK SigPromptProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<SigPromptState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = static_cast<SigPromptState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return TRUE;
    }
    if (!st) return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == IDOK) {
            wchar_t buf[256]{};
            GetWindowTextW(st->edit, buf, _countof(buf));
            st->text = buf;
            st->accepted = true;
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        } else if (id == IDCANCEL) {
            st->done = true;
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        st->done = true;
        DestroyWindow(hwnd);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
} // namespace

void UIManager::PromptSignatureEdit() {
    const wchar_t* kCls = L"KleeWallpaper_SigPrompt";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SigPromptProc;
    wc.hInstance = m_hInstance;
    wc.hCursor = m_cursorArrow;
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kCls;
    RegisterClassExW(&wc);

    SigPromptState st;
    st.text = m_cfg.desktopSignature;

    int dlgW = Dpi(420);
    int dlgH = Dpi(165);
    RECT pr{};
    GetWindowRect(m_hwnd, &pr);
    int px = pr.left + (pr.right - pr.left - dlgW) / 2;
    int py = pr.top + (pr.bottom - pr.top - dlgH) / 2;

    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kCls,
        L"编辑桌面署名 / 语录",
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        px, py, dlgW, dlgH,
        m_hwnd, nullptr, m_hInstance, &st);
    if (!dlg) return;

    st.font = CreateFontW(-Dpi(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");

    HWND lbl = CreateWindowW(L"STATIC", L"输入想显示在桌面右下角的小署名或短句（留空即不显示）：",
                             WS_CHILD | WS_VISIBLE, Dpi(16), Dpi(14), dlgW - Dpi(36), Dpi(22),
                             dlg, nullptr, m_hInstance, nullptr);
    st.edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", st.text.c_str(),
                              WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                              Dpi(16), Dpi(42), dlgW - Dpi(38), Dpi(28),
                              dlg, reinterpret_cast<HMENU>(101), m_hInstance, nullptr);
    st.okBtn = CreateWindowW(L"BUTTON", L"保存并应用",
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                             dlgW - Dpi(206), Dpi(86), Dpi(96), Dpi(30),
                             dlg, reinterpret_cast<HMENU>(IDOK), m_hInstance, nullptr);
    st.cancelBtn = CreateWindowW(L"BUTTON", L"取消",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                 dlgW - Dpi(102), Dpi(86), Dpi(80), Dpi(30),
                                 dlg, reinterpret_cast<HMENU>(IDCANCEL), m_hInstance, nullptr);

    SendMessageW(lbl, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
    SendMessageW(st.edit, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
    SendMessageW(st.okBtn, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);
    SendMessageW(st.cancelBtn, WM_SETFONT, reinterpret_cast<WPARAM>(st.font), TRUE);

    EnableWindow(m_hwnd, FALSE);
    ShowWindow(dlg, SW_SHOW);
    SetFocus(st.edit);
    SendMessageW(st.edit, EM_SETSEL, 0, -1);

    MSG msg{};
    while (!st.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    EnableWindow(m_hwnd, TRUE);
    SetForegroundWindow(m_hwnd);
    if (st.font) DeleteObject(st.font);

    if (st.accepted) {
        m_cfg.desktopSignature = st.text;
        m_cfg.showDesktopSignature = !st.text.empty();
        ConfigManager::Save(m_cfg);
        SyncOverlayConfig();
        ShowToast(st.text.empty() ? L"已清空并关闭桌面署名" : L"已更新桌面署名");
    }
}

void UIManager::HideToTray(bool showHint) {
    ShowWindow(m_hwnd, SW_HIDE);
    DiscardDeviceResources();
    SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
    if (showHint && !m_shownTrayHint && m_trayCreated) {
        m_shownTrayHint = true;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = m_hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = NIIF_INFO | NIIF_NOSOUND;
        wcscpy_s(nid.szInfoTitle, L"可莉壁纸仍在后台运行");
        wcscpy_s(nid.szInfo, L"已收起至右下角系统托盘：双击图标可重新打开，右键可暂停或彻底退出。");
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }
}

void UIManager::ShowToast(const std::wstring& msg) {
    m_toastText = msg;
    m_toastExpireTick = GetTickCount64() + 2200;
    SetTimer(m_hwnd, TIMER_TOAST, 2300, nullptr);
    if (IsWindowVisible(m_hwnd)) {
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void UIManager::ApplyWallpaper(const std::wstring& path) {
    if (path.empty()) return;
    ConfigManager::AddVideoIfUnique(m_cfg.playlist, path);
    m_cfg.currentVideo = path;
    m_lastRotateTick = GetTickCount64();
    ConfigManager::Save(m_cfg);

    if (!m_desktopHost.IsValid()) {
        RebuildDesktopAndReattach();
    }
    m_videoEngine.SetUserPaused(false);
    m_videoEngine.LoadVideo(path);
    RequestThumbnail(path);
    UpdateTrayTooltip();
    ShowToast(L"已更换壁纸：" + GetFileNameNoExt(path));
}

void UIManager::NextWallpaper() {
    if (m_cfg.playlist.empty()) return;
    size_t idx = 0;
    for (size_t i = 0; i < m_cfg.playlist.size(); ++i) {
        if (_wcsicmp(m_cfg.playlist[i].c_str(), m_cfg.currentVideo.c_str()) == 0) {
            idx = (i + 1) % m_cfg.playlist.size();
            break;
        }
    }
    ApplyWallpaper(m_cfg.playlist[idx]);
}

void UIManager::PrevWallpaper() {
    if (m_cfg.playlist.empty()) return;
    size_t n = m_cfg.playlist.size();
    size_t idx = 0;
    for (size_t i = 0; i < n; ++i) {
        if (_wcsicmp(m_cfg.playlist[i].c_str(), m_cfg.currentVideo.c_str()) == 0) {
            idx = (i + n - 1) % n;
            break;
        }
    }
    ApplyWallpaper(m_cfg.playlist[idx]);
}

void UIManager::AddVideosFromDialog() {
    std::vector<wchar_t> buffer(32768, L'\0');
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_hwnd;
    ofn.lpstrFilter = L"视频壁纸文件 (*.mp4;*.mkv;*.mov;*.wmv;*.avi;*.webm)\0*.mp4;*.m4v;*.mkv;*.mov;*.wmv;*.avi;*.webm\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = buffer.data();
    ofn.nMaxFile = static_cast<DWORD>(buffer.size());
    ofn.lpstrTitle = L"选择动态壁纸视频（支持多选）";
    ofn.Flags = OFN_EXPLORER | OFN_ALLOWMULTISELECT | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;

    if (!GetOpenFileNameW(&ofn)) return;

    std::vector<std::wstring> selected;
    const wchar_t* p = buffer.data();
    std::wstring first = p;
    p += first.size() + 1;
    if (*p == L'\0') {
        selected.push_back(first);
    } else {
        while (*p != L'\0') {
            std::wstring name = p;
            selected.push_back(first + L"\\" + name);
            p += name.size() + 1;
        }
    }

    size_t beforeCount = m_cfg.playlist.size();
    std::wstring firstAdded;
    for (const auto& f : selected) {
        if (ConfigManager::IsSupportedVideoFile(f)) {
            ConfigManager::AddVideoIfUnique(m_cfg.playlist, f);
            RequestThumbnail(f);
            if (firstAdded.empty()) firstAdded = f;
        }
    }

    size_t added = m_cfg.playlist.size() - beforeCount;
    if (!firstAdded.empty()) {
        m_activeTab = PageTab::Wallpapers;
        ApplyWallpaper(firstAdded);
        if (added > 1) {
            wchar_t msg[96]{};
            swprintf_s(msg, L"已添加 %zu 个视频并开始播放", added);
            ShowToast(msg);
        }
    } else {
        ConfigManager::Save(m_cfg);
        ShowToast(L"所选视频已在列表中或格式不受支持");
    }
}

void UIManager::AddFolderFromDialog() {
    IFileDialog* pfd = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd)))) {
        return;
    }
    DWORD options = 0;
    pfd->GetOptions(&options);
    pfd->SetOptions(options | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST);
    pfd->SetTitle(L"选择包含视频壁纸的文件夹");

    if (SUCCEEDED(pfd->Show(m_hwnd))) {
        IShellItem* psi = nullptr;
        if (SUCCEEDED(pfd->GetResult(&psi))) {
            PWSTR pszPath = nullptr;
            if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
                size_t beforeCount = m_cfg.playlist.size();
                auto found = ConfigManager::ScanFolderForVideos(pszPath, true);
                for (const auto& f : found) {
                    ConfigManager::AddVideoIfUnique(m_cfg.playlist, f);
                    RequestThumbnail(f);
                }
                size_t added = m_cfg.playlist.size() - beforeCount;
                m_activeTab = PageTab::Wallpapers;
                if (m_cfg.currentVideo.empty() && !m_cfg.playlist.empty()) {
                    ApplyWallpaper(m_cfg.playlist.front());
                } else {
                    ConfigManager::Save(m_cfg);
                    wchar_t msg[96]{};
                    if (added > 0) {
                        swprintf_s(msg, L"已从文件夹导入 %zu 个视频", added);
                    } else {
                        swprintf_s(msg, L"该文件夹未发现新的视频文件");
                    }
                    ShowToast(msg);
                }
                CoTaskMemFree(pszPath);
            }
            psi->Release();
        }
    }
    pfd->Release();
}

void UIManager::HandleDropFiles(HDROP hDrop) {
    UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
    std::wstring firstAdded;
    size_t beforeCount = m_cfg.playlist.size();

    for (UINT i = 0; i < count; ++i) {
        wchar_t path[MAX_PATH * 2]{};
        if (DragQueryFileW(hDrop, i, path, _countof(path))) {
            DWORD attr = GetFileAttributesW(path);
            if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                auto found = ConfigManager::ScanFolderForVideos(path, true);
                for (const auto& f : found) {
                    ConfigManager::AddVideoIfUnique(m_cfg.playlist, f);
                    RequestThumbnail(f);
                    if (firstAdded.empty()) firstAdded = f;
                }
            } else if (ConfigManager::IsSupportedVideoFile(path)) {
                ConfigManager::AddVideoIfUnique(m_cfg.playlist, path);
                RequestThumbnail(path);
                if (firstAdded.empty()) firstAdded = path;
            }
        }
    }
    DragFinish(hDrop);

    if (!firstAdded.empty()) {
        m_activeTab = PageTab::Wallpapers;
        size_t added = m_cfg.playlist.size() - beforeCount;
        ApplyWallpaper(firstAdded);
        if (added > 1) {
            wchar_t msg[96]{};
            swprintf_s(msg, L"已拖入导入 %zu 个视频", added);
            ShowToast(msg);
        }
    } else {
        ShowToast(L"请拖入 MP4 / MKV / MOV / WMV / AVI / WEBM 视频文件");
    }
}

void UIManager::RemoveVideoAt(int index) {
    if (index < 0 || index >= static_cast<int>(m_cfg.playlist.size())) return;
    bool wasCurrent = (_wcsicmp(m_cfg.playlist[index].c_str(), m_cfg.currentVideo.c_str()) == 0);
    m_cfg.playlist.erase(m_cfg.playlist.begin() + index);

    if (wasCurrent) {
        if (!m_cfg.playlist.empty()) {
            m_cfg.currentVideo = m_cfg.playlist.front();
            m_videoEngine.LoadVideo(m_cfg.currentVideo);
        } else {
            m_cfg.currentVideo.clear();
            m_videoEngine.UnloadVideo();
        }
    }
    ConfigManager::Save(m_cfg);
    UpdateTrayTooltip();
    ShowToast(L"已从列表移除（原视频文件未被删除）");
}

void UIManager::OpenFileInExplorer(const std::wstring& path) {
    if (path.empty()) return;
    std::wstring args = L"/select,\"" + path + L"\"";
    ShellExecuteW(m_hwnd, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

void UIManager::OpenConfigDirectory() {
    std::wstring cfgFile = m_cfg.configPath.empty() ? ConfigManager::GetDefaultConfigPath() : m_cfg.configPath;
    if (GetFileAttributesW(cfgFile.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring args = L"/select,\"" + cfgFile + L"\"";
        ShellExecuteW(m_hwnd, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(m_hwnd, L"open", ConfigManager::GetExeDirectory().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void UIManager::RebuildDesktopAndReattach() {
    m_videoEngine.DetachOutputs();
    if (m_desktopHost.RebuildWindows(m_cfg.monitorMode)) {
        m_videoEngine.AttachOutputs(m_desktopHost.GetWindows());
    }
}

void UIManager::EvaluateSmartPause() {
    SmartPauseState st = m_smartPause.Evaluate(m_cfg, m_hwnd);
    bool changed = (st.shouldPause != m_lastSmartState.shouldPause) || (st.reason != m_lastSmartState.reason);
    m_lastSmartState = st;
    if (m_videoEngine.IsSmartPaused() != st.shouldPause) {
        m_videoEngine.SetSmartPaused(st.shouldPause);
        UpdateTrayTooltip();
        changed = true;
    }
    if (changed && IsWindowVisible(m_hwnd)) {
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void UIManager::CheckAutoRotate() {
    if (m_cfg.rotateMinutes <= 0 || m_cfg.playlist.size() <= 1) return;
    if (m_videoEngine.IsEffectivelyPaused()) return;

    ULONGLONG intervalMs = static_cast<ULONGLONG>(m_cfg.rotateMinutes) * 60ULL * 1000ULL;
    ULONGLONG now = GetTickCount64();
    if (now - m_lastRotateTick >= intervalMs) {
        m_lastRotateTick = now;
        NextWallpaper();
    }
}

void UIManager::RequestThumbnail(const std::wstring& path) {
    if (path.empty()) return;
    {
        std::lock_guard<std::mutex> lock(m_thumbMutex);
        if (m_thumbPixels.count(path) || m_thumbPending.count(path)) return;
        m_thumbPending[path] = true;
        m_thumbQueue.push_back(path);
    }
    if (m_thumbEvent) SetEvent(m_thumbEvent);
}

DWORD WINAPI UIManager::ThumbWorkerProc(LPVOID param) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    static_cast<UIManager*>(param)->ThumbWorkerLoop();
    CoUninitialize();
    return 0;
}

void UIManager::ThumbWorkerLoop() {
    while (true) {
        std::wstring path;
        {
            std::lock_guard<std::mutex> lock(m_thumbMutex);
            if (m_thumbStop) break;
            if (!m_thumbQueue.empty()) {
                path = m_thumbQueue.front();
                m_thumbQueue.erase(m_thumbQueue.begin());
            }
        }
        if (path.empty()) {
            WaitForSingleObject(m_thumbEvent, INFINITE);
            continue;
        }

        ThumbPixels px;
        bool ok = false;
        IShellItem* psi = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&psi))) && psi) {
            IShellItemImageFactory* factory = nullptr;
            if (SUCCEEDED(psi->QueryInterface(IID_PPV_ARGS(&factory))) && factory) {
                HBITMAP hBmp = nullptr;
                HRESULT hr = factory->GetImage(SIZE{480, 270}, SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT | SIIGBF_THUMBNAILONLY, &hBmp);
                if (FAILED(hr) || !hBmp) {
                    hr = factory->GetImage(SIZE{480, 270}, SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT, &hBmp);
                }
                if (SUCCEEDED(hr) && hBmp) {
                    ok = ExtractBitmapPixels(hBmp, px.width, px.height, px.bgra);
                    DeleteObject(hBmp);
                }
                factory->Release();
            }
            psi->Release();
        }

        if (m_thumbStop) break;

        auto* res = new ThumbResult{path, ok ? std::move(px) : ThumbPixels{}};
        if (!PostMessageW(m_hwnd, WM_APP_THUMB_READY, 0, reinterpret_cast<LPARAM>(res))) {
            delete res;
        }
    }
}

int UIManager::HitTest(POINT pt, ControlHit& outHit) const {
    for (int i = static_cast<int>(m_hits.size()) - 1; i >= 0; --i) {
        if (PtInRect(&m_hits[i].rect, pt)) {
            outHit = m_hits[i];
            return i;
        }
    }
    outHit = ControlHit{};
    return -1;
}

void UIManager::UpdateVolumeFromMouseX(int x) {
    int left = m_volumeTrackRect.left;
    int width = std::max(1L, m_volumeTrackRect.right - m_volumeTrackRect.left);
    int pct = std::clamp(((x - left) * 100) / width, 0, 100);
    if (pct != m_cfg.volume || (pct > 0 && m_cfg.muted)) {
        m_cfg.volume = pct;
        if (pct > 0 && m_cfg.muted) {
            m_cfg.muted = false;
            m_videoEngine.SetMuted(false);
        }
        m_videoEngine.SetVolume(pct);
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

LRESULT CALLBACK UIManager::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    UIManager* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<UIManager*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hwnd;
    } else {
        self = reinterpret_cast<UIManager*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT UIManager::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (m_msgTaskbarCreated != 0 && msg == m_msgTaskbarCreated) {
        m_trayCreated = false;
        CreateTrayIcon();
        RebuildDesktopAndReattach();
        return 0;
    }

    switch (msg) {
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = Dpi(860);
        mmi->ptMinTrackSize.y = Dpi(560);
        return 0;
    }
    case WM_SIZE: {
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_DPICHANGED: {
        m_dpi = HIWORD(wParam);
        RECT* prc = reinterpret_cast<RECT*>(lParam);
        SetWindowPos(m_hwnd, nullptr, prc->left, prc->top,
                     prc->right - prc->left, prc->bottom - prc->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_SETTINGCHANGE: {
        if (lParam && wcscmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) {
            UpdateTitleBarTheme();
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_DISPLAYCHANGE: {
        RebuildDesktopAndReattach();
        return 0;
    }
    case WM_WTSSESSION_CHANGE: {
        m_smartPause.HandleSessionChange(wParam);
        EvaluateSmartPause();
        return 0;
    }
    case WM_POWERBROADCAST: {
        if (wParam == PBT_POWERSETTINGCHANGE) {
            m_smartPause.HandlePowerSettingBroadcast(lParam);
            EvaluateSmartPause();
        }
        return TRUE;
    }
    case WM_TIMER: {
        if (wParam == TIMER_SMART_PAUSE) {
            EvaluateSmartPause();
            CheckAutoRotate();
        } else if (wParam == TIMER_UI_REFRESH) {
            if (!m_desktopHost.IsValid() && !m_cfg.currentVideo.empty()) {
                RebuildDesktopAndReattach();
            }
            m_videoEngine.RefreshOverlayIfMinuteChanged();
            if (IsWindowVisible(m_hwnd)) {
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
        } else if (wParam == TIMER_TOAST) {
            KillTimer(m_hwnd, TIMER_TOAST);
            m_toastText.clear();
            m_toastExpireTick = 0;
            if (IsWindowVisible(m_hwnd)) {
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT) {
            if (m_activeDragKind != ControlHit::Kind::None && m_cursorHand) {
                SetCursor(m_cursorHand);
                return TRUE;
            }
            if (m_hoverIndex >= 0 && m_cursorHand) {
                SetCursor(m_cursorHand);
                return TRUE;
            }
        }
        return DefWindowProcW(m_hwnd, msg, wParam, lParam);
    }
    case WM_KEYDOWN: {
        if (wParam == VK_SPACE) {
            bool paused = !m_videoEngine.IsUserPaused();
            m_videoEngine.SetUserPaused(paused);
            UpdateTrayTooltip();
            ShowToast(paused ? L"已暂停动态壁纸" : L"已恢复壁纸播放");
            return 0;
        } else if (wParam == VK_RIGHT) {
            NextWallpaper();
            return 0;
        } else if (wParam == VK_LEFT) {
            PrevWallpaper();
            return 0;
        } else if (wParam == 'M' || wParam == 'm') {
            m_cfg.muted = !m_cfg.muted;
            m_videoEngine.SetMuted(m_cfg.muted);
            ConfigManager::Save(m_cfg);
            ShowToast(m_cfg.muted ? L"壁纸已静音" : L"已取消壁纸静音");
            return 0;
        } else if (wParam == VK_F1) {
            m_activeTab = PageTab::Guide;
            m_hoverIndex = -1;
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return 0;
        }
        break;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(m_hwnd, &ps);
        Paint(hdc);
        EndPaint(m_hwnd, &ps);
        return 0;
    }
    case WM_PRINTCLIENT: {
        Paint(reinterpret_cast<HDC>(wParam));
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        if (m_draggingVolume) {
            UpdateVolumeFromMouseX(pt.x);
            return 0;
        }
        if (m_activeDragKind != ControlHit::Kind::None) {
            auto sliderNorm = [&](const RECT& r) -> double {
                double w = std::max(1.0, static_cast<double>(r.right - r.left));
                return std::clamp((static_cast<double>(pt.x) - r.left) / w, 0.0, 1.0);
            };
            double cw = std::max(1.0, static_cast<double>(m_previewCanvasRect.right - m_previewCanvasRect.left));
            double ch = std::max(1.0, static_cast<double>(m_previewCanvasRect.bottom - m_previewCanvasRect.top));

            switch (m_activeDragKind) {
            case ControlHit::Kind::SliderClockScale:
                m_cfg.clockScalePct = std::clamp(static_cast<int>(std::lround(50.0 + sliderNorm(m_sliderRects[0]) * 150.0)), 50, 200);
                break;
            case ControlHit::Kind::SliderClockOpacity:
                m_cfg.clockOpacityPct = std::clamp(static_cast<int>(std::lround(20.0 + sliderNorm(m_sliderRects[1]) * 80.0)), 20, 100);
                break;
            case ControlHit::Kind::SliderSigScale:
                m_cfg.sigScalePct = std::clamp(static_cast<int>(std::lround(30.0 + sliderNorm(m_sliderRects[2]) * 220.0)), 30, 250);
                break;
            case ControlHit::Kind::SliderSigOpacity:
                m_cfg.sigOpacityPct = std::clamp(static_cast<int>(std::lround(15.0 + sliderNorm(m_sliderRects[3]) * 85.0)), 15, 100);
                break;
            case ControlHit::Kind::SliderSigRotation:
                m_cfg.sigRotationDeg = std::clamp(static_cast<int>(std::lround(-180.0 + sliderNorm(m_sliderRects[4]) * 360.0)), -180, 180);
                break;
            case ControlHit::Kind::WidgetClockDrag:
                if (!m_cfg.overlayLocked) {
                    m_cfg.clockXPct = std::clamp(m_dragStartXPct + (pt.x - m_dragLastPt.x) / cw, 0.04, 0.96);
                    m_cfg.clockYPct = std::clamp(m_dragStartYPct + (pt.y - m_dragLastPt.y) / ch, 0.04, 0.96);
                }
                break;
            case ControlHit::Kind::WidgetClockScale:
                if (!m_cfg.overlayLocked) {
                    double ccx = m_previewCanvasRect.left + m_cfg.clockXPct * cw;
                    double ccy = m_previewCanvasRect.top + m_cfg.clockYPct * ch;
                    double dist = std::hypot(pt.x - ccx, pt.y - ccy);
                    double refDist = std::max(18.0, 0.5 * std::hypot(300.0 * (ch / 1080.0), 114.0 * (ch / 1080.0)));
                    m_cfg.clockScalePct = std::clamp(static_cast<int>(std::lround((dist / refDist) * 100.0)), 50, 200);
                }
                break;
            case ControlHit::Kind::WidgetSigDrag:
                if (!m_cfg.overlayLocked) {
                    m_cfg.sigXPct = std::clamp(m_dragStartXPct + (pt.x - m_dragLastPt.x) / cw, 0.04, 0.96);
                    m_cfg.sigYPct = std::clamp(m_dragStartYPct + (pt.y - m_dragLastPt.y) / ch, 0.04, 0.96);
                }
                break;
            case ControlHit::Kind::WidgetSigScale:
                if (!m_cfg.overlayLocked) {
                    double scx = m_previewCanvasRect.left + m_cfg.sigXPct * cw;
                    double scy = m_previewCanvasRect.top + m_cfg.sigYPct * ch;
                    double dist = std::hypot(pt.x - scx, pt.y - scy);
                    double refDist = std::max(14.0, 0.5 * (220.0 * (ch / 1080.0)));
                    m_cfg.sigScalePct = std::clamp(static_cast<int>(std::lround((dist / refDist) * 100.0)), 30, 250);
                }
                break;
            case ControlHit::Kind::WidgetSigRotate:
                if (!m_cfg.overlayLocked) {
                    double scx = m_previewCanvasRect.left + m_cfg.sigXPct * cw;
                    double scy = m_previewCanvasRect.top + m_cfg.sigYPct * ch;
                    double ang = std::atan2(pt.x - scx, -(pt.y - scy)) * 180.0 / 3.14159265358979;
                    m_cfg.sigRotationDeg = std::clamp(static_cast<int>(std::lround(ang)), -180, 180);
                }
                break;
            default:
                break;
            }
            SyncOverlayConfig();
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return 0;
        }
        TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, m_hwnd, 0};
        TrackMouseEvent(&tme);

        ControlHit hit;
        int idx = HitTest(pt, hit);
        if (idx != m_hoverIndex || m_activeTab == PageTab::Widgets) {
            m_hoverIndex = idx;
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE: {
        if (m_hoverIndex != -1) {
            m_hoverIndex = -1;
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        ControlHit hit;
        if (HitTest(pt, hit) >= 0) {
            switch (hit.kind) {
            case ControlHit::Kind::NavTab:
                m_activeTab = static_cast<PageTab>(std::clamp(hit.param, 0, 3));
                m_hoverIndex = -1;
                InvalidateRect(m_hwnd, nullptr, FALSE);
                break;
            case ControlHit::Kind::ThemeOption: {
                m_cfg.themeMode = static_cast<ThemeMode>(std::clamp(hit.param, 0, 2));
                ConfigManager::Save(m_cfg);
                UpdateTitleBarTheme();
                const wchar_t* names[3] = {L"已切换为跟随系统主题", L"已切换为日间浅色模式", L"已切换为夜间深色模式"};
                ShowToast(names[static_cast<int>(m_cfg.themeMode)]);
                break;
            }
            case ControlHit::Kind::BtnAddVideo:
            case ControlHit::Kind::EmptyDropAdd:
                AddVideosFromDialog();
                break;
            case ControlHit::Kind::BtnAddFolder:
                AddFolderFromDialog();
                break;
            case ControlHit::Kind::BtnPrev:
                PrevWallpaper();
                break;
            case ControlHit::Kind::BtnPlayPause: {
                bool paused = !m_videoEngine.IsUserPaused();
                m_videoEngine.SetUserPaused(paused);
                UpdateTrayTooltip();
                ShowToast(paused ? L"已暂停动态壁纸" : L"已恢复壁纸播放");
                break;
            }
            case ControlHit::Kind::BtnNext:
                NextWallpaper();
                break;
            case ControlHit::Kind::BtnMute:
                m_cfg.muted = !m_cfg.muted;
                m_videoEngine.SetMuted(m_cfg.muted);
                ConfigManager::Save(m_cfg);
                ShowToast(m_cfg.muted ? L"壁纸已静音" : L"已取消壁纸静音");
                break;
            case ControlHit::Kind::VolumeSlider:
                m_draggingVolume = true;
                SetCapture(m_hwnd);
                UpdateVolumeFromMouseX(pt.x);
                break;
            case ControlHit::Kind::ScaleMode:
                m_cfg.scaleMode = static_cast<ScaleMode>(hit.param);
                m_videoEngine.SetScaleMode(m_cfg.scaleMode);
                ConfigManager::Save(m_cfg);
                ShowToast(L"已切换画面适配方式");
                break;
            case ControlHit::Kind::MonitorMode:
                if (static_cast<int>(m_cfg.monitorMode) != hit.param) {
                    m_cfg.monitorMode = static_cast<MultiMonitorMode>(hit.param);
                    ConfigManager::Save(m_cfg);
                    RebuildDesktopAndReattach();
                    ShowToast(L"已更新多显示器模式");
                }
                break;
            case ControlHit::Kind::SpeedOption:
                m_cfg.playbackRatePct = hit.param;
                m_videoEngine.SetPlaybackRate(hit.param);
                ConfigManager::Save(m_cfg);
                ShowToast(L"已切换播放倍速");
                break;
            case ControlHit::Kind::RotateOption:
                m_cfg.rotateMinutes = hit.param;
                m_lastRotateTick = GetTickCount64();
                ConfigManager::Save(m_cfg);
                ShowToast(hit.param == 0 ? L"已关闭定时轮播" : L"已开启定时轮播壁纸");
                break;
            case ControlHit::Kind::ToggleFullscreenPause:
                m_cfg.pauseOnFullscreen = !m_cfg.pauseOnFullscreen;
                ConfigManager::Save(m_cfg);
                EvaluateSmartPause();
                ShowToast(m_cfg.pauseOnFullscreen ? L"已开启全屏自动暂停" : L"已关闭全屏自动暂停");
                break;
            case ControlHit::Kind::ToggleMaximizedPause:
                m_cfg.pauseOnMaximized = !m_cfg.pauseOnMaximized;
                ConfigManager::Save(m_cfg);
                EvaluateSmartPause();
                ShowToast(m_cfg.pauseOnMaximized ? L"已开启窗口最大化暂停" : L"已关闭窗口最大化暂停");
                break;
            case ControlHit::Kind::ToggleBatteryPause:
                m_cfg.pauseOnBattery = !m_cfg.pauseOnBattery;
                ConfigManager::Save(m_cfg);
                EvaluateSmartPause();
                ShowToast(m_cfg.pauseOnBattery ? L"已开启电池省电暂停" : L"已关闭电池省电暂停");
                break;
            case ControlHit::Kind::BtnToggleOverlayLock:
                m_cfg.overlayLocked = !m_cfg.overlayLocked;
                ConfigManager::Save(m_cfg);
                ShowToast(m_cfg.overlayLocked ? L"已锁定桌面组件位置 · 悬停无打扰沉浸中" : L"已解锁桌面组件 · 可拖拽/缩放/旋转");
                InvalidateRect(m_hwnd, nullptr, FALSE);
                break;
            case ControlHit::Kind::ToggleDesktopClock:
                m_cfg.showDesktopClock = !m_cfg.showDesktopClock;
                ConfigManager::Save(m_cfg);
                SyncOverlayConfig();
                ShowToast(m_cfg.showDesktopClock ? L"已开启桌面极简时钟" : L"已关闭桌面时钟");
                break;
            case ControlHit::Kind::BtnResetClockPos:
                m_cfg.clockXPct = 0.14;
                m_cfg.clockYPct = 0.40;
                m_cfg.clockScalePct = 100;
                ConfigManager::Save(m_cfg);
                SyncOverlayConfig();
                ShowToast(L"已还原桌面时钟默认位置与大小");
                break;
            case ControlHit::Kind::ToggleDesktopSignature:
                m_cfg.showDesktopSignature = !m_cfg.showDesktopSignature;
                ConfigManager::Save(m_cfg);
                SyncOverlayConfig();
                ShowToast(m_cfg.showDesktopSignature ? L"已开启桌面个人署名" : L"已关闭桌面个人署名");
                break;
            case ControlHit::Kind::SigModeOption:
                m_cfg.signatureMode = std::clamp(hit.param, 0, 1);
                ConfigManager::Save(m_cfg);
                SyncOverlayConfig();
                ShowToast(m_cfg.signatureMode == 1 ? L"已切换为透明 PNG 图片署名模式" : L"已切换为文字署名模式");
                break;
            case ControlHit::Kind::BtnEditSignature:
                PromptSignatureEdit();
                break;
            case ControlHit::Kind::BtnPickSignaturePng:
                PickSignaturePngFromDialog();
                break;
            case ControlHit::Kind::BtnResetSigRot:
                m_cfg.sigRotationDeg = 0;
                ConfigManager::Save(m_cfg);
                SyncOverlayConfig();
                ShowToast(L"署名旋转角度已归零");
                break;
            case ControlHit::Kind::BtnResetSigPos:
                m_cfg.sigXPct = 0.84;
                m_cfg.sigYPct = 0.88;
                m_cfg.sigScalePct = 100;
                m_cfg.sigRotationDeg = 0;
                ConfigManager::Save(m_cfg);
                SyncOverlayConfig();
                ShowToast(L"已还原署名默认位置、大小与角度");
                break;
            case ControlHit::Kind::SliderClockScale:
            case ControlHit::Kind::SliderClockOpacity:
            case ControlHit::Kind::SliderSigScale:
            case ControlHit::Kind::SliderSigOpacity:
            case ControlHit::Kind::SliderSigRotation:
            case ControlHit::Kind::WidgetClockDrag:
            case ControlHit::Kind::WidgetClockScale:
            case ControlHit::Kind::WidgetSigDrag:
            case ControlHit::Kind::WidgetSigScale:
            case ControlHit::Kind::WidgetSigRotate:
                m_activeDragKind = hit.kind;
                m_dragLastPt = pt;
                m_dragStartXPct = (hit.kind == ControlHit::Kind::WidgetClockDrag) ? m_cfg.clockXPct : m_cfg.sigXPct;
                m_dragStartYPct = (hit.kind == ControlHit::Kind::WidgetClockDrag) ? m_cfg.clockYPct : m_cfg.sigYPct;
                SetCapture(m_hwnd);
                SendMessageW(m_hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(pt.x, pt.y));
                break;
            case ControlHit::Kind::ToggleAutoStart:
                m_cfg.autoStart = !m_cfg.autoStart;
                ConfigManager::SetAutoStartEnabled(m_cfg.autoStart);
                ShowToast(m_cfg.autoStart ? L"已设置开机自动启动" : L"已取消开机自动启动");
                break;
            case ControlHit::Kind::ToggleStartMinimized:
                m_cfg.startMinimized = !m_cfg.startMinimized;
                ConfigManager::Save(m_cfg);
                ShowToast(m_cfg.startMinimized ? L"下次启动将直接隐藏到托盘" : L"下次启动将显示管理界面");
                break;
            case ControlHit::Kind::BtnOpenConfigDir:
                OpenConfigDirectory();
                break;
            case ControlHit::Kind::BtnMinimizeTray:
                HideToTray(true);
                break;
            case ControlHit::Kind::BtnExitApp:
                DestroyWindow(m_hwnd);
                break;
            case ControlHit::Kind::CardSelect:
                if (hit.param >= 0 && hit.param < static_cast<int>(m_cfg.playlist.size())) {
                    ApplyWallpaper(m_cfg.playlist[hit.param]);
                }
                break;
            case ControlHit::Kind::CardOpenFolder:
                if (hit.param >= 0 && hit.param < static_cast<int>(m_cfg.playlist.size())) {
                    OpenFileInExplorer(m_cfg.playlist[hit.param]);
                }
                break;
            case ControlHit::Kind::CardRemove:
                RemoveVideoAt(hit.param);
                break;
            default:
                break;
            }
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (m_draggingVolume) {
            m_draggingVolume = false;
            ReleaseCapture();
            ConfigManager::Save(m_cfg);
        }
        if (m_activeDragKind != ControlHit::Kind::None) {
            m_activeDragKind = ControlHit::Kind::None;
            ReleaseCapture();
            ConfigManager::Save(m_cfg);
            SyncOverlayConfig();
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        int tabIdx = static_cast<int>(m_activeTab);
        m_scrollY[tabIdx] = std::clamp(m_scrollY[tabIdx] - (delta / 120) * Dpi(64), 0, m_maxScrollY[tabIdx]);
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_DROPFILES: {
        HandleDropFiles(reinterpret_cast<HDROP>(wParam));
        return 0;
    }
    case WM_APP_TRAY: {
        UINT ev = LOWORD(lParam);
        if (ev == WM_LBUTTONUP || ev == WM_LBUTTONDBLCLK) {
            ShowManagerWindow();
        } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            ShowTrayMenu();
        }
        return 0;
    }
    case WM_APP_MEDIA_EVENT: {
        if (wParam == 4) {
            RebuildDesktopAndReattach();
            if (!m_cfg.currentVideo.empty()) {
                m_videoEngine.LoadVideo(m_cfg.currentVideo);
            }
        }
        UpdateTrayTooltip();
        if (IsWindowVisible(m_hwnd)) {
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_APP_THUMB_READY: {
        auto* res = reinterpret_cast<ThumbResult*>(lParam);
        if (res) {
            {
                std::lock_guard<std::mutex> lock(m_thumbMutex);
                m_thumbPending.erase(res->path);
                if (!res->pixels.bgra.empty()) {
                    m_thumbPixels[res->path] = std::move(res->pixels);
                }
            }
            delete res;
            if (IsWindowVisible(m_hwnd)) {
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_APP_SHOW_MANAGER: {
        ShowManagerWindow();
        return 0;
    }
    case WM_COPYDATA: {
        auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (cds && cds->dwData == 1 && cds->lpData && cds->cbData >= sizeof(wchar_t)) {
            std::wstring path(static_cast<const wchar_t*>(cds->lpData));
            if (ConfigManager::IsSupportedVideoFile(path)) {
                ApplyWallpaper(path);
            }
        }
        return TRUE;
    }
    case WM_CLOSE: {
        HideToTray(true);
        return 0;
    }
    case WM_DESTROY: {
        Shutdown();
        PostQuitMessage(0);
        return 0;
    }
    default:
        return DefWindowProcW(m_hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(m_hwnd, msg, wParam, lParam);
}
