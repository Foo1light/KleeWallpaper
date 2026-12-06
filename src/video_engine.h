#pragma once

#include "config.h"
#include "desktop_host.h"
#include <windows.h>
#include <d3d11.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfmediaengine.h>
#include <wrl/client.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

class VideoEngine;

class MediaEngineNotify final : public IMFMediaEngineNotify {
public:
    explicit MediaEngineNotify(VideoEngine* owner) : m_owner(owner) {}

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // IMFMediaEngineNotify
    STDMETHODIMP EventNotify(DWORD event, DWORD_PTR param1, DWORD param2) override;

private:
    std::atomic<ULONG> m_refCount{1};
    VideoEngine* m_owner = nullptr;
};

struct OverlayConfig {
    bool showClock = false;
    double clockXPct = 0.14;
    double clockYPct = 0.40;
    int clockScalePct = 100;
    int clockOpacityPct = 82;

    bool showSignature = false;
    int signatureMode = 0; // 0=Text, 1=Transparent PNG
    std::wstring signatureText;
    std::wstring signatureImagePath;
    double sigXPct = 0.84;
    double sigYPct = 0.88;
    int sigScalePct = 100;
    int sigOpacityPct = 70;
    int sigRotationDeg = 0;
};

struct SwapOutput {
    HWND hwnd = nullptr;
    int width = 0;
    int height = 0;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;
    struct SurfaceRT {
        IDXGISurface* surface = nullptr;
        Microsoft::WRL::ComPtr<ID2D1RenderTarget> rt;
        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush;
        Microsoft::WRL::ComPtr<ID2D1Bitmap> sigBmp;
        uint64_t sigGen = 0;
    };
    std::vector<SurfaceRT> d2dTargets;
};

class VideoEngine {
public:
    VideoEngine() = default;
    ~VideoEngine();

    VideoEngine(const VideoEngine&) = delete;
    VideoEngine& operator=(const VideoEngine&) = delete;

    bool Initialize(HWND uiHwnd, UINT msgNotify);
    void Shutdown();

    bool AttachOutputs(const std::vector<MonitorHostWindow>& windows);
    void DetachOutputs();

    bool LoadVideo(const std::wstring& path);
    void UnloadVideo();

    void SetUserPaused(bool paused);
    void SetSmartPaused(bool paused);
    bool IsUserPaused() const { return m_userPaused.load(); }
    bool IsSmartPaused() const { return m_smartPaused.load(); }
    bool IsEffectivelyPaused() const { return m_userPaused.load() || m_smartPaused.load() || !m_hasSource.load(); }

    void SetVolume(int volumePct); // 0..100
    void SetMuted(bool muted);
    void SetPlaybackRate(int ratePct); // 25..200
    void SetScaleMode(ScaleMode mode);
    void SetOverlayConfig(const OverlayConfig& cfg);
    void RefreshOverlayIfMinuteChanged();

    static bool LoadImagePBGRA(const std::wstring& path, int maxDim,
                               int& outW, int& outH, std::vector<uint8_t>& outPbgra);

    bool HasSource() const { return m_hasSource.load(); }
    DWORD GetNativeWidth() const { return m_videoWidth.load(); }
    DWORD GetNativeHeight() const { return m_videoHeight.load(); }
    double GetDurationSeconds() const { return m_durationSec.load(); }
    std::wstring GetLastErrorText() const;

    // Called from MediaEngineNotify
    void OnMediaEvent(DWORD event, DWORD_PTR param1, DWORD param2);

private:
    bool InitD3DAndMediaEngine();
    void ReleaseMediaEngine();
    void UpdatePlaybackState();
    void RenderLoop();
    bool RenderOneFrameLocked(bool forceIfReady);
    void RenderOverlayLocked(SwapOutput& out, ID3D11Texture2D* backBuffer);
    static DWORD WINAPI RenderThreadProc(LPVOID param);

    HWND m_uiHwnd = nullptr;
    UINT m_msgNotify = 0;

    mutable std::mutex m_mutex;
    Microsoft::WRL::ComPtr<ID2D1Factory> m_d2dFactory;
    Microsoft::WRL::ComPtr<IDWriteFactory> m_dwriteFactory;
    Microsoft::WRL::ComPtr<ID3D11Device> m_d3dDevice;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_d3dContext;
    Microsoft::WRL::ComPtr<IDXGIFactory2> m_dxgiFactory;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> m_dxgiManager;
    Microsoft::WRL::ComPtr<IMFMediaEngine> m_mediaEngine;
    Microsoft::WRL::ComPtr<IMFMediaEngineEx> m_mediaEngineEx;
    Microsoft::WRL::ComPtr<MediaEngineNotify> m_notify;
    UINT m_dxgiResetToken = 0;

    std::vector<SwapOutput> m_outputs;

    HANDLE m_thread = nullptr;
    HANDLE m_stopEvent = nullptr;
    HANDLE m_playEvent = nullptr;

    std::atomic<bool> m_initialized{false};
    std::atomic<bool> m_mfStarted{false};
    std::atomic<bool> m_hasSource{false};
    std::atomic<bool> m_canPlay{false};
    std::atomic<bool> m_userPaused{false};
    std::atomic<bool> m_smartPaused{false};
    std::atomic<bool> m_needDeviceReset{false};
    std::atomic<ScaleMode> m_scaleMode{ScaleMode::Fill};

    std::atomic<DWORD> m_videoWidth{0};
    std::atomic<DWORD> m_videoHeight{0};
    std::atomic<double> m_durationSec{0.0};

    int m_volumePct = 0;
    bool m_muted = true;
    int m_ratePct = 100;
    OverlayConfig m_overlayCfg;
    int m_lastRenderedMinute = -1;
    std::wstring m_loadedSigPath;
    int m_sigPngW = 0;
    int m_sigPngH = 0;
    std::vector<uint8_t> m_sigPngPbgra;
    uint64_t m_sigPngGen = 0;
    std::wstring m_currentPath;
    std::wstring m_lastError;
};
