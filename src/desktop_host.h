#pragma once

#include "config.h"
#include <windows.h>
#include <vector>

struct MonitorHostWindow {
    HWND hwnd = nullptr;
    RECT screenRect{};
    int width = 0;
    int height = 0;
};

class DesktopHost {
public:
    DesktopHost() = default;
    ~DesktopHost();

    DesktopHost(const DesktopHost&) = delete;
    DesktopHost& operator=(const DesktopHost&) = delete;

    bool Initialize(HINSTANCE hInstance, MultiMonitorMode mode);
    bool RebuildWindows(MultiMonitorMode mode);
    void Destroy();

    const std::vector<MonitorHostWindow>& GetWindows() const { return m_windows; }
    bool IsValid() const;
    HWND GetParentDesktopWindow() const { return m_parentHwnd; }

private:
    bool FindDesktopParent(HWND& outParent, HWND& outDefView, bool& outParentIsProgman);
    static LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    HINSTANCE m_hInstance = nullptr;
    MultiMonitorMode m_mode = MultiMonitorMode::PerMonitorClone;
    HWND m_parentHwnd = nullptr;
    HWND m_defViewHwnd = nullptr;
    bool m_parentIsProgman = false;
    bool m_classRegistered = false;
    std::vector<MonitorHostWindow> m_windows;
};
