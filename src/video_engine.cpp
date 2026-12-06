#include "video_engine.h"
#include <d3d10.h>
#include <mferror.h>
#include <wincodec.h>
#include <algorithm>
#include <cmath>

using Microsoft::WRL::ComPtr;

// ================= MediaEngineNotify =================

STDMETHODIMP MediaEngineNotify::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
        *ppv = static_cast<IMFMediaEngineNotify*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) MediaEngineNotify::AddRef() {
    return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
}

STDMETHODIMP_(ULONG) MediaEngineNotify::Release() {
    ULONG rc = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (rc == 0) delete this;
    return rc;
}

STDMETHODIMP MediaEngineNotify::EventNotify(DWORD event, DWORD_PTR param1, DWORD param2) {
    if (m_owner) {
        m_owner->OnMediaEvent(event, param1, param2);
    }
    return S_OK;
}

// ================= VideoEngine =================

VideoEngine::~VideoEngine() {
    Shutdown();
}

bool VideoEngine::Initialize(HWND uiHwnd, UINT msgNotify) {
    m_uiHwnd = uiHwnd;
    m_msgNotify = msgNotify;

    D2D1CreateFactory(D2D1_FACTORY_TYPE_MULTI_THREADED, __uuidof(ID2D1Factory), &m_d2dFactory);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(m_dwriteFactory.GetAddressOf()));

    if (!m_mfStarted.load()) {
        HRESULT hr = MFStartup(MF_VERSION);
        if (FAILED(hr)) return false;
        m_mfStarted = true;
    }

    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_playEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_stopEvent || !m_playEvent) return false;

    if (!InitD3DAndMediaEngine()) {
        return false;
    }

    m_initialized = true;
    m_thread = CreateThread(nullptr, 0, RenderThreadProc, this, 0, nullptr);
    return m_thread != nullptr;
}

void VideoEngine::Shutdown() {
    m_initialized = false;
    if (m_stopEvent) SetEvent(m_stopEvent);
    if (m_playEvent) SetEvent(m_playEvent);

    if (m_thread) {
        WaitForSingleObject(m_thread, 3000);
        CloseHandle(m_thread);
        m_thread = nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_outputs.clear();
        ReleaseMediaEngine();
        m_dxgiManager.Reset();
        m_dxgiFactory.Reset();
        m_d3dContext.Reset();
        m_d3dDevice.Reset();
        m_dwriteFactory.Reset();
        m_d2dFactory.Reset();
    }

    if (m_stopEvent) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
    if (m_playEvent) {
        CloseHandle(m_playEvent);
        m_playEvent = nullptr;
    }
    if (m_mfStarted.exchange(false)) {
        MFShutdown();
    }
}

bool VideoEngine::InitD3DAndMediaEngine() {
    std::lock_guard<std::mutex> lock(m_mutex);
    ReleaseMediaEngine();
    m_dxgiManager.Reset();
    m_dxgiFactory.Reset();
    m_d3dContext.Reset();
    m_d3dDevice.Reset();

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0
    };

    D3D_FEATURE_LEVEL chosen{};
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        levels,
        _countof(levels),
        D3D11_SDK_VERSION,
        &m_d3dDevice,
        &chosen,
        &m_d3dContext);

    if (FAILED(hr)) {
        // Fallback without VIDEO_SUPPORT flag (e.g. older virtual display adapters)
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels,
            _countof(levels),
            D3D11_SDK_VERSION,
            &m_d3dDevice,
            &chosen,
            &m_d3dContext);
    }
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels,
            _countof(levels),
            D3D11_SDK_VERSION,
            &m_d3dDevice,
            &chosen,
            &m_d3dContext);
    }
    if (FAILED(hr) || !m_d3dDevice) {
        m_lastError = L"Direct3D 11 设备初始化失败";
        return false;
    }

    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(m_d3dDevice.As(&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
    }

    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> dxgiAdapter;
    if (FAILED(m_d3dDevice.As(&dxgiDevice)) ||
        FAILED(dxgiDevice->GetAdapter(&dxgiAdapter)) ||
        FAILED(dxgiAdapter->GetParent(IID_PPV_ARGS(&m_dxgiFactory)))) {
        m_lastError = L"DXGI 工厂获取失败";
        return false;
    }

    hr = MFCreateDXGIDeviceManager(&m_dxgiResetToken, &m_dxgiManager);
    if (FAILED(hr) || FAILED(m_dxgiManager->ResetDevice(m_d3dDevice.Get(), m_dxgiResetToken))) {
        m_lastError = L"Media Foundation DXGI 管理器初始化失败";
        return false;
    }

    ComPtr<IMFMediaEngineClassFactory> factory;
    hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        m_lastError = L"创建 MediaEngine 工厂失败";
        return false;
    }

    ComPtr<IMFAttributes> attrs;
    hr = MFCreateAttributes(&attrs, 4);
    if (FAILED(hr)) return false;

    m_notify.Attach(new MediaEngineNotify(this));
    attrs->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, m_notify.Get());
    attrs->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, m_dxgiManager.Get());
    attrs->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);

    hr = factory->CreateInstance(0, attrs.Get(), &m_mediaEngine);
    if (FAILED(hr) || !m_mediaEngine) {
        m_lastError = L"创建 MediaEngine 实例失败";
        return false;
    }

    m_mediaEngine.As(&m_mediaEngineEx);
    m_mediaEngine->SetLoop(TRUE);
    m_mediaEngine->SetAutoPlay(FALSE);
    m_mediaEngine->SetMuted(m_muted ? TRUE : FALSE);
    m_mediaEngine->SetVolume(std::clamp(m_volumePct, 0, 100) / 100.0);
    m_mediaEngine->SetDefaultPlaybackRate(std::clamp(m_ratePct, 25, 200) / 100.0);
    m_mediaEngine->SetPlaybackRate(std::clamp(m_ratePct, 25, 200) / 100.0);

    return true;
}

void VideoEngine::ReleaseMediaEngine() {
    m_canPlay = false;
    if (m_mediaEngine) {
        m_mediaEngine->Shutdown();
    }
    m_mediaEngineEx.Reset();
    m_mediaEngine.Reset();
    m_notify.Reset();
}

bool VideoEngine::AttachOutputs(const std::vector<MonitorHostWindow>& windows) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_outputs.clear();

    if (!m_dxgiFactory || !m_d3dDevice) return false;

    for (const auto& win : windows) {
        if (!win.hwnd || win.width <= 0 || win.height <= 0) continue;

        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = static_cast<UINT>(win.width);
        sd.Height = static_cast<UINT>(win.height);
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.Stereo = FALSE;
        sd.SampleDesc.Count = 1;
        sd.SampleDesc.Quality = 0;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.Scaling = DXGI_SCALING_STRETCH;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

        ComPtr<IDXGISwapChain1> sc;
        HRESULT hr = m_dxgiFactory->CreateSwapChainForHwnd(
            m_d3dDevice.Get(),
            win.hwnd,
            &sd,
            nullptr,
            nullptr,
            &sc);

        if (FAILED(hr)) {
            // Fallback for older drivers
            sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            sd.BufferCount = 1;
            hr = m_dxgiFactory->CreateSwapChainForHwnd(
                m_d3dDevice.Get(),
                win.hwnd,
                &sd,
                nullptr,
                nullptr,
                &sc);
        }

        if (SUCCEEDED(hr) && sc) {
            m_dxgiFactory->MakeWindowAssociation(win.hwnd, DXGI_MWA_NO_ALT_ENTER);
            SwapOutput out;
            out.hwnd = win.hwnd;
            out.width = win.width;
            out.height = win.height;
            out.swapChain = sc;
            m_outputs.push_back(std::move(out));
        }
    }

    return !m_outputs.empty();
}

void VideoEngine::DetachOutputs() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_outputs.clear();
}

bool VideoEngine::LoadVideo(const std::wstring& path) {
    if (path.empty()) {
        UnloadVideo();
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_mediaEngine) return false;

        m_currentPath = path;
        m_lastError.clear();
        m_canPlay = false;
        m_hasSource = true;
        m_videoWidth = 0;
        m_videoHeight = 0;
        m_durationSec = 0.0;

        BSTR bstr = SysAllocString(path.c_str());
        HRESULT hr = m_mediaEngine->SetSource(bstr);
        SysFreeString(bstr);
        if (FAILED(hr)) {
            m_hasSource = false;
            m_lastError = L"无法加载该视频文件";
            return false;
        }
        m_mediaEngine->Load();
    }

    UpdatePlaybackState();
    return true;
}

void VideoEngine::UnloadVideo() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_hasSource = false;
        m_canPlay = false;
        m_currentPath.clear();
        m_videoWidth = 0;
        m_videoHeight = 0;
        m_durationSec = 0.0;
        if (m_mediaEngine) {
            m_mediaEngine->Pause();
            m_mediaEngine->SetSource(nullptr);
        }
    }
    UpdatePlaybackState();
}

void VideoEngine::SetUserPaused(bool paused) {
    m_userPaused = paused;
    UpdatePlaybackState();
}

void VideoEngine::SetSmartPaused(bool paused) {
    m_smartPaused = paused;
    UpdatePlaybackState();
}

void VideoEngine::SetVolume(int volumePct) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_volumePct = std::clamp(volumePct, 0, 100);
    if (m_mediaEngine) {
        m_mediaEngine->SetVolume(m_volumePct / 100.0);
    }
}

void VideoEngine::SetMuted(bool muted) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_muted = muted;
    if (m_mediaEngine) {
        m_mediaEngine->SetMuted(muted ? TRUE : FALSE);
    }
}

void VideoEngine::SetPlaybackRate(int ratePct) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_ratePct = std::clamp(ratePct, 25, 200);
    double r = m_ratePct / 100.0;
    if (m_mediaEngine) {
        m_mediaEngine->SetDefaultPlaybackRate(r);
        m_mediaEngine->SetPlaybackRate(r);
    }
}

void VideoEngine::SetScaleMode(ScaleMode mode) {
    m_scaleMode = mode;
    std::lock_guard<std::mutex> lock(m_mutex);
    RenderOneFrameLocked(true);
}

bool VideoEngine::LoadImagePBGRA(const std::wstring& path, int maxDim,
                                 int& outW, int& outH, std::vector<uint8_t>& outPbgra) {
    outW = 0;
    outH = 0;
    outPbgra.clear();
    if (path.empty()) return false;

    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) {
        return false;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                              WICDecodeMetadataCacheOnLoad, &decoder)) || !decoder) {
        return false;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame)) || !frame) {
        return false;
    }
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0) {
        return false;
    }

    ComPtr<IWICBitmapSource> source = frame;
    if (maxDim > 0 && (static_cast<int>(w) > maxDim || static_cast<int>(h) > maxDim)) {
        double ratio = static_cast<double>(maxDim) / static_cast<double>(std::max(w, h));
        UINT nw = std::max(1U, static_cast<UINT>(std::round(w * ratio)));
        UINT nh = std::max(1U, static_cast<UINT>(std::round(h * ratio)));
        ComPtr<IWICBitmapScaler> scaler;
        if (SUCCEEDED(wic->CreateBitmapScaler(&scaler)) && scaler &&
            SUCCEEDED(scaler->Initialize(frame.Get(), nw, nh, WICBitmapInterpolationModeFant))) {
            source = scaler;
            w = nw;
            h = nh;
        }
    }

    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) || !conv) {
        return false;
    }
    if (FAILED(conv->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA,
                                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
    }

    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    outPbgra.resize(static_cast<size_t>(outW) * outH * 4);
    if (FAILED(conv->CopyPixels(nullptr, static_cast<UINT>(outW * 4),
                                static_cast<UINT>(outPbgra.size()), outPbgra.data()))) {
        outW = 0;
        outH = 0;
        outPbgra.clear();
        return false;
    }
    return true;
}

void VideoEngine::SetOverlayConfig(const OverlayConfig& cfg) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_overlayCfg = cfg;
        m_lastRenderedMinute = -1;
        if (cfg.signatureMode == 1 && cfg.signatureImagePath != m_loadedSigPath) {
            m_loadedSigPath = cfg.signatureImagePath;
            m_sigPngW = 0;
            m_sigPngH = 0;
            m_sigPngPbgra.clear();
            if (!m_loadedSigPath.empty()) {
                LoadImagePBGRA(m_loadedSigPath, 1024, m_sigPngW, m_sigPngH, m_sigPngPbgra);
            }
            ++m_sigPngGen;
        }
        RenderOneFrameLocked(true);
    }
}

void VideoEngine::RefreshOverlayIfMinuteChanged() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_overlayCfg.showClock) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);
    int key = st.wHour * 60 + st.wMinute;
    if (key != m_lastRenderedMinute) {
        m_lastRenderedMinute = key;
        RenderOneFrameLocked(true);
    }
}

std::wstring VideoEngine::GetLastErrorText() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lastError;
}

void VideoEngine::UpdatePlaybackState() {
    bool shouldPause = IsEffectivelyPaused();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_mediaEngine) {
            if (shouldPause) {
                m_mediaEngine->Pause();
            } else if (m_canPlay.load()) {
                m_mediaEngine->Play();
            }
        }
    }

    if (m_playEvent) {
        if (!shouldPause && m_canPlay.load()) {
            SetEvent(m_playEvent);
        } else {
            ResetEvent(m_playEvent);
        }
    }
}

void VideoEngine::OnMediaEvent(DWORD event, DWORD_PTR param1, DWORD param2) {
    switch (event) {
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA: {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_mediaEngine) {
            DWORD w = 0, h = 0;
            if (SUCCEEDED(m_mediaEngine->GetNativeVideoSize(&w, &h))) {
                m_videoWidth = w;
                m_videoHeight = h;
            }
            double dur = m_mediaEngine->GetDuration();
            if (dur > 0.0 && dur < 1e9) {
                m_durationSec = dur;
            }
        }
        if (m_uiHwnd && m_msgNotify) {
            PostMessageW(m_uiHwnd, m_msgNotify, 1, 0);
        }
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_CANPLAY: {
        m_canPlay = true;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_mediaEngine) {
                double r = std::clamp(m_ratePct, 25, 200) / 100.0;
                m_mediaEngine->SetPlaybackRate(r);
                m_mediaEngine->SetMuted(m_muted ? TRUE : FALSE);
                m_mediaEngine->SetVolume(std::clamp(m_volumePct, 0, 100) / 100.0);
                if (!IsEffectivelyPaused()) {
                    m_mediaEngine->Play();
                } else {
                    RenderOneFrameLocked(true);
                }
            }
        }
        UpdatePlaybackState();
        if (m_uiHwnd && m_msgNotify) {
            PostMessageW(m_uiHwnd, m_msgNotify, 2, 0);
        }
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_FIRSTFRAMEREADY: {
        std::lock_guard<std::mutex> lock(m_mutex);
        RenderOneFrameLocked(true);
        break;
    }
    case MF_MEDIA_ENGINE_EVENT_ERROR: {
        std::wstring errText = L"视频解码失败（系统可能缺少对应编码器）";
        if (param1 == MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED) {
            errText = L"不支持该视频格式或编码（建议使用 H.264 MP4）";
        } else if (param1 == MF_MEDIA_ENGINE_ERR_DECODE) {
            errText = L"视频解码出错";
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_lastError = errText;
            m_canPlay = false;
        }
        if (m_playEvent) ResetEvent(m_playEvent);
        if (m_uiHwnd && m_msgNotify) {
            PostMessageW(m_uiHwnd, m_msgNotify, 3, static_cast<LPARAM>(param2));
        }
        break;
    }
    default:
        break;
    }
}

bool VideoEngine::RenderOneFrameLocked(bool forceIfReady) {
    if (!m_mediaEngine || !m_hasSource.load() || m_outputs.empty()) {
        return false;
    }

    LONGLONG pts = 0;
    HRESULT tickHr = m_mediaEngine->OnVideoStreamTick(&pts);
    if (tickHr != S_OK && !forceIfReady) {
        return false;
    }
    if (!m_mediaEngine->HasVideo()) {
        return false;
    }

    DWORD vw = m_videoWidth.load();
    DWORD vh = m_videoHeight.load();
    if (vw == 0 || vh == 0) {
        m_mediaEngine->GetNativeVideoSize(&vw, &vh);
        m_videoWidth = vw;
        m_videoHeight = vh;
    }

    ScaleMode mode = m_scaleMode.load();
    MFARGB borderColor{0, 0, 0, 255};
    bool anyPresented = false;

    for (auto& out : m_outputs) {
        if (!out.swapChain || out.width <= 0 || out.height <= 0) continue;

        ComPtr<ID3D11Texture2D> backBuffer;
        HRESULT hr = out.swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
        if (FAILED(hr) || !backBuffer) {
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                m_needDeviceReset = true;
            }
            continue;
        }

        MFVideoNormalizedRect srcRect{0.0f, 0.0f, 1.0f, 1.0f};
        RECT dstRect{0, 0, out.width, out.height};

        if (vw > 0 && vh > 0 && mode != ScaleMode::Stretch) {
            double videoAR = static_cast<double>(vw) / static_cast<double>(vh);
            double targetAR = static_cast<double>(out.width) / static_cast<double>(out.height);

            if (mode == ScaleMode::Fill) {
                if (videoAR > targetAR) {
                    float cropW = static_cast<float>(targetAR / videoAR);
                    float margin = (1.0f - cropW) * 0.5f;
                    srcRect = {margin, 0.0f, margin + cropW, 1.0f};
                } else if (videoAR < targetAR) {
                    float cropH = static_cast<float>(videoAR / targetAR);
                    float margin = (1.0f - cropH) * 0.5f;
                    srcRect = {0.0f, margin, 1.0f, margin + cropH};
                }
            } else if (mode == ScaleMode::Fit) {
                if (videoAR > targetAR) {
                    int fitH = std::max(1, static_cast<int>(out.width / videoAR));
                    int top = (out.height - fitH) / 2;
                    dstRect = {0, top, out.width, top + fitH};
                } else if (videoAR < targetAR) {
                    int fitW = std::max(1, static_cast<int>(out.height * videoAR));
                    int left = (out.width - fitW) / 2;
                    dstRect = {left, 0, left + fitW, out.height};
                }
            }
        }

        hr = m_mediaEngine->TransferVideoFrame(backBuffer.Get(), &srcRect, &dstRect, &borderColor);
        if (SUCCEEDED(hr)) {
            bool hasSig = m_overlayCfg.showSignature &&
                ((m_overlayCfg.signatureMode == 0 && !m_overlayCfg.signatureText.empty()) ||
                 (m_overlayCfg.signatureMode == 1 && !m_sigPngPbgra.empty()));
            if (m_overlayCfg.showClock || hasSig) {
                RenderOverlayLocked(out, backBuffer.Get());
            }
            HRESULT phr = out.swapChain->Present(0, 0);
            if (phr == DXGI_ERROR_DEVICE_REMOVED || phr == DXGI_ERROR_DEVICE_RESET) {
                m_needDeviceReset = true;
            } else if (SUCCEEDED(phr)) {
                anyPresented = true;
            }
        }
    }

    return anyPresented;
}

void VideoEngine::RenderOverlayLocked(SwapOutput& out, ID3D11Texture2D* backBuffer) {
    if (!m_d2dFactory || !m_dwriteFactory || !backBuffer) return;

    ComPtr<IDXGISurface> dxgiSurface;
    if (FAILED(backBuffer->QueryInterface(IID_PPV_ARGS(&dxgiSurface))) || !dxgiSurface) return;

    SwapOutput::SurfaceRT* slot = nullptr;
    for (auto& entry : out.d2dTargets) {
        if (entry.surface == dxgiSurface.Get()) {
            slot = &entry;
            break;
        }
    }

    if (!slot) {
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f);
        ComPtr<ID2D1RenderTarget> newRt;
        if (FAILED(m_d2dFactory->CreateDxgiSurfaceRenderTarget(dxgiSurface.Get(), &props, &newRt)) || !newRt) {
            return;
        }
        newRt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        newRt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
        ComPtr<ID2D1SolidColorBrush> newBr;
        newRt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &newBr);
        out.d2dTargets.push_back({dxgiSurface.Get(), std::move(newRt), std::move(newBr), nullptr, 0});
        slot = &out.d2dTargets.back();
    }
    ID2D1RenderTarget* rt = slot->rt.Get();
    ID2D1SolidColorBrush* brush = slot->brush.Get();
    if (!rt || !brush) return;

    // Upload signature PNG bitmap to this D2D target lazily if changed
    if (m_overlayCfg.showSignature && m_overlayCfg.signatureMode == 1 && !m_sigPngPbgra.empty()) {
        if (!slot->sigBmp || slot->sigGen != m_sigPngGen) {
            slot->sigBmp.Reset();
            D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(static_cast<UINT32>(m_sigPngW), static_cast<UINT32>(m_sigPngH)),
                                           m_sigPngPbgra.data(), static_cast<UINT32>(m_sigPngW * 4), bp, &slot->sigBmp))) {
                slot->sigGen = m_sigPngGen;
            }
        }
    }

    float baseScale = std::max(0.55f, out.height / 1080.0f);

    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Identity());

    if (m_overlayCfg.showClock) {
        SYSTEMTIME st{};
        GetLocalTime(&st);
        m_lastRenderedMinute = st.wHour * 60 + st.wMinute;

        wchar_t timeBuf[16]{};
        swprintf_s(timeBuf, L"%02u:%02u", st.wHour, st.wMinute);
        const wchar_t* weekdays[7] = {L"星期日", L"星期一", L"星期二", L"星期三", L"星期四", L"星期五", L"星期六"};
        wchar_t dateBuf[64]{};
        swprintf_s(dateBuf, L"%u年%u月%u日 · %s", st.wYear, st.wMonth, st.wDay,
                   weekdays[std::clamp<int>(st.wDayOfWeek, 0, 6)]);

        float cs = baseScale * (std::clamp(m_overlayCfg.clockScalePct, 50, 200) / 100.0f);
        float cAlpha = std::clamp(m_overlayCfg.clockOpacityPct, 20, 100) / 100.0f;
        float boxW = 300.0f * cs;
        float boxH = 114.0f * cs;
        float cx = static_cast<float>(out.width * std::clamp(m_overlayCfg.clockXPct, 0.04, 0.96));
        float cy = static_cast<float>(out.height * std::clamp(m_overlayCfg.clockYPct, 0.04, 0.96));
        float x = cx - boxW * 0.5f;
        float y = cy - boxH * 0.5f;

        ComPtr<IDWriteTextFormat> timeFmt, dateFmt;
        m_dwriteFactory->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_LIGHT,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          78.0f * cs, L"zh-CN", &timeFmt);
        m_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                          DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                          16.5f * cs, L"zh-CN", &dateFmt);

        if (timeFmt && dateFmt) {
            timeFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            dateFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);

            brush->SetColor(D2D1::ColorF(0.04f, 0.04f, 0.05f, 0.36f * cAlpha));
            rt->DrawText(timeBuf, static_cast<UINT32>(wcslen(timeBuf)), timeFmt.Get(),
                         {x + 2.0f * cs, y + 2.0f * cs, x + boxW + 2.0f * cs, y + 90.0f * cs}, brush);
            rt->DrawText(dateBuf, static_cast<UINT32>(wcslen(dateBuf)), dateFmt.Get(),
                         {x + 1.5f * cs, y + 88.0f * cs + 1.5f * cs, x + boxW + 1.5f * cs, y + boxH + 1.5f * cs}, brush);

            brush->SetColor(D2D1::ColorF(0.97f, 0.96f, 0.94f, cAlpha));
            rt->DrawText(timeBuf, static_cast<UINT32>(wcslen(timeBuf)), timeFmt.Get(),
                         {x, y, x + boxW, y + 90.0f * cs}, brush);

            brush->SetColor(D2D1::ColorF(0.94f, 0.93f, 0.90f, 0.90f * cAlpha));
            rt->DrawText(dateBuf, static_cast<UINT32>(wcslen(dateBuf)), dateFmt.Get(),
                         {x, y + 88.0f * cs, x + boxW, y + boxH}, brush);
        }
    }

    if (m_overlayCfg.showSignature) {
        float ss = baseScale * (std::clamp(m_overlayCfg.sigScalePct, 30, 250) / 100.0f);
        float sAlpha = std::clamp(m_overlayCfg.sigOpacityPct, 15, 100) / 100.0f;
        float scx = static_cast<float>(out.width * std::clamp(m_overlayCfg.sigXPct, 0.04, 0.96));
        float scy = static_cast<float>(out.height * std::clamp(m_overlayCfg.sigYPct, 0.04, 0.96));
        float rot = static_cast<float>(std::clamp(m_overlayCfg.sigRotationDeg, -180, 180));

        rt->SetTransform(D2D1::Matrix3x2F::Rotation(rot, {scx, scy}));

        if (m_overlayCfg.signatureMode == 1 && slot->sigBmp && m_sigPngW > 0 && m_sigPngH > 0) {
            float targetW = 220.0f * ss;
            float targetH = targetW * (static_cast<float>(m_sigPngH) / static_cast<float>(m_sigPngW));
            D2D1_RECT_F dst{scx - targetW * 0.5f, scy - targetH * 0.5f, scx + targetW * 0.5f, scy + targetH * 0.5f};
            rt->DrawBitmap(slot->sigBmp.Get(), dst, sAlpha, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        } else if (m_overlayCfg.signatureMode == 0 && !m_overlayCfg.signatureText.empty()) {
            ComPtr<IDWriteTextFormat> sigFmt;
            m_dwriteFactory->CreateTextFormat(L"Microsoft YaHei UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                              DWRITE_FONT_STYLE_ITALIC, DWRITE_FONT_STRETCH_NORMAL,
                                              18.0f * ss, L"zh-CN", &sigFmt);
            if (sigFmt) {
                sigFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                sigFmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                float sigW = 420.0f * ss;
                float sigH = 38.0f * ss;
                D2D1_RECT_F tr{scx - sigW * 0.5f, scy - sigH * 0.5f, scx + sigW * 0.5f, scy + sigH * 0.5f};

                brush->SetColor(D2D1::ColorF(0.03f, 0.03f, 0.04f, 0.35f * sAlpha));
                rt->DrawText(m_overlayCfg.signatureText.c_str(),
                             static_cast<UINT32>(m_overlayCfg.signatureText.size()),
                             sigFmt.Get(), {tr.left + 1.5f * ss, tr.top + 1.5f * ss, tr.right + 1.5f * ss, tr.bottom + 1.5f * ss}, brush);

                brush->SetColor(D2D1::ColorF(0.96f, 0.95f, 0.92f, sAlpha));
                rt->DrawText(m_overlayCfg.signatureText.c_str(),
                             static_cast<UINT32>(m_overlayCfg.signatureText.size()),
                             sigFmt.Get(), tr, brush);
            }
        }
        rt->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    HRESULT hr = rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        out.d2dTargets.clear();
    }
}

DWORD WINAPI VideoEngine::RenderThreadProc(LPVOID param) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    static_cast<VideoEngine*>(param)->RenderLoop();
    CoUninitialize();
    return 0;
}

void VideoEngine::RenderLoop() {
    HANDLE handles[2] = {m_stopEvent, m_playEvent};

    while (m_initialized.load()) {
        // Wait until either stop is signaled OR play is active (0% CPU when paused)
        DWORD wait = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (wait == WAIT_OBJECT_0 || !m_initialized.load()) {
            break;
        }

        if (m_needDeviceReset.exchange(false)) {
            std::wstring savedPath;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                savedPath = m_currentPath;
            }
            if (InitD3DAndMediaEngine() && m_uiHwnd && m_msgNotify) {
                PostMessageW(m_uiHwnd, m_msgNotify, 4, 0); // Ask main thread to reattach outputs & reload
            }
            Sleep(50);
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            RenderOneFrameLocked(false);
        }

        // Light pacing: wait up to 8ms (or wake immediately on stop)
        if (WaitForSingleObject(m_stopEvent, 8) == WAIT_OBJECT_0) {
            break;
        }
    }
}
