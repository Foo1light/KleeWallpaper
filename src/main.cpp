#include "ui_manager.h"
#include "config.h"
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <algorithm>
#include <cwchar>

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool startMinimized = false;
    int initialTab = 0;
    int themeOverride = -1;
    std::wstring argVideo;
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"--minimized") == 0 || _wcsicmp(argv[i], L"-m") == 0) {
                startMinimized = true;
            } else if (_wcsnicmp(argv[i], L"--tab=", 6) == 0) {
                initialTab = std::clamp(_wtoi(argv[i] + 6), 0, 3);
            } else if (_wcsicmp(argv[i], L"--theme=light") == 0) {
                themeOverride = 1;
            } else if (_wcsicmp(argv[i], L"--theme=dark") == 0) {
                themeOverride = 2;
            } else if (ConfigManager::IsSupportedVideoFile(argv[i])) {
                argVideo = argv[i];
            }
        }
        LocalFree(argv);
    }

    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\KleeWallpaperSingleInstanceMutex");
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(UIManager::kWindowClassName, nullptr);
        if (existing) {
            if (!argVideo.empty()) {
                COPYDATASTRUCT cds{};
                cds.dwData = 1;
                cds.cbData = static_cast<DWORD>((argVideo.size() + 1) * sizeof(wchar_t));
                cds.lpData = const_cast<wchar_t*>(argVideo.c_str());
                SendMessageW(existing, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds));
            }
            PostMessageW(existing, WM_APP_SHOW_MANAGER, 0, 0);
        }
        CloseHandle(hMutex);
        return 0;
    }

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    int exitCode = 0;
    {
        UIManager app;
        if (app.Initialize(hInstance, startMinimized, initialTab, themeOverride)) {
            if (!argVideo.empty()) {
                HWND hwnd = FindWindowW(UIManager::kWindowClassName, nullptr);
                if (hwnd) {
                    COPYDATASTRUCT cds{};
                    cds.dwData = 1;
                    cds.cbData = static_cast<DWORD>((argVideo.size() + 1) * sizeof(wchar_t));
                    cds.lpData = const_cast<wchar_t*>(argVideo.c_str());
                    SendMessageW(hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds));
                }
            }
            exitCode = app.RunMessageLoop();
        }
    }

    if (SUCCEEDED(hrCom)) {
        CoUninitialize();
    }
    if (hMutex) {
        CloseHandle(hMutex);
    }
    return exitCode;
}
