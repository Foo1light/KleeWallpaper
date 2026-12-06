#include "config.h"
#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <fstream>
#include <set>

namespace {

std::wstring ToLower(std::wstring s) {
    for (auto& ch : s) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return s;
}

std::wstring NormalizePath(const std::wstring& p) {
    if (p.empty()) return L"";
    wchar_t buf[MAX_PATH * 2]{};
    DWORD len = GetFullPathNameW(p.c_str(), _countof(buf), buf, nullptr);
    if (len > 0 && len < _countof(buf)) {
        return std::wstring(buf, len);
    }
    return p;
}

bool FileExists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool DirExists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool CanWriteToDir(const std::wstring& dir) {
    std::wstring probe = dir + L"\\.__write_test.tmp";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return true;
    }
    return false;
}

std::wstring ReadIniString(const std::wstring& file, const wchar_t* sec, const wchar_t* key, const wchar_t* defVal) {
    std::wstring buf(4096, L'\0');
    DWORD len = GetPrivateProfileStringW(sec, key, defVal, buf.data(), static_cast<DWORD>(buf.size()), file.c_str());
    buf.resize(len);
    return buf;
}

int ReadIniInt(const std::wstring& file, const wchar_t* sec, const wchar_t* key, int defVal) {
    return static_cast<int>(GetPrivateProfileIntW(sec, key, defVal, file.c_str()));
}

void WriteIniInt(const std::wstring& file, const wchar_t* sec, const wchar_t* key, int val) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"%d", val);
    WritePrivateProfileStringW(sec, key, buf, file.c_str());
}

void ScanRecursive(const std::wstring& dir, bool recursive, std::vector<std::wstring>& out) {
    std::wstring pattern = dir + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;

    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (recursive) {
                ScanRecursive(full, true, out);
            }
        } else if (ConfigManager::IsSupportedVideoFile(full)) {
            ConfigManager::AddVideoIfUnique(out, full);
        }
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
}

} // namespace

namespace ConfigManager {

std::wstring GetExeDirectory() {
    wchar_t path[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, path, _countof(path));
    PathRemoveFileSpecW(path);
    return path;
}

std::wstring GetDefaultConfigPath() {
    std::wstring exeDir = GetExeDirectory();
    if (CanWriteToDir(exeDir)) {
        return exeDir + L"\\KleeWallpaper.ini";
    }
    wchar_t appData[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appData))) {
        std::wstring dir = std::wstring(appData) + L"\\KleeWallpaper";
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\KleeWallpaper.ini";
    }
    return exeDir + L"\\KleeWallpaper.ini";
}

bool IsSystemLightTheme() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                      0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    DWORD val = 0;
    DWORD size = sizeof(val);
    DWORD type = 0;
    LSTATUS st = RegQueryValueExW(hKey, L"AppsUseLightTheme", nullptr, &type, reinterpret_cast<LPBYTE>(&val), &size);
    RegCloseKey(hKey);
    if (st == ERROR_SUCCESS && type == REG_DWORD) {
        return val != 0;
    }
    return false;
}

bool IsSupportedVideoFile(const std::wstring& path) {
    const wchar_t* ext = PathFindExtensionW(path.c_str());
    if (!ext || !*ext) return false;
    std::wstring lower = ToLower(ext);
    return lower == L".mp4" || lower == L".m4v" || lower == L".mov" ||
           lower == L".mkv" || lower == L".wmv" || lower == L".avi" ||
           lower == L".webm";
}

void AddVideoIfUnique(std::vector<std::wstring>& list, const std::wstring& path) {
    std::wstring norm = NormalizePath(path);
    if (norm.empty() || !FileExists(norm) || !IsSupportedVideoFile(norm)) return;
    std::wstring lower = ToLower(norm);
    for (const auto& item : list) {
        if (ToLower(item) == lower) return;
    }
    list.push_back(norm);
}

std::vector<std::wstring> ScanFolderForVideos(const std::wstring& folderPath, bool recursive) {
    std::vector<std::wstring> result;
    if (DirExists(folderPath)) {
        ScanRecursive(NormalizePath(folderPath), recursive, result);
    }
    return result;
}

void AutoDiscoverInitialVideos(AppConfig& cfg) {
    std::wstring exeDir = GetExeDirectory();
    std::vector<std::wstring> candidates = {
        exeDir + L"\\Wallpapers",
        exeDir + L"\\Videos",
        exeDir + L"\\视频File",
        exeDir + L"\\..\\视频File"
    };

    // Deduplicate by filename+size when scanning legacy Huoying folders (which often mirror files)
    std::set<std::wstring> seenNameSize;
    for (const auto& existing : cfg.playlist) {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(existing.c_str(), GetFileExInfoStandard, &fad)) {
            wchar_t key[512]{};
            swprintf_s(key, L"%s|%lu|%lu", ToLower(PathFindFileNameW(existing.c_str())).c_str(),
                       fad.nFileSizeHigh, fad.nFileSizeLow);
            seenNameSize.insert(key);
        }
    }

    for (const auto& dir : candidates) {
        if (!DirExists(dir)) continue;
        auto found = ScanFolderForVideos(dir, true);
        for (const auto& f : found) {
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(f.c_str(), GetFileExInfoStandard, &fad)) {
                wchar_t key[512]{};
                swprintf_s(key, L"%s|%lu|%lu", ToLower(PathFindFileNameW(f.c_str())).c_str(),
                           fad.nFileSizeHigh, fad.nFileSizeLow);
                if (seenNameSize.insert(key).second) {
                    AddVideoIfUnique(cfg.playlist, f);
                }
            }
        }
    }

    if (cfg.currentVideo.empty() && !cfg.playlist.empty()) {
        cfg.currentVideo = cfg.playlist.front();
    }
}

AppConfig Load() {
    AppConfig cfg;
    cfg.configPath = GetDefaultConfigPath();
    const std::wstring& f = cfg.configPath;

    std::wstring readFile = f;
    bool firstRun = !FileExists(f);
    if (firstRun) {
        std::wstring legacy = GetExeDirectory() + L"\\FireflyLite.ini";
        if (FileExists(legacy)) {
            readFile = legacy;
            firstRun = false;
        }
    }

    cfg.currentVideo = ReadIniString(readFile, L"General", L"CurrentVideo", L"");
    cfg.volume = std::clamp(ReadIniInt(readFile, L"General", L"Volume", 0), 0, 100);
    cfg.muted = ReadIniInt(readFile, L"General", L"Muted", 1) != 0;
    cfg.playbackRatePct = std::clamp(ReadIniInt(readFile, L"General", L"PlaybackRatePct", 100), 25, 200);
    cfg.scaleMode = static_cast<ScaleMode>(std::clamp(ReadIniInt(readFile, L"General", L"ScaleMode", 0), 0, 2));
    cfg.monitorMode = static_cast<MultiMonitorMode>(std::clamp(ReadIniInt(readFile, L"General", L"MonitorMode", 0), 0, 2));
    cfg.themeMode = static_cast<ThemeMode>(std::clamp(ReadIniInt(readFile, L"General", L"ThemeMode", 0), 0, 2));
    cfg.pauseOnFullscreen = ReadIniInt(readFile, L"Power", L"PauseOnFullscreen", 1) != 0;
    cfg.pauseOnMaximized = ReadIniInt(readFile, L"Power", L"PauseOnMaximized", 0) != 0;
    cfg.pauseOnBattery = ReadIniInt(readFile, L"Power", L"PauseOnBattery", 0) != 0;
    cfg.startMinimized = ReadIniInt(readFile, L"General", L"StartMinimized", 0) != 0;
    cfg.rotateMinutes = std::max(0, ReadIniInt(readFile, L"General", L"RotateMinutes", 0));
    cfg.overlayLocked = ReadIniInt(readFile, L"Overlay", L"Locked", 0) != 0;
    cfg.showDesktopClock = ReadIniInt(readFile, L"Overlay", L"ShowDesktopClock", 0) != 0;
    cfg.clockXPct = std::clamp(ReadIniInt(readFile, L"Overlay", L"ClockXPermille", 140) / 1000.0, 0.04, 0.96);
    cfg.clockYPct = std::clamp(ReadIniInt(readFile, L"Overlay", L"ClockYPermille", 400) / 1000.0, 0.04, 0.96);
    cfg.clockScalePct = std::clamp(ReadIniInt(readFile, L"Overlay", L"ClockScalePct", 100), 50, 200);
    cfg.clockOpacityPct = std::clamp(ReadIniInt(readFile, L"Overlay", L"ClockOpacityPct", 82), 20, 100);
    cfg.showDesktopSignature = ReadIniInt(readFile, L"Overlay", L"ShowDesktopSignature", 0) != 0;
    cfg.signatureMode = std::clamp(ReadIniInt(readFile, L"Overlay", L"SignatureMode", 0), 0, 1);
    cfg.desktopSignature = ReadIniString(readFile, L"Overlay", L"DesktopSignature", L"Dodoco & Klee");
    cfg.signatureImagePath = ReadIniString(readFile, L"Overlay", L"SignatureImagePath", L"");
    cfg.sigXPct = std::clamp(ReadIniInt(readFile, L"Overlay", L"SigXPermille", 840) / 1000.0, 0.04, 0.96);
    cfg.sigYPct = std::clamp(ReadIniInt(readFile, L"Overlay", L"SigYPermille", 880) / 1000.0, 0.04, 0.96);
    cfg.sigScalePct = std::clamp(ReadIniInt(readFile, L"Overlay", L"SigScalePct", 100), 30, 250);
    cfg.sigOpacityPct = std::clamp(ReadIniInt(readFile, L"Overlay", L"SigOpacityPct", 70), 15, 100);
    cfg.sigRotationDeg = std::clamp(ReadIniInt(readFile, L"Overlay", L"SigRotationDeg", 0), -180, 180);
    cfg.autoStart = IsAutoStartEnabled();

    int count = std::max(0, ReadIniInt(readFile, L"Playlist", L"Count", 0));
    for (int i = 0; i < count; ++i) {
        wchar_t key[32]{};
        swprintf_s(key, L"Item%d", i);
        std::wstring p = ReadIniString(readFile, L"Playlist", key, L"");
        if (!p.empty()) {
            AddVideoIfUnique(cfg.playlist, p);
        }
    }

    if (!cfg.currentVideo.empty() && FileExists(cfg.currentVideo)) {
        AddVideoIfUnique(cfg.playlist, cfg.currentVideo);
    } else if (!cfg.playlist.empty()) {
        cfg.currentVideo = cfg.playlist.front();
    } else {
        cfg.currentVideo.clear();
    }

    if (firstRun) {
        AutoDiscoverInitialVideos(cfg);
        Save(cfg);
    }

    return cfg;
}

bool Save(const AppConfig& cfg) {
    const std::wstring& f = cfg.configPath.empty() ? GetDefaultConfigPath() : cfg.configPath;

    // Ensure UTF-16LE BOM so GetPrivateProfile* preserves Chinese paths properly!
    if (!FileExists(f)) {
        HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            WORD bom = 0xFEFF;
            DWORD written = 0;
            WriteFile(h, &bom, sizeof(bom), &written, nullptr);
            CloseHandle(h);
        }
    }

    WritePrivateProfileStringW(L"General", L"CurrentVideo", cfg.currentVideo.c_str(), f.c_str());
    WriteIniInt(f, L"General", L"Volume", cfg.volume);
    WriteIniInt(f, L"General", L"Muted", cfg.muted ? 1 : 0);
    WriteIniInt(f, L"General", L"PlaybackRatePct", cfg.playbackRatePct);
    WriteIniInt(f, L"General", L"ScaleMode", static_cast<int>(cfg.scaleMode));
    WriteIniInt(f, L"General", L"MonitorMode", static_cast<int>(cfg.monitorMode));
    WriteIniInt(f, L"General", L"ThemeMode", static_cast<int>(cfg.themeMode));
    WriteIniInt(f, L"General", L"StartMinimized", cfg.startMinimized ? 1 : 0);
    WriteIniInt(f, L"General", L"RotateMinutes", cfg.rotateMinutes);

    WriteIniInt(f, L"Power", L"PauseOnFullscreen", cfg.pauseOnFullscreen ? 1 : 0);
    WriteIniInt(f, L"Power", L"PauseOnMaximized", cfg.pauseOnMaximized ? 1 : 0);
    WriteIniInt(f, L"Power", L"PauseOnBattery", cfg.pauseOnBattery ? 1 : 0);

    WriteIniInt(f, L"Overlay", L"Locked", cfg.overlayLocked ? 1 : 0);
    WriteIniInt(f, L"Overlay", L"ShowDesktopClock", cfg.showDesktopClock ? 1 : 0);
    WriteIniInt(f, L"Overlay", L"ClockXPermille", static_cast<int>(std::round(cfg.clockXPct * 1000.0)));
    WriteIniInt(f, L"Overlay", L"ClockYPermille", static_cast<int>(std::round(cfg.clockYPct * 1000.0)));
    WriteIniInt(f, L"Overlay", L"ClockScalePct", cfg.clockScalePct);
    WriteIniInt(f, L"Overlay", L"ClockOpacityPct", cfg.clockOpacityPct);
    WriteIniInt(f, L"Overlay", L"ShowDesktopSignature", cfg.showDesktopSignature ? 1 : 0);
    WriteIniInt(f, L"Overlay", L"SignatureMode", cfg.signatureMode);
    WritePrivateProfileStringW(L"Overlay", L"DesktopSignature", cfg.desktopSignature.c_str(), f.c_str());
    WritePrivateProfileStringW(L"Overlay", L"SignatureImagePath", cfg.signatureImagePath.c_str(), f.c_str());
    WriteIniInt(f, L"Overlay", L"SigXPermille", static_cast<int>(std::round(cfg.sigXPct * 1000.0)));
    WriteIniInt(f, L"Overlay", L"SigYPermille", static_cast<int>(std::round(cfg.sigYPct * 1000.0)));
    WriteIniInt(f, L"Overlay", L"SigScalePct", cfg.sigScalePct);
    WriteIniInt(f, L"Overlay", L"SigOpacityPct", cfg.sigOpacityPct);
    WriteIniInt(f, L"Overlay", L"SigRotationDeg", cfg.sigRotationDeg);

    // Clear old Playlist section first
    WritePrivateProfileSectionW(L"Playlist", nullptr, f.c_str());
    WriteIniInt(f, L"Playlist", L"Count", static_cast<int>(cfg.playlist.size()));
    for (size_t i = 0; i < cfg.playlist.size(); ++i) {
        wchar_t key[32]{};
        swprintf_s(key, L"Item%zu", i);
        WritePrivateProfileStringW(L"Playlist", key, cfg.playlist[i].c_str(), f.c_str());
    }

    return true;
}

bool IsAutoStartEnabled() {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t val[MAX_PATH * 2]{};
    DWORD size = sizeof(val);
    DWORD type = 0;
    LSTATUS st = RegQueryValueExW(hKey, L"KleeWallpaper", nullptr, &type, reinterpret_cast<LPBYTE>(val), &size);
    RegCloseKey(hKey);
    return st == ERROR_SUCCESS && type == REG_SZ && val[0] != L'\0';
}

bool SetAutoStartEnabled(bool enable) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS) {
        return false;
    }
    RegDeleteValueW(hKey, L"FireflyLite");
    LSTATUS st = ERROR_SUCCESS;
    if (enable) {
        wchar_t exePath[MAX_PATH * 2]{};
        GetModuleFileNameW(nullptr, exePath, _countof(exePath));
        std::wstring cmd = std::wstring(L"\"") + exePath + L"\" --minimized";
        st = RegSetValueExW(hKey, L"KleeWallpaper", 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(cmd.c_str()),
                            static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        st = RegDeleteValueW(hKey, L"KleeWallpaper");
        if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
    }
    RegCloseKey(hKey);
    return st == ERROR_SUCCESS;
}

} // namespace ConfigManager
