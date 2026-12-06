#pragma once

#include "config.h"
#include <windows.h>
#include <string>

struct SmartPauseState {
    bool shouldPause = false;
    std::wstring reason;
};

class SmartPauseMonitor {
public:
    SmartPauseMonitor() = default;
    ~SmartPauseMonitor();

    void Initialize(HWND notifyHwnd);
    void Shutdown();

    void HandleSessionChange(WPARAM wParam);
    void HandlePowerSettingBroadcast(LPARAM lParam);

    SmartPauseState Evaluate(const AppConfig& cfg, HWND ownManagerHwnd) const;

private:
    HWND m_notifyHwnd = nullptr;
    HPOWERNOTIFY m_powerNotify = nullptr;
    bool m_wtsRegistered = false;
    bool m_sessionLocked = false;
    bool m_displayOff = false;
};
