#include "desktop_host.h"
#include <dwmapi.h>

namespace {

const wchar_t* kHostClassName = L"KleeWallpaper_Host";

struct EnumDefViewData {
    HWND defView = nullptr;
    HWND defViewHost = nullptr;
};

BOOL CALLBACK EnumWindowsFindDefView(HWND hwnd, LPARAM lParam) {
    auto* data = reinterpret_cast<EnumDefViewData*>(lParam);
    HWND defView = FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (defView) {
        data->defView = defView;
        data->defViewHost = hwnd;
        return FALSE;
    }
    return TRUE;
}

struct MonitorCollectData {
    std::vector<RECT> rects;
    RECT primaryRect{};
    bool hasPrimary = false;
};

BOOL CALLBACK EnumMonitorsProc(HMONITOR hMon, HDC, LPRECT, LPARAM lParam) {
    auto* data = reinterpret_cast<MonitorCollectData*>(lParam);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        data->rects.push_back(mi.rcMonitor);
        if (mi.dwFlags & MONITORINFOF_PRIMARY) {
            data->primaryRect = mi.rcMonitor;
            data->hasPrimary = true;
        }
    }
    return TRUE;
}

} // namespace

DesktopHost::~DesktopHost() {
    Destroy();
}

LRESULT CALLBACK DesktopHost::HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1; // DXGI SwapChain paints the entire client area
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

bool DesktopHost::FindDesktopParent(HWND& outParent, HWND& outDefView, bool& outParentIsProgman) {
    outParent = nullptr;
    outDefView = nullptr;
    outParentIsProgman = false;

    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return false;

    // Trigger WorkerW creation behind desktop icons (Win10 & Win11)
    DWORD_PTR result = 0;
    SendMessageTimeoutW(progman, 0x052C, 0xD, 0x1, SMTO_NORMAL, 1000, &result);

    EnumDefViewData found{};
    EnumWindows(EnumWindowsFindDefView, reinterpret_cast<LPARAM>(&found));

    if (!found.defView) {
        // Fallback 0x052C(0, 0)
        SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &result);
        EnumWindows(EnumWindowsFindDefView, reinterpret_cast<LPARAM>(&found));
    }

    if (!found.defView) {
        return false;
    }
    outDefView = found.defView;

    // Classic Win10 / Win11 (<24H2): top-level WorkerW sibling right after defViewHost
    HWND workerW = FindWindowExW(nullptr, found.defViewHost, L"WorkerW", nullptr);
    if (!workerW && FindWindowExW(progman, nullptr, L"WorkerW", nullptr) == nullptr) {
        // Fallback 0x052C(0, 0) for Win10 builds where (0xD, 0x1) didn't spawn WorkerW
        SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &result);
        EnumWindows(EnumWindowsFindDefView, reinterpret_cast<LPARAM>(&found));
        if (found.defViewHost) {
            workerW = FindWindowExW(nullptr, found.defViewHost, L"WorkerW", nullptr);
        }
    }

    if (workerW && IsWindow(workerW)) {
        if (!IsWindowVisible(workerW)) {
            ShowWindow(workerW, SW_SHOWNA);
        }
        outParent = workerW;
        outParentIsProgman = false;
        return true;
    }

    // Windows 11 24H2+ Raised Desktop: SHELLDLL_DefView is child of Progman,
    // and WorkerW (if present) is also a child of Progman.
    HWND childWorkerW = FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
    if (childWorkerW && IsWindow(childWorkerW)) {
        if (!IsWindowVisible(childWorkerW)) {
            ShowWindow(childWorkerW, SW_SHOWNA);
        }
        // Place inside Progman right below SHELLDLL_DefView for reliable DXGI composition
        outParent = progman;
        outParentIsProgman = true;
        return true;
    }

    // Final fallback: parent directly to Progman below SHELLDLL_DefView
    outParent = progman;
    outParentIsProgman = true;
    return true;
}

bool DesktopHost::Initialize(HINSTANCE hInstance, MultiMonitorMode mode) {
    m_hInstance = hInstance;
    if (!m_classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = HostWndProc;
        wc.hInstance = m_hInstance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        wc.lpszClassName = kHostClassName;
        if (!RegisterClassExW(&wc)) {
            if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
                return false;
            }
        }
        m_classRegistered = true;
    }
    return RebuildWindows(mode);
}

bool DesktopHost::RebuildWindows(MultiMonitorMode mode) {
    Destroy();
    m_mode = mode;

    if (!FindDesktopParent(m_parentHwnd, m_defViewHwnd, m_parentIsProgman)) {
        return false;
    }

    MonitorCollectData monData{};
    EnumDisplayMonitors(nullptr, nullptr, EnumMonitorsProc, reinterpret_cast<LPARAM>(&monData));
    if (monData.rects.empty()) {
        RECT r{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        monData.rects.push_back(r);
        monData.primaryRect = r;
        monData.hasPrimary = true;
    }

    std::vector<RECT> targetRects;
    if (mode == MultiMonitorMode::PrimaryOnly) {
        targetRects.push_back(monData.hasPrimary ? monData.primaryRect : monData.rects.front());
    } else if (mode == MultiMonitorMode::SpanVirtual) {
        RECT vr{};
        vr.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
        vr.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
        vr.right = vr.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
        vr.bottom = vr.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
        targetRects.push_back(vr);
    } else {
        targetRects = monData.rects;
    }

    for (const RECT& screenRect : targetRects) {
        RECT clientRect = screenRect;
        // Convert screen coordinates into m_parentHwnd client coordinates
        // (crucial when secondary monitors sit at negative X/Y coordinates)
        MapWindowPoints(nullptr, m_parentHwnd, reinterpret_cast<LPPOINT>(&clientRect), 2);

        int w = screenRect.right - screenRect.left;
        int h = screenRect.bottom - screenRect.top;
        if (w <= 0 || h <= 0) continue;

        HWND hwnd = CreateWindowExW(
            WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            kHostClassName,
            L"",
            WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
            clientRect.left,
            clientRect.top,
            w,
            h,
            m_parentHwnd,
            nullptr,
            m_hInstance,
            nullptr);

        if (!hwnd) continue;

        // If parented to Progman (Win11 24H2+), ensure Z-order sits strictly behind SHELLDLL_DefView
        if (m_parentIsProgman && m_defViewHwnd) {
            SetWindowPos(hwnd, m_defViewHwnd, clientRect.left, clientRect.top, w, h,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        } else {
            SetWindowPos(hwnd, HWND_TOP, clientRect.left, clientRect.top, w, h,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }

        MonitorHostWindow item;
        item.hwnd = hwnd;
        item.screenRect = screenRect;
        item.width = w;
        item.height = h;
        m_windows.push_back(item);
    }

    return !m_windows.empty();
}

bool DesktopHost::IsValid() const {
    if (!m_parentHwnd || !IsWindow(m_parentHwnd) || m_windows.empty()) {
        return false;
    }
    for (const auto& w : m_windows) {
        if (!w.hwnd || !IsWindow(w.hwnd)) return false;
    }
    return true;
}

void DesktopHost::Destroy() {
    HWND oldParent = m_parentHwnd;
    for (auto& w : m_windows) {
        if (w.hwnd && IsWindow(w.hwnd)) {
            ShowWindow(w.hwnd, SW_HIDE);
            DestroyWindow(w.hwnd);
        }
    }
    m_windows.clear();
    m_parentHwnd = nullptr;
    m_defViewHwnd = nullptr;
    m_parentIsProgman = false;

    if (oldParent && IsWindow(oldParent)) {
        RedrawWindow(oldParent, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }
}
