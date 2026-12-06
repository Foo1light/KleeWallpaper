#include "smart_pause.h"
#include <dwmapi.h>
#include <wtsapi32.h>
#include <powrprof.h>

namespace {

bool IsIgnoredDesktopOrShellClass(HWND hwnd) {
    wchar_t cls[128]{};
    if (!GetClassNameW(hwnd, cls, _countof(cls))) return false;
    return wcscmp(cls, L"Progman") == 0 ||
           wcscmp(cls, L"WorkerW") == 0 ||
           wcscmp(cls, L"Shell_TrayWnd") == 0 ||
           wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
           wcscmp(cls, L"NotifyIconOverflowWindow") == 0;
}

bool IsWindowCloaked(HWND hwnd) {
    BOOL cloaked = FALSE;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        return cloaked != FALSE;
    }
    return false;
}

RECT GetVisualWindowRect(HWND hwnd) {
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
        GetWindowRect(hwnd, &r);
    }
    return r;
}

} // namespace

SmartPauseMonitor::~SmartPauseMonitor() {
    Shutdown();
}

void SmartPauseMonitor::Initialize(HWND notifyHwnd) {
    m_notifyHwnd = notifyHwnd;
    if (notifyHwnd) {
        m_wtsRegistered = WTSRegisterSessionNotification(notifyHwnd, NOTIFY_FOR_THIS_SESSION) != FALSE;
        m_powerNotify = RegisterPowerSettingNotification(
            notifyHwnd, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    }
}

void SmartPauseMonitor::Shutdown() {
    if (m_powerNotify) {
        UnregisterPowerSettingNotification(m_powerNotify);
        m_powerNotify = nullptr;
    }
    if (m_wtsRegistered && m_notifyHwnd) {
        WTSUnRegisterSessionNotification(m_notifyHwnd);
        m_wtsRegistered = false;
    }
    m_notifyHwnd = nullptr;
}

void SmartPauseMonitor::HandleSessionChange(WPARAM wParam) {
    if (wParam == WTS_SESSION_LOCK) {
        m_sessionLocked = true;
    } else if (wParam == WTS_SESSION_UNLOCK) {
        m_sessionLocked = false;
    }
}

void SmartPauseMonitor::HandlePowerSettingBroadcast(LPARAM lParam) {
    auto* pbs = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
    if (!pbs) return;
    if (IsEqualGUID(pbs->PowerSetting, GUID_CONSOLE_DISPLAY_STATE) && pbs->DataLength >= sizeof(DWORD)) {
        DWORD state = *reinterpret_cast<const DWORD*>(pbs->Data);
        // 0 = off, 1 = on, 2 = dimmed
        m_displayOff = (state == 0);
    }
}

SmartPauseState SmartPauseMonitor::Evaluate(const AppConfig& cfg, HWND ownManagerHwnd) const {
    if (m_sessionLocked) {
        return {true, L"已锁屏省电"};
    }
    if (m_displayOff) {
        return {true, L"息屏省电"};
    }

    if (cfg.pauseOnBattery) {
        SYSTEM_POWER_STATUS sps{};
        if (GetSystemPowerStatus(&sps) && sps.ACLineStatus == 0) {
            return {true, L"电池省电模式"};
        }
    }

    if (!cfg.pauseOnFullscreen && !cfg.pauseOnMaximized) {
        return {false, L""};
    }

    HWND fg = GetForegroundWindow();
    if (!fg || !IsWindow(fg) || !IsWindowVisible(fg) || IsIconic(fg)) {
        return {false, L""};
    }
    if (fg == ownManagerHwnd || IsIgnoredDesktopOrShellClass(fg) || IsWindowCloaked(fg)) {
        return {false, L""};
    }

    // Ignore tool/popup overlays without full window area
    LONG_PTR exStyle = GetWindowLongPtrW(fg, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) {
        return {false, L""};
    }

    HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) {
        return {false, L""};
    }

    RECT wr = GetVisualWindowRect(fg);
    bool coversMonitor =
        wr.left <= mi.rcMonitor.left + 1 &&
        wr.top <= mi.rcMonitor.top + 1 &&
        wr.right >= mi.rcMonitor.right - 1 &&
        wr.bottom >= mi.rcMonitor.bottom - 1;

    if (cfg.pauseOnFullscreen && coversMonitor) {
        return {true, L"全屏程序运行中"};
    }

    if (cfg.pauseOnMaximized && IsZoomed(fg)) {
        return {true, L"最大化窗口遮挡"};
    }

    return {false, L""};
}
