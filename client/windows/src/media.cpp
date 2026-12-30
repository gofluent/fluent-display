#include "media.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>
#include <dxgi1_5.h>
#include <d2d1.h>
#include <dwrite.h>
#include <avrt.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mftransform.h>
#include <icodecapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fd {

using Microsoft::WRL::ComPtr;

namespace {

int64_t QpcUs() {
    // Zelfde monotone klok als RTP-ontvangst (NowUs), zodat queue-latency en
    // input-to-photon dezelfde tijdas gebruiken.
    return NowUs();
}

std::string HrString(HRESULT hr) {
    return Format("0x%08lX", static_cast<unsigned long>(hr));
}

const wchar_t* CodecWideName(VideoCodec codec) {
    return codec == VideoCodec::HEVC ? L"HEVC" : L"H.264";
}

LONGLONG FrameSampleTimeUs(const DecodedFrame& frame) {
    return (static_cast<LONGLONG>(frame.rtpTimestamp) * 1000000LL) / 90000LL;
}

// Zet de huidige thread op realtime multimedia-prioriteit (MMCSS-taak "Games").
// Geeft het MMCSS-handle terug (of nullptr); altijd vrijgeven met AvRevertMmThreadCharacteristics.
HANDLE EnableRealtimeMultimediaThread(const char* threadName) {
    DWORD taskIndex = 0;
    HANDLE handle = AvSetMmThreadCharacteristicsW(L"Games", &taskIndex);
    if (handle == nullptr) {
        LogWarn(Format("%s: AvSetMmThreadCharacteristicsW(\"Games\") mislukt (foutcode %lu)", threadName, GetLastError()));
        return nullptr;
    }
    const BOOL priorityOk = AvSetMmThreadPriority(handle, AVRT_PRIORITY_HIGH);
    LogInfo(Format("%s: AvSetMmThreadCharacteristicsW(\"Games\", taskIndex=%lu) OK; AvSetMmThreadPriority(AVRT_PRIORITY_HIGH) -> %s",
                   threadName, taskIndex, priorityOk ? "OK" : "mislukt"));
    return handle;
}

void DisableRealtimeMultimediaThread(HANDLE handle, const char* threadName) {
    if (handle != nullptr) {
        AvRevertMmThreadCharacteristics(handle);
        LogInfo(std::string(threadName) + ": AvRevertMmThreadCharacteristics uitgevoerd");
    }
}

}  // namespace

// ===========================================================================
// MediaEngine::Impl
// ===========================================================================

class MediaEngine::Impl {
public:
    // Gedeelde textuur-slot: decoder-thread acquire't, render-thread geeft vrij.
    // De referentie blijft bestaan zolang een DecodedTexture (of de pool) hem vasthoudt.
    struct TextureSlot {
        ComPtr<ID3D11Texture2D> texture;
        std::atomic<bool> inUse{false};
    };

    struct DecodedTexture {
        ComPtr<ID3D11Texture2D> texture;
        std::shared_ptr<TextureSlot> slot;  // alleen gevuld bij een textuur uit de decoderpool
        UINT subresource = 0;
        int width = 0;
        int height = 0;
        int64_t receivedQpcUs = 0;          // RTP-ontvangsttijd van de access unit
        uint64_t generation = 0;            // clear-generatie; oude generatie wordt nooit gerenderd
    };

    // "Laatste frame"-mailbox tussen decode- en renderthread. Er wordt nooit een
    // wachtrij opgebouwd: een nieuwer gedecodeerd frame vervangt een nog niet
    // gepresenteerd ouder frame onmiddellijk (het oude frame valt af).
    struct FrameMailbox {
        Metrics* metrics = nullptr;
        std::mutex mutex;
        std::optional<DecodedTexture> latest;
        std::atomic<uint64_t> sequence{0};
        HANDLE event = nullptr;

        bool Publish(DecodedTexture&& frame) {
            bool replaced = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (latest.has_value()) {
                    if (latest->slot) {
                        latest->slot->inUse = false;
                    }
                    if (metrics != nullptr) {
                        metrics->decodedSuperseded.fetch_add(1);
                        metrics->framesDropped.fetch_add(1);
                    }
                    replaced = true;
                }
                latest = std::move(frame);
                sequence.fetch_add(1);
            }
            if (event != nullptr) {
                SetEvent(event);
            }
            return replaced;
        }

        bool Take(DecodedTexture& out, uint64_t& outSequence) {
            std::lock_guard<std::mutex> lock(mutex);
            if (!latest.has_value()) {
                return false;
            }
            out = std::move(*latest);
            latest.reset();
            outSequence = sequence.load();
            return true;
        }

        void Clear() {
            std::lock_guard<std::mutex> lock(mutex);
            if (latest.has_value()) {
                if (latest->slot) {
                    latest->slot->inUse = false;
                }
                latest.reset();
            }
        }
    };

    class DecoderPipeline;

    Impl(Metrics& metrics, FrameQueue& queue, RtpSession& rtp)
        : metrics_(metrics), queue_(queue), rtp_(rtp) {
        initDecodeEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        initRenderEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        mailbox_.metrics = &metrics_;
        mailbox_.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    ~Impl() {
        Stop();
        if (initDecodeEvent_ != nullptr) CloseHandle(initDecodeEvent_);
        if (initRenderEvent_ != nullptr) CloseHandle(initRenderEvent_);
        if (mailbox_.event != nullptr) CloseHandle(mailbox_.event);
        initDecodeEvent_ = initRenderEvent_ = nullptr;
        mailbox_.event = nullptr;
    }

    bool Start(HWND previewWindow, std::wstring& error);
    void Stop();
    bool IsRunning() const { return running_.load(); }
    void SetVSync(bool enabled) { vsync_ = enabled; }
    bool VSync() const { return vsync_.load(); }
    void ClearVideo(const std::wstring& statusMessage);
    void RenderStatusScreen(const std::wstring& statusMessage);
    void ReleaseD2DTarget();

    void DecodeThreadMain();
    void RenderThreadMain();
    bool CreateDevice(std::wstring& error);
    bool CreateSwapChain(std::wstring& error);
    bool ResizeSwapChain(UINT width, UINT height);
    bool EnsureVideoProcessor(UINT inputWidth, UINT inputHeight, UINT outputWidth, UINT outputHeight);
    // 1 = gepresenteerd, 0 = uitgesteld (geen frame-latency-slot vrij), -1 = fout.
    int RenderFrame(const DecodedTexture& frame, bool vsync, int64_t& renderBusyUs);
    void CleanupRenderResources();
    void CleanupSharedDevice();
    bool HasDxvaProfile(const GUID& profile) const;

    Metrics& metrics_;
    FrameQueue& queue_;
    RtpSession& rtp_;

    HWND hwnd_ = nullptr;
    std::atomic<bool> running_{false};
    std::atomic<bool> vsync_{false};  // standaard uit: Present met SyncInterval 0
    std::atomic<bool> initDecodeSucceeded_{false};
    std::atomic<bool> initRenderSucceeded_{false};
    std::atomic<bool> deviceLost_{false};
    std::wstring initDecodeError_;
    std::wstring initRenderError_;
    std::wstring adapterName_;
    HANDLE initDecodeEvent_ = nullptr;
    HANDLE initRenderEvent_ = nullptr;
    std::thread decodeThread_;
    std::thread renderThread_;
    FrameMailbox mailbox_;

    // Gedeeld tussen decode- en renderthread (D3D11 multithread-protected).
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<IMFDXGIDeviceManager> dxgiManager_;
    UINT resetToken_ = 0;
    std::atomic<bool> hasH264Dxva_{false};
    std::atomic<bool> hasHevcDxva_{false};

    // Alleen renderthread:
    ComPtr<IDXGISwapChain1> swapChain_;
    ComPtr<IDXGISwapChain2> swapChain2_;
    HANDLE frameLatencyWaitable_ = nullptr;
    bool tearingSupported_ = false;        // CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING)
    bool swapChainAllowsTearing_ = false;  // huidige swapchain is met ALLOW_TEARING aangemaakt
    UINT swapChainFlags_ = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    ComPtr<ID3D11RenderTargetView> rtv_;
    UINT swapWidth_ = 0;
    UINT swapHeight_ = 0;
    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
    ComPtr<ID3D11VideoProcessor> vp_;
    UINT vpInputWidth_ = 0;
    UINT vpInputHeight_ = 0;
    UINT vpOutputWidth_ = 0;
    UINT vpOutputHeight_ = 0;

    // Direct2D/DirectWrite voor het statusscherm (zwart + "Verbinding verbroken ...").
    ComPtr<ID2D1Factory> d2dFactory_;
    ComPtr<IDWriteFactory> dwriteFactory_;
    ComPtr<IDWriteTextFormat> statusTextFormat_;
    ComPtr<ID2D1RenderTarget> d2dTarget_;
    ComPtr<ID2D1SolidColorBrush> statusBrush_;
    bool d2dInitAttempted_ = false;
    bool d2dAvailable_ = false;

    // Wis-opdracht (vanuit de UI-thread) met generatienummer tegen stale frames.
    std::atomic<uint64_t> clearGeneration_{0};
    std::mutex clearMutex_;
    std::wstring clearStatus_;

    // Alleen decodethread:
    std::unique_ptr<DecoderPipeline> decoder_;
};

// ===========================================================================
// DecoderPipeline (MFT + textuurpool + CPU-uploadpad) - uitsluitend decodethread
// ===========================================================================

class MediaEngine::Impl::DecoderPipeline {
public:
    enum class SubmitStatus { Accepted, NotAccepting, NeedKeyframe, Failed };

    struct Candidate {
        ComPtr<IMFActivate> activate;
        std::wstring name;
        std::wstring hardwareUrl;
        bool hardwareEnum = false;
        bool async = false;
        bool d3dAware = false;
    };

    explicit DecoderPipeline(Impl& owner) : owner_(owner), metrics_(owner.metrics_) {}
    ~DecoderPipeline() { Reset(); }

    void Reset();
    // Houd de decode-buffering minimaal: maximaal 2 frames in flight.
    bool HasInputCapacity() const { return inFlight_ < 2; }
    int InFlight() const { return inFlight_; }
    SubmitStatus Submit(const DecodedFrame& frame, int64_t& busyUs);
    void DrainOutputs(std::vector<DecodedTexture>& outputs, int64_t& busyUs);

private:
    static std::vector<Candidate> EnumerateCandidates(VideoCodec codec);
    static bool CreateNv12Texture(ID3D11Device* device, UINT width, UINT height, D3D11_USAGE usage,
                                  UINT bindFlags, UINT cpuAccess, ComPtr<ID3D11Texture2D>& texture);
    bool Configure(const DecodedFrame& frame, bool allowD3D);
    bool OpenCandidate(const Candidate& candidate, bool useD3D, const DecodedFrame& frame, std::wstring& error);
    bool RenegotiateOutputType();
    bool CreateGpuResources(std::wstring& error);
    bool CreateUploadResources(std::wstring& error);
    ComPtr<IMFSample> CreateGpuSample(int slot, const DecodedFrame& frame, HRESULT& hr);
    ComPtr<IMFSample> CreateMemorySample(const DecodedFrame& frame, HRESULT& hr);
    int AcquirePoolSlot();
    bool BuildTextureFromSample(IMFSample* sample, int poolSlot, int64_t receivedQpcUs, std::vector<DecodedTexture>& outputs);
    bool UploadCpuBuffer(IMFMediaBuffer* buffer);
    void UpdateModeText();
    void NoteGpuOutput();
    void NoteCpuOutput();
    std::wstring ModeSummary() const;
    std::wstring DetailSummary() const;

    Impl& owner_;
    Metrics& metrics_;
    ComPtr<IMFTransform> mft_;
    std::wstring name_;
    std::wstring hardwareUrl_;
    ComPtr<IMFMediaType> outputType_;
    bool configured_ = false;
    bool useD3D_ = false;
    bool strictHardwareEnum_ = false;
    bool mftProvidesSamples_ = false;
    bool gpuOutputConfirmed_ = false;
    bool cpuOutputObserved_ = false;
    bool hardwareConfirmed_ = false;
    bool waitingForKeyframe_ = true;
    VideoCodec codec_ = VideoCodec::H264;
    uint32_t paramVersion_ = 0;
    int width_ = 0;          // gevraagde/display-afmetingen (bijv. 1920x1080)
    int height_ = 0;
    int fps_ = 60;
    UINT outWidth_ = 0;      // gecodeerde decoder-output/texelafmetingen (bijv. 1920x1088)
    UINT outHeight_ = 0;
    UINT texWidth_ = 0;
    UINT texHeight_ = 0;
    int inFlight_ = 0;
    MFT_OUTPUT_STREAM_INFO outInfo_ = {};
    std::vector<std::shared_ptr<TextureSlot>> pool_;
    ComPtr<ID3D11Texture2D> stagingTexture_;
    ComPtr<ID3D11Texture2D> uploadTexture_;
    std::unordered_map<int64_t, int64_t> inputReceivedUs_;
    uint64_t logThrottle_ = 0;
};

void MediaEngine::Impl::DecoderPipeline::Reset() {
    if (mft_ != nullptr) {
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        mft_.Reset();
    }
    outputType_.Reset();
    pool_.clear();
    stagingTexture_.Reset();
    uploadTexture_.Reset();
    inputReceivedUs_.clear();
    configured_ = false;
    useD3D_ = false;
    strictHardwareEnum_ = false;
    mftProvidesSamples_ = false;
    gpuOutputConfirmed_ = false;
    cpuOutputObserved_ = false;
    hardwareConfirmed_ = false;
    waitingForKeyframe_ = true;
    inFlight_ = 0;
    outWidth_ = outHeight_ = texWidth_ = texHeight_ = 0;
}

std::wstring MediaEngine::Impl::DecoderPipeline::ModeSummary() const {
    if (useD3D_ && (gpuOutputConfirmed_ || metrics_.dxvaConfirmed.load())) {
        return L"D3D11/DXVA (GPU-textuuroutput)";
    }
    if (useD3D_ && cpuOutputObserved_) {
        return L"D3D11-manager, CPU-output (geen DXVA-bewijs)";
    }
    if (useD3D_) {
        return L"D3D11/DXVA-pad (wacht op eerste output)";
    }
    return L"Software MF-decoder (CPU-output + D3D11-upload)";
}

std::wstring MediaEngine::Impl::DecoderPipeline::DetailSummary() const {
    std::wstring detail = L"MFT=" + name_;
    if (!hardwareUrl_.empty()) {
        detail += L"; hardware-URL=" + hardwareUrl_;
    }
    if (useD3D_) {
        detail += L"; D3D-manager=geaccepteerd";
        detail += std::wstring(L"; hardware-only-enumeratie=") + (strictHardwareEnum_ ? L"ja" : L"nee");
        detail += std::wstring(L"; GPU-output=") + ((gpuOutputConfirmed_ || metrics_.dxvaConfirmed.load()) ? L"IMFDXGIBuffer/ID3D11Texture2D" : L"nog niet bevestigd");
        const bool profile = codec_ == VideoCodec::HEVC ? owner_.hasHevcDxva_.load() : owner_.hasH264Dxva_.load();
        detail += std::wstring(L"; DXVA-profiel aanwezig=") + (profile ? L"ja" : L"nee");
    } else {
        detail += L"; geen D3D-manager; CPU IMFMediaBuffer -> NV12 staging/upload";
    }
    return detail;
}

void MediaEngine::Impl::DecoderPipeline::UpdateModeText() {
    metrics_.SetText(metrics_.decoderMft, name_);
    metrics_.SetText(metrics_.decoderMode, ModeSummary());
    metrics_.SetText(metrics_.decoderModeDetail, DetailSummary());
}

void MediaEngine::Impl::DecoderPipeline::NoteGpuOutput() {
    if (gpuOutputConfirmed_) {
        return;
    }
    gpuOutputConfirmed_ = true;
    cpuOutputObserved_ = false;
    hardwareConfirmed_ = true;
    metrics_.dxvaConfirmed = true;
    UpdateModeText();
    LogInfo("DECODER-BEWIJS: output gesampled via IMFDXGIBuffer -> ID3D11Texture2D (GPU-textuur); " +
            WideToUtf8(DetailSummary()));
}

void MediaEngine::Impl::DecoderPipeline::NoteCpuOutput() {
    cpuOutputObserved_ = true;
    if (!gpuOutputConfirmed_) {
        hardwareConfirmed_ = false;
        UpdateModeText();
        LogWarn("DECODER: MFT levert CPU-buffer in plaats van DXGI-textuur; " + WideToUtf8(DetailSummary()));
    }
}

std::vector<MediaEngine::Impl::DecoderPipeline::Candidate> MediaEngine::Impl::DecoderPipeline::EnumerateCandidates(VideoCodec codec) {
    std::vector<Candidate> candidates;
    const GUID subtype = codec == VideoCodec::HEVC ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    MFT_REGISTER_TYPE_INFO inputInfo = {MFMediaType_Video, subtype};

    auto collect = [&](UINT32 flags, bool hardwarePass) {
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        const HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, flags, &inputInfo, nullptr, &activates, &count);
        if (FAILED(hr)) {
            LogWarn("MFTEnumEx mislukt: " + HrString(hr));
            return;
        }
        for (UINT32 i = 0; i < count; ++i) {
            IMFActivate* activate = activates[i];
            Candidate candidate;
            WCHAR buffer[512] = {};
            UINT32 length = 0;
            if (SUCCEEDED(activate->GetString(MFT_FRIENDLY_NAME_Attribute, buffer, static_cast<UINT32>(_countof(buffer)), &length)) && buffer[0] != L'\0') {
                candidate.name = buffer;
            } else {
                candidate.name = L"<naamloze MFT>";
            }
            if (SUCCEEDED(activate->GetString(MFT_ENUM_HARDWARE_URL_Attribute, buffer, static_cast<UINT32>(_countof(buffer)), &length)) && buffer[0] != L'\0') {
                candidate.hardwareUrl = buffer;
            }
            UINT32 value = 0;
            if (SUCCEEDED(activate->GetUINT32(MF_TRANSFORM_ASYNC, &value))) {
                candidate.async = value != 0;
            }
            value = 0;
            if (SUCCEEDED(activate->GetUINT32(MF_SA_D3D11_AWARE, &value))) {
                candidate.d3dAware = value != 0;
            }
            candidate.hardwareEnum = hardwarePass || !candidate.hardwareUrl.empty();

            bool duplicate = false;
            for (auto& existing : candidates) {
                if (existing.name == candidate.name && existing.hardwareUrl == candidate.hardwareUrl) {
                    if (hardwarePass) {
                        existing.hardwareEnum = true;
                    }
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                candidate.activate = activate;
                LogDebug("MFT-kandidaat: " + WideToUtf8(candidate.name) +
                         " hardwareEnum=" + (candidate.hardwareEnum ? "ja" : "nee") +
                         " hardwareUrl=" + WideToUtf8(candidate.hardwareUrl) +
                         " async=" + (candidate.async ? "ja" : "nee") +
                         " d3d11Aware=" + (candidate.d3dAware ? "ja" : "nee"));
                candidates.push_back(std::move(candidate));
            }
            activate->Release();
        }
        CoTaskMemFree(activates);
    };

    collect(static_cast<UINT32>(MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER), true);
    collect(static_cast<UINT32>(MFT_ENUM_FLAG_ALL | MFT_ENUM_FLAG_SORTANDFILTER), false);
    return candidates;
}

bool MediaEngine::Impl::DecoderPipeline::CreateNv12Texture(ID3D11Device* device, UINT width, UINT height, D3D11_USAGE usage,
                                                           UINT bindFlags, UINT cpuAccess, ComPtr<ID3D11Texture2D>& texture) {
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = std::max<UINT>(2, (width + 1) & ~1u);
    desc.Height = std::max<UINT>(2, (height + 1) & ~1u);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.Usage = usage;
    desc.BindFlags = bindFlags;
    desc.CPUAccessFlags = cpuAccess;
    desc.MiscFlags = 0;
    texture.Reset();
    const HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
    if (FAILED(hr)) {
        LogError(Format("CreateTexture2D(NV12 %ux%u, usage=%u, bind=0x%X) mislukt: %s", desc.Width, desc.Height,
                        static_cast<unsigned>(usage), bindFlags, HrString(hr).c_str()));
        return false;
    }
    return true;
}

bool MediaEngine::Impl::DecoderPipeline::CreateGpuResources(std::wstring& error) {
    constexpr UINT kBind = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;
    stagingTexture_.Reset();
    uploadTexture_.Reset();
    pool_.clear();
    for (int i = 0; i < 4; ++i) {
        auto slot = std::make_shared<TextureSlot>();
        if (!CreateNv12Texture(owner_.device_.Get(), texWidth_, texHeight_, D3D11_USAGE_DEFAULT, kBind, 0, slot->texture)) {
            error = L"kon NV12-decodertextuur niet aanmaken";
            return false;
        }
        // Twee frames in flight + hooguit enkele MFT-samples; 4 texturen zijn ruim voldoende
        // en begrenzen het GPU-geheugen.
        pool_.push_back(std::move(slot));
    }
    return true;
}

bool MediaEngine::Impl::DecoderPipeline::CreateUploadResources(std::wstring& error) {
    if (stagingTexture_ != nullptr && uploadTexture_ != nullptr) {
        return true;
    }
    if (!CreateNv12Texture(owner_.device_.Get(), texWidth_, texHeight_, D3D11_USAGE_STAGING, 0,
                           D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, stagingTexture_)) {
        error = L"kon NV12-stagingtextuur niet aanmaken";
        return false;
    }
    if (!CreateNv12Texture(owner_.device_.Get(), texWidth_, texHeight_, D3D11_USAGE_DEFAULT,
                           D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE, 0, uploadTexture_)) {
        error = L"kon NV12-uploadtextuur niet aanmaken";
        return false;
    }
    return true;
}

bool MediaEngine::Impl::DecoderPipeline::OpenCandidate(const Candidate& candidate, bool wantD3D, const DecodedFrame& frame, std::wstring& error) {
    Reset();
    error.clear();
    ComPtr<IMFTransform> mft;
    HRESULT hr = candidate.activate->ActivateObject(IID_PPV_ARGS(&mft));
    if (FAILED(hr) || mft == nullptr) {
        error = L"ActivateObject mislukt (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }

    // Low-latency configuratie:
    // 1) IMFAttributes-store met MF_LOW_LATENCY = TRUE (via MFCreateAttributes) op de
    //    MFT-attribuutstore (IMFTransform::GetAttributes) zetten.
    // 2) CODECAPI_AVLowLatencyMode via ICodecAPI (H.264-decoder verwacht VT_UI4).
    ComPtr<IMFAttributes> lowLatencyConfig;
    if (SUCCEEDED(MFCreateAttributes(&lowLatencyConfig, 1)) && lowLatencyConfig != nullptr) {
        lowLatencyConfig->SetUINT32(MF_LOW_LATENCY, TRUE);
    }
    ComPtr<IMFAttributes> attributes;
    if (SUCCEEDED(mft->GetAttributes(&attributes)) && attributes != nullptr) {
        UINT32 lowLatencyValue = 0;
        if (lowLatencyConfig != nullptr && SUCCEEDED(lowLatencyConfig->GetUINT32(MF_LOW_LATENCY, &lowLatencyValue))) {
            const HRESULT lowLatencyHr = attributes->SetUINT32(MF_LOW_LATENCY, lowLatencyValue);
            UINT32 asyncOnMft = 0;
            UINT32 d3dAwareOnMft = 0;
            attributes->GetUINT32(MF_TRANSFORM_ASYNC, &asyncOnMft);
            attributes->GetUINT32(MF_SA_D3D11_AWARE, &d3dAwareOnMft);
            LogInfo(Format("decoder: MF_LOW_LATENCY=TRUE op MFT '%s' -> %s; MF_TRANSFORM_ASYNC=%u; MF_SA_D3D11_AWARE=%u",
                           WideToUtf8(candidate.name).c_str(), HrString(lowLatencyHr).c_str(), asyncOnMft, d3dAwareOnMft));
        }
    } else {
        LogDebug("decoder: IMFTransform::GetAttributes niet beschikbaar");
    }

    static const GUID kLowLatencyMode = {0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}};
    ComPtr<ICodecAPI> codecApi;
    mft.As(&codecApi);
    auto applyLowLatency = [&](const char* moment) {
        if (codecApi == nullptr) {
            return;
        }
        if (codecApi->IsSupported(const_cast<GUID*>(&kLowLatencyMode)) != S_OK) {
            LogInfo(std::string("decoder: CODECAPI_AVLowLatencyMode niet ondersteund (") + moment + ")");
            return;
        }
        VARIANT value;
        VariantInit(&value);
        value.vt = VT_UI4;
        value.ulVal = 1;
        HRESULT apiHr = codecApi->SetValue(const_cast<GUID*>(&kLowLatencyMode), &value);
        if (FAILED(apiHr)) {
            VariantInit(&value);
            value.vt = VT_BOOL;
            value.boolVal = VARIANT_TRUE;
            apiHr = codecApi->SetValue(const_cast<GUID*>(&kLowLatencyMode), &value);
        }
        LogInfo(Format("decoder: CODECAPI_AVLowLatencyMode=1 (%s) -> %s", moment, HrString(apiHr).c_str()));
    };
    applyLowLatency("voor mediatypen");

    if (wantD3D) {
        hr = mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(owner_.dxgiManager_.Get()));
        if (FAILED(hr)) {
            error = L"MFT_MESSAGE_SET_D3D_MANAGER mislukt (" + Utf8ToWide(HrString(hr)) + L")";
            return false;
        }
    }

    const GUID subtype = frame.codec == VideoCodec::HEVC ? MFVideoFormat_HEVC : MFVideoFormat_H264;
    auto makeInputType = [&](bool withSequenceHeader) -> ComPtr<IMFMediaType> {
        ComPtr<IMFMediaType> type;
        if (FAILED(MFCreateMediaType(&type))) {
            return nullptr;
        }
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, subtype);
        MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(frame.width), static_cast<UINT32>(frame.height));
        MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(frame.fps), 1);
        MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (withSequenceHeader && !frame.paramSetsAnnexB.empty()) {
            type->SetBlob(MF_MT_MPEG_SEQUENCE_HEADER, frame.paramSetsAnnexB.data(), static_cast<UINT32>(frame.paramSetsAnnexB.size()));
        }
        return type;
    };

    ComPtr<IMFMediaType> inputType = makeInputType(true);
    if (inputType == nullptr) {
        error = L"MFCreateMediaType(input) mislukt";
        return false;
    }
    hr = mft->SetInputType(0, inputType.Get(), 0);
    bool sequenceHeaderUsed = true;
    if (FAILED(hr)) {
        ComPtr<IMFMediaType> noHeader = makeInputType(false);
        if (noHeader != nullptr) {
            const HRESULT hr2 = mft->SetInputType(0, noHeader.Get(), 0);
            if (SUCCEEDED(hr2)) {
                inputType = noHeader;
                hr = hr2;
                sequenceHeaderUsed = false;
                LogWarn("MFT '" + WideToUtf8(candidate.name) + "' accepteert MF_MT_MPEG_SEQUENCE_HEADER niet; in-band parameterts gebruikt");
            }
        }
    }
    if (FAILED(hr)) {
        error = L"SetInputType(" + std::wstring(CodecWideName(frame.codec)) + L") mislukt (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }

    ComPtr<IMFMediaType> outputType;
    MFCreateMediaType(&outputType);
    outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    MFSetAttributeSize(outputType.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(frame.width), static_cast<UINT32>(frame.height));
    MFSetAttributeRatio(outputType.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(frame.fps), 1);
    MFSetAttributeRatio(outputType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    outputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    hr = mft->SetOutputType(0, outputType.Get(), 0);
    if (FAILED(hr)) {
        error = Utf8ToWide(Format("SetOutputType(NV12 %dx%d@%d) mislukt (0x%08lX)", frame.width, frame.height, frame.fps,
                                  static_cast<unsigned long>(hr)));
        return false;
    }

    ComPtr<IMFMediaType> actualOutput;
    UINT32 actualW = static_cast<UINT32>(frame.width);
    UINT32 actualH = static_cast<UINT32>(frame.height);
    if (SUCCEEDED(mft->GetOutputCurrentType(0, &actualOutput)) && actualOutput != nullptr) {
        UINT32 w = 0;
        UINT32 h = 0;
        if (SUCCEEDED(MFGetAttributeSize(actualOutput.Get(), MF_MT_FRAME_SIZE, &w, &h)) && w != 0 && h != 0) {
            actualW = w;
            actualH = h;
        }
        GUID actualSubtype = {};
        if (SUCCEEDED(actualOutput->GetGUID(MF_MT_SUBTYPE, &actualSubtype)) && !IsEqualGUID(actualSubtype, MFVideoFormat_NV12)) {
            error = L"decoder onderhandelde geen NV12-output";
            return false;
        }
    }

    MFT_OUTPUT_STREAM_INFO streamInfo = {};
    hr = mft->GetOutputStreamInfo(0, &streamInfo);
    if (FAILED(hr)) {
        error = L"GetOutputStreamInfo mislukt (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }

    mft_ = mft;
    outputType_ = actualOutput;
    name_ = candidate.name;
    hardwareUrl_ = candidate.hardwareUrl;
    strictHardwareEnum_ = candidate.hardwareEnum;
    useD3D_ = wantD3D;
    codec_ = frame.codec;
    paramVersion_ = frame.paramVersion;
    width_ = frame.width;
    height_ = frame.height;
    fps_ = frame.fps;
    outWidth_ = actualW;
    outHeight_ = actualH;
    texWidth_ = (actualW + 1) & ~1u;
    texHeight_ = (actualH + 1) & ~1u;
    outInfo_ = streamInfo;
    mftProvidesSamples_ = (streamInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
    gpuOutputConfirmed_ = false;
    cpuOutputObserved_ = false;
    hardwareConfirmed_ = false;
    inFlight_ = 0;
    waitingForKeyframe_ = true;
    inputReceivedUs_.clear();

    if (wantD3D) {
        if (!CreateGpuResources(error)) {
            Reset();
            return false;
        }
    } else {
        if (!CreateUploadResources(error)) {
            Reset();
            return false;
        }
    }

    LogInfo(Format("decoder: MFT '%s' geconfigureerd: codec=%s zichtbaar=%dx%d@%d uit(textuur)=%ux%u NV12, seqHeader=%zu bytes (%s), D3D-manager=%s, outputFlags=0x%X (providesSamples=%s), cbSize=%u",
                   WideToUtf8(name_).c_str(), CodecProtocolName(frame.codec), width_, height_, frame.fps,
                   actualW, actualH, frame.paramSetsAnnexB.size(), sequenceHeaderUsed ? "gebruikt" : "in-band",
                   wantD3D ? "ja" : "nee", streamInfo.dwFlags, mftProvidesSamples_ ? "ja" : "nee", streamInfo.cbSize));

    applyLowLatency("na mediatypen");
    hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        LogWarn("decoder: NOTIFY_BEGIN_STREAMING gaf " + HrString(hr));
    }
    hr = mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) {
        LogWarn("decoder: NOTIFY_START_OF_STREAM gaf " + HrString(hr));
    }
    configured_ = true;
    return true;
}

bool MediaEngine::Impl::DecoderPipeline::RenegotiateOutputType() {
    if (mft_ == nullptr) {
        return false;
    }
    MFT_OUTPUT_STREAM_INFO streamInfo = {};
    if (SUCCEEDED(mft_->GetOutputStreamInfo(0, &streamInfo))) {
        outInfo_ = streamInfo;
        mftProvidesSamples_ = (streamInfo.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
    }
    for (DWORD index = 0; index < 32; ++index) {
        ComPtr<IMFMediaType> available;
        if (FAILED(mft_->GetOutputAvailableType(0, index, &available)) || available == nullptr) {
            break;
        }
        GUID subtype = {};
        UINT32 w = 0;
        UINT32 h = 0;
        available->GetGUID(MF_MT_SUBTYPE, &subtype);
        MFGetAttributeSize(available.Get(), MF_MT_FRAME_SIZE, &w, &h);
        LogDebug(Format("decoder: beschikbaar outputtype[%lu]: subtype=%s %ux%u", index,
                        IsEqualGUID(subtype, MFVideoFormat_NV12) ? "NV12" : "anders", w, h));
        if (!IsEqualGUID(subtype, MFVideoFormat_NV12)) {
            continue;
        }
        const HRESULT hr = mft_->SetOutputType(0, available.Get(), 0);
        if (FAILED(hr)) {
            LogWarn("decoder: SetOutputType na stream-change mislukt: " + HrString(hr));
            continue;
        }
        outputType_ = available;
        if (w != 0 && h != 0 && (w != outWidth_ || h != outHeight_)) {
            LogInfo(Format("decoder: outputformaat gewijzigd naar %ux%u; textuurpool opnieuw aanmaken", w, h));
            // Als de decoder daadwerkelijk een kleinere resolutie levert dan geconfigureerd
            // (bijv. geconfigureerd 1920x1080 maar SPS/stream is 1280x720), dan moeten de
            // zichtbare afmetingen voor bron-rect en aspect ratio meebewegen. Bij een grotere
            // uitgelijnde textuur (1920x1088 bij zichtbaar 1920x1080) blijft het zichtbare deel staan.
            const int clampedWidth = std::min<int>(width_, static_cast<int>(w));
            const int clampedHeight = std::min<int>(height_, static_cast<int>(h));
            if (clampedWidth != width_ || clampedHeight != height_) {
                LogWarn(Format("decoder: output %ux%u is kleiner dan geconfigureerd %dx%d; zichtbare afmetingen aangepast naar %dx%d",
                               w, h, width_, height_, clampedWidth, clampedHeight));
                width_ = clampedWidth;
                height_ = clampedHeight;
            }
            outWidth_ = w;
            outHeight_ = h;
            texWidth_ = (w + 1) & ~1u;
            texHeight_ = (h + 1) & ~1u;
            std::wstring ignored;
            if (useD3D_) {
                CreateGpuResources(ignored);
            } else {
                stagingTexture_.Reset();
                uploadTexture_.Reset();
            }
        }
        LogInfo(Format("decoder: outputtype na stream-change: NV12 %ux%u (flags=0x%X)", outWidth_, outHeight_, outInfo_.dwFlags));
        return true;
    }
    if (outputType_ != nullptr && SUCCEEDED(mft_->SetOutputType(0, outputType_.Get(), 0))) {
        LogWarn("decoder: geen NV12-optie gevonden; oorspronkelijk outputtype opnieuw ingesteld");
        return true;
    }
    LogError("decoder: outputtype na MF_E_TRANSFORM_STREAM_CHANGE kon niet worden ingesteld");
    return false;
}

bool MediaEngine::Impl::DecoderPipeline::Configure(const DecodedFrame& frame, bool allowD3D) {
    if (frame.paramSetsAnnexB.empty() || !frame.keyframe) {
        return false;
    }
    {
        wchar_t* forceSoftware = nullptr;
        size_t forceLength = 0;
        if (_wdupenv_s(&forceSoftware, &forceLength, L"FLUENT_FORCE_SOFTWARE") == 0 && forceSoftware != nullptr) {
            LogWarn("decoder: FLUENT_FORCE_SOFTWARE gezet; D3D11-pad wordt overgeslagen");
            allowD3D = false;
            free(forceSoftware);
        }
    }
    Reset();
    LogInfo(Format("decoder: configureren voor %s %dx%d@%d (paramVersie %u, SPS/PPS-bytes %zu, modus=%s)",
                   CodecProtocolName(frame.codec), frame.width, frame.height, frame.fps, frame.paramVersion,
                   frame.paramSetsAnnexB.size(), allowD3D ? "D3D11/DXVA proberen" : "software fallback"));
    const std::vector<Candidate> candidates = EnumerateCandidates(frame.codec);
    if (candidates.empty()) {
        LogError("decoder: geen Media Foundation decoder-MFT gevonden voor " + std::string(CodecProtocolName(frame.codec)));
        return false;
    }

    if (allowD3D) {
        for (const auto& candidate : candidates) {
            if (candidate.async) {
                LogDebug("decoder: asynchrone MFT overgeslagen in synchrone pipeline: " + WideToUtf8(candidate.name));
                continue;
            }
            std::wstring error;
            if (OpenCandidate(candidate, true, frame, error)) {
                LogInfo(Format("decoder: D3D11/DXVA-pad gekozen: MFT='%s' (hardware-only-enumeratie=%s, hardware-URL=%s, d3d11Aware=%s)",
                               WideToUtf8(name_).c_str(), strictHardwareEnum_ ? "ja" : "nee",
                               hardwareUrl_.empty() ? "-" : WideToUtf8(hardwareUrl_).c_str(), candidate.d3dAware ? "ja" : "nee"));
                UpdateModeText();
                return true;
            }
            LogWarn("decoder: MFT '" + WideToUtf8(candidate.name) + "' D3D11-pad niet bruikbaar: " + WideToUtf8(error));
        }
    }

    for (const auto& candidate : candidates) {
        if (candidate.async) {
            continue;
        }
        std::wstring error;
        if (OpenCandidate(candidate, false, frame, error)) {
            LogWarn(Format("decoder: SOFTWARE FALLBACK actief: MFT='%s' zonder D3D-manager; output=%s",
                           WideToUtf8(name_).c_str(), mftProvidesSamples_ ? "MFT-samples (CPU)" : "CPU IMFMediaBuffer"));
            UpdateModeText();
            return true;
        }
        LogWarn("decoder: MFT '" + WideToUtf8(candidate.name) + "' softwarepad niet bruikbaar: " + WideToUtf8(error));
    }
    return false;
}

int MediaEngine::Impl::DecoderPipeline::AcquirePoolSlot() {
    for (size_t i = 0; i < pool_.size(); ++i) {
        bool expected = false;
        if (pool_[i]->inUse.compare_exchange_strong(expected, true)) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

ComPtr<IMFSample> MediaEngine::Impl::DecoderPipeline::CreateGpuSample(int slot, const DecodedFrame& frame, HRESULT& hr) {
    hr = S_OK;
    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) {
        return nullptr;
    }
    ComPtr<IMFMediaBuffer> buffer;
    hr = MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), pool_[static_cast<size_t>(slot)]->texture.Get(), 0, FALSE, &buffer);
    if (FAILED(hr)) {
        return nullptr;
    }
    hr = sample->AddBuffer(buffer.Get());
    if (FAILED(hr)) {
        return nullptr;
    }
    if (frame.fps > 0) {
        sample->SetSampleTime(FrameSampleTimeUs(frame));
        sample->SetSampleDuration(static_cast<LONGLONG>(1000000LL / std::max(1, frame.fps)));
    }
    return sample;
}

ComPtr<IMFSample> MediaEngine::Impl::DecoderPipeline::CreateMemorySample(const DecodedFrame& frame, HRESULT& hr) {
    hr = S_OK;
    DWORD size = outInfo_.cbSize;
    const DWORD minimum = static_cast<DWORD>(texWidth_) * texHeight_ * 3u / 2u;
    if (size < minimum) {
        size = minimum;
    }
    ComPtr<IMFMediaBuffer> buffer;
    hr = MFCreateMemoryBuffer(size, &buffer);
    if (FAILED(hr)) {
        return nullptr;
    }
    ComPtr<IMFSample> sample;
    hr = MFCreateSample(&sample);
    if (FAILED(hr)) {
        return nullptr;
    }
    hr = sample->AddBuffer(buffer.Get());
    if (FAILED(hr)) {
        return nullptr;
    }
    if (frame.fps > 0) {
        sample->SetSampleTime(FrameSampleTimeUs(frame));
        sample->SetSampleDuration(static_cast<LONGLONG>(1000000LL / std::max(1, frame.fps)));
    }
    return sample;
}

MediaEngine::Impl::DecoderPipeline::SubmitStatus MediaEngine::Impl::DecoderPipeline::Submit(const DecodedFrame& frame, int64_t& busyUs) {
    busyUs = 0;
    const bool sameConfig = configured_ && codec_ == frame.codec && paramVersion_ == frame.paramVersion &&
                            width_ == frame.width && height_ == frame.height && fps_ == frame.fps;
    if (!sameConfig) {
        if (!frame.keyframe || frame.paramSetsAnnexB.empty()) {
            if (logThrottle_++ < 5 || (logThrottle_ % 240) == 0) {
                LogDebug(Format("decoder: frame genegeerd tot keyframe+parameterts beschikbaar is (key=%d ps=%zu)", frame.keyframe ? 1 : 0, frame.paramSetsAnnexB.size()));
            }
            return SubmitStatus::NeedKeyframe;
        }
        if (!Configure(frame, true)) {
            LogError("decoder: configureren mislukt voor " + std::string(CodecProtocolName(frame.codec)));
            return SubmitStatus::Failed;
        }
    }
    if (waitingForKeyframe_ && !frame.keyframe) {
        return SubmitStatus::NeedKeyframe;
    }

    // Diagnostiek: met FLUENT_DUMP_AU=<pad> worden de eerste access units als ruwe
    // H.264/HEVC Annex-B weggeschreven.
    {
        static int dumpedFrames = 0;
        wchar_t* dumpPath = nullptr;
        size_t dumpPathLength = 0;
        if (dumpedFrames < 3 && _wdupenv_s(&dumpPath, &dumpPathLength, L"FLUENT_DUMP_AU") == 0 && dumpPath != nullptr) {
            FILE* dumpFile = nullptr;
            if (_wfopen_s(&dumpFile, dumpPath, L"ab") == 0 && dumpFile != nullptr) {
                std::fwrite(frame.annexB.data(), 1, frame.annexB.size(), dumpFile);
                std::fclose(dumpFile);
                LogInfo(Format("decoder: access unit %d gedumpt (%zu bytes, key=%d) naar %s", dumpedFrames, frame.annexB.size(),
                               frame.keyframe ? 1 : 0, WideToUtf8(dumpPath).c_str()));
            }
            ++dumpedFrames;
        }
        if (dumpPath != nullptr) {
            free(dumpPath);
        }
    }

    auto submitOnce = [&](const DecodedFrame& f) -> HRESULT {
        ComPtr<IMFMediaBuffer> buffer;
        HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(f.annexB.size()), &buffer);
        if (FAILED(hr)) {
            return hr;
        }
        BYTE* dst = nullptr;
        hr = buffer->Lock(&dst, nullptr, nullptr);
        if (FAILED(hr)) {
            return hr;
        }
        std::memcpy(dst, f.annexB.data(), f.annexB.size());
        buffer->Unlock();
        buffer->SetCurrentLength(static_cast<DWORD>(f.annexB.size()));

        ComPtr<IMFSample> sample;
        hr = MFCreateSample(&sample);
        if (FAILED(hr)) {
            return hr;
        }
        sample->AddBuffer(buffer.Get());
        sample->SetSampleTime(FrameSampleTimeUs(f));
        sample->SetSampleDuration(static_cast<LONGLONG>(1000000LL / std::max(1, f.fps)));
        if (waitingForKeyframe_) {
            sample->SetUINT32(MFSampleExtension_Discontinuity, TRUE);
        }
        const int64_t t0 = QpcUs();
        hr = mft_->ProcessInput(0, sample.Get(), 0);
        busyUs += QpcUs() - t0;
        return hr;
    };

    HRESULT hr = submitOnce(frame);
    if (hr == MF_E_NOTACCEPTING) {
        return SubmitStatus::NotAccepting;
    }
    if (FAILED(hr) && useD3D_) {
        LogWarn("decoder: ProcessInput mislukte op D3D11-pad (" + HrString(hr) + "); software fallback proberen");
        if (Configure(frame, false)) {
            hr = submitOnce(frame);
        }
    }
    if (hr == MF_E_NOTACCEPTING) {
        return SubmitStatus::NotAccepting;
    }
    if (FAILED(hr)) {
        if (logThrottle_++ < 10 || (logThrottle_ % 240) == 0) {
            LogError("decoder: ProcessInput mislukt (" + HrString(hr) + ")");
        }
        return SubmitStatus::Failed;
    }
    ++inFlight_;
    waitingForKeyframe_ = false;
    inputReceivedUs_[FrameSampleTimeUs(frame)] = frame.receivedQpcUs;
    return SubmitStatus::Accepted;
}

bool MediaEngine::Impl::DecoderPipeline::UploadCpuBuffer(IMFMediaBuffer* buffer) {
    if (buffer == nullptr || stagingTexture_ == nullptr || uploadTexture_ == nullptr) {
        return false;
    }
    ComPtr<IMF2DBuffer> buffer2d;
    bool locked2d = false;
    bool locked = false;
    BYTE* scan0 = nullptr;
    LONG pitch = 0;
    BYTE* data = nullptr;
    DWORD length = 0;

    if (SUCCEEDED(buffer->QueryInterface(IID_PPV_ARGS(&buffer2d))) && buffer2d != nullptr) {
        if (SUCCEEDED(buffer2d->Lock2D(&scan0, &pitch)) && scan0 != nullptr) {
            locked2d = true;
        }
    }
    if (!locked2d) {
        if (FAILED(buffer->Lock(&data, nullptr, &length)) || data == nullptr) {
            LogError("decoder: CPU-outputbuffer kon niet gelockt worden");
            return false;
        }
        locked = true;
        pitch = static_cast<LONG>(outWidth_);
        if (length >= 1) {
            const uint64_t inferred = (static_cast<uint64_t>(length) * 2u) / (3u * std::max<UINT>(1, outHeight_));
            if (inferred >= outWidth_ && inferred * outHeight_ * 3u / 2u == length) {
                pitch = static_cast<LONG>(inferred);
            }
        }
    }

    const BYTE* source = locked2d ? scan0 : data;
    if (source == nullptr || pitch < static_cast<LONG>(outWidth_)) {
        if (locked2d) buffer2d->Unlock2D();
        if (locked) buffer->Unlock();
        LogError(Format("decoder: ongeldige CPU-outputlayout (pitch=%ld, breedte=%u)", pitch, outWidth_));
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped = {};
    HRESULT hr = owner_.context_->Map(stagingTexture_.Get(), 0, D3D11_MAP_WRITE, 0, &mapped);
    if (FAILED(hr)) {
        if (locked2d) buffer2d->Unlock2D();
        if (locked) buffer->Unlock();
        LogError("decoder: Map(staging) mislukt: " + HrString(hr));
        return false;
    }

    BYTE* dst = static_cast<BYTE*>(mapped.pData);
    const UINT dstPitch = mapped.RowPitch;
    const UINT copyY = std::min<UINT>(outWidth_, dstPitch);
    const UINT chromaRows = (outHeight_ + 1) / 2;
    for (UINT y = 0; y < outHeight_; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * dstPitch, source + static_cast<size_t>(y) * pitch, copyY);
    }
    const BYTE* uvSource = source + static_cast<size_t>(pitch) * outHeight_;
    BYTE* uvDest = dst + static_cast<size_t>(dstPitch) * texHeight_;
    for (UINT y = 0; y < chromaRows; ++y) {
        std::memcpy(uvDest + static_cast<size_t>(y) * dstPitch, uvSource + static_cast<size_t>(y) * pitch, copyY);
    }
    owner_.context_->Unmap(stagingTexture_.Get(), 0);
    owner_.context_->CopyResource(uploadTexture_.Get(), stagingTexture_.Get());

    if (locked2d) buffer2d->Unlock2D();
    if (locked) buffer->Unlock();
    return true;
}

bool MediaEngine::Impl::DecoderPipeline::BuildTextureFromSample(IMFSample* sample, int poolSlot, int64_t receivedQpcUs, std::vector<DecodedTexture>& outputs) {
    if (sample == nullptr) {
        return false;
    }
    ComPtr<IMFMediaBuffer> buffer;
    HRESULT hr = sample->GetBufferByIndex(0, &buffer);
    if (FAILED(hr) || buffer == nullptr) {
        LogError("decoder: output-sample zonder buffer: " + HrString(hr));
        return false;
    }

    // GPU-pad: IMFDXGIBuffer -> ID3D11Texture2D, geen CPU-readback of extra copy.
    ComPtr<IMFDXGIBuffer> dxgiBuffer;
    if (SUCCEEDED(buffer.As(&dxgiBuffer)) && dxgiBuffer != nullptr) {
        ComPtr<ID3D11Texture2D> texture;
        const HRESULT resourceHr = dxgiBuffer->GetResource(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(texture.GetAddressOf()));
        UINT subresource = 0;
        dxgiBuffer->GetSubresourceIndex(&subresource);
        if (SUCCEEDED(resourceHr) && texture != nullptr) {
            DecodedTexture out;
            out.texture = texture;
            if (poolSlot >= 0 && static_cast<size_t>(poolSlot) < pool_.size()) {
                out.slot = pool_[static_cast<size_t>(poolSlot)];
            }
            out.subresource = subresource;
            // Zichtbare afmetingen (1920x1080), niet de uitgelijnde textuurmaat (1920x1088).
            out.width = width_;
            out.height = height_;
            out.receivedQpcUs = receivedQpcUs;
            NoteGpuOutput();
            outputs.push_back(std::move(out));
            return true;
        }
        LogWarn("decoder: IMFDXGIBuffer zonder ID3D11Texture2D (" + HrString(resourceHr) + "); CPU-pad proberen");
    }

    // CPU-pad (software-decoder of MFT die ondanks D3D-manager een systeemgeheugenbuffer levert).
    if (useD3D_) {
        NoteCpuOutput();
    }
    std::wstring error;
    if (!CreateUploadResources(error)) {
        LogError("decoder: " + WideToUtf8(error));
        return false;
    }
    if (!UploadCpuBuffer(buffer.Get())) {
        return false;
    }
    DecodedTexture out;
    out.texture = uploadTexture_;
    out.subresource = 0;
    out.width = width_;
    out.height = height_;
    out.receivedQpcUs = receivedQpcUs;
    outputs.push_back(std::move(out));
    return true;
}

void MediaEngine::Impl::DecoderPipeline::DrainOutputs(std::vector<DecodedTexture>& outputs, int64_t& busyUs) {
    if (!configured_ || mft_ == nullptr) {
        return;
    }
    while (true) {
        MFT_OUTPUT_DATA_BUFFER outputBuffer = {};
        outputBuffer.dwStreamID = 0;
        ComPtr<IMFSample> providedSample;
        int poolSlot = -1;

        if (mftProvidesSamples_) {
            // MFT levert zelf de outputsamples (pSample = nullptr). De Xbox/Windows
            // H.264-decoder accepteert daarnaast ook eigen D3D11-samples; de
            // HEVC Video Extension geeft E_INVALIDARG bij een caller-sample.
            outputBuffer.pSample = nullptr;
        } else if (useD3D_) {
            poolSlot = AcquirePoolSlot();
            if (poolSlot < 0) {
                break;  // geen vrije NV12-textuur; volgende iteratie opnieuw
            }
            HRESULT sampleHr = S_OK;
            providedSample = CreateGpuSample(poolSlot, DecodedFrame{}, sampleHr);
            if (providedSample == nullptr) {
                pool_[static_cast<size_t>(poolSlot)]->inUse = false;
                LogError("decoder: GPU-outputsample aanmaken mislukt: " + HrString(sampleHr));
                break;
            }
            outputBuffer.pSample = providedSample.Get();
        } else {
            HRESULT sampleHr = S_OK;
            providedSample = CreateMemorySample(DecodedFrame{}, sampleHr);
            if (providedSample == nullptr) {
                LogError("decoder: CPU-outputsample aanmaken mislukt: " + HrString(sampleHr));
                break;
            }
            outputBuffer.pSample = providedSample.Get();
        }

        DWORD status = 0;
        const int64_t t0 = QpcUs();
        const HRESULT hr = mft_->ProcessOutput(0, 1, &outputBuffer, &status);
        busyUs += QpcUs() - t0;

        if (SUCCEEDED(hr)) {
            if (outputBuffer.pSample == nullptr) {
                if (poolSlot >= 0) pool_[static_cast<size_t>(poolSlot)]->inUse = false;
                if (outputBuffer.pEvents != nullptr) outputBuffer.pEvents->Release();
                break;
            }
            ComPtr<IMFSample> resultSample = providedSample;
            if (outputBuffer.pSample != providedSample.Get()) {
                resultSample.Attach(outputBuffer.pSample);
            }
            int usedSlot = -1;
            if (providedSample != nullptr && resultSample.Get() == providedSample.Get()) {
                usedSlot = poolSlot;
            } else if (poolSlot >= 0) {
                pool_[static_cast<size_t>(poolSlot)]->inUse = false;
            }
            LONGLONG sampleTime = 0;
            int64_t receivedUs = QpcUs();
            if (SUCCEEDED(resultSample->GetSampleTime(&sampleTime))) {
                const auto it = inputReceivedUs_.find(static_cast<int64_t>(sampleTime));
                if (it != inputReceivedUs_.end()) {
                    receivedUs = it->second;
                    inputReceivedUs_.erase(it);
                }
            }
            const size_t before = outputs.size();
            const bool built = BuildTextureFromSample(resultSample.Get(), usedSlot, receivedUs, outputs);
            if (!built) {
                if (usedSlot >= 0) pool_[static_cast<size_t>(usedSlot)]->inUse = false;
            } else if (usedSlot >= 0 && outputs.size() > before && outputs.back().slot == nullptr) {
                // CPU-uploadpad gebruikt de pooltextuur niet.
                pool_[static_cast<size_t>(usedSlot)]->inUse = false;
            }
            if (outputBuffer.pEvents != nullptr) {
                outputBuffer.pEvents->Release();
            }
            if (inFlight_ > 0) {
                --inFlight_;
            }
            if (built) {
                continue;
            }
            break;
        }

        if (poolSlot >= 0) {
            pool_[static_cast<size_t>(poolSlot)]->inUse = false;
        }
        if (outputBuffer.pEvents != nullptr) {
            outputBuffer.pEvents->Release();
        }
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            break;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            LogWarn("decoder: ProcessOutput meldt MF_E_TRANSFORM_STREAM_CHANGE; outputtype opnieuw onderhandelen");
            if (RenegotiateOutputType()) {
                continue;
            }
            break;
        }
        if (logThrottle_++ < 10 || (logThrottle_ % 240) == 0) {
            LogError(Format("decoder: ProcessOutput mislukt (%s, status=0x%08lX)", HrString(hr).c_str(), status));
        }
        break;
    }
}

// ===========================================================================
// D3D11-device, flip-model swapchain, video processor
// ===========================================================================

bool MediaEngine::Impl::HasDxvaProfile(const GUID& profile) const {
    if (videoDevice_ == nullptr) {
        return false;
    }
    const UINT count = videoDevice_->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < count; ++i) {
        GUID candidate = {};
        if (SUCCEEDED(videoDevice_->GetVideoDecoderProfile(i, &candidate)) && IsEqualGUID(candidate, profile)) {
            return true;
        }
    }
    return false;
}

bool MediaEngine::Impl::CreateDevice(std::wstring& error) {
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        error = L"CreateDXGIFactory1 mislukt (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }

    const UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};

    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapters1(index, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hr)) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc = {};
        adapter->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            continue;
        }
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_0;
        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels,
                               static_cast<UINT>(_countof(levels)), D3D11_SDK_VERSION, &device, &featureLevel, &context);
        if (hr == E_INVALIDARG) {
            hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels + 1, 1,
                                   D3D11_SDK_VERSION, &device, &featureLevel, &context);
        }
        if (FAILED(hr)) {
            LogWarn(Format("D3D11CreateDevice op adapter '%s' mislukt: %s", WideToUtf8(desc.Description).c_str(), HrString(hr).c_str()));
            continue;
        }
        device_ = device;
        context_ = context;
        adapterName_ = desc.Description;
        LogInfo(Format("D3D11-device: adapter='%s' (VendorId=0x%04X DeviceId=0x%04X, VRAM %llu MB), feature level 0x%X, VIDEO_SUPPORT|BGRA_SUPPORT",
                       WideToUtf8(desc.Description).c_str(), desc.VendorId, desc.DeviceId,
                       static_cast<unsigned long long>(desc.DedicatedVideoMemory / (1024ull * 1024ull)), static_cast<unsigned>(featureLevel)));
        break;
    }
    if (device_ == nullptr) {
        error = L"geen hardware D3D11-device met video-ondersteuning beschikbaar";
        return false;
    }

    ComPtr<ID3D10Multithread> multithread;
    if (SUCCEEDED(context_.As(&multithread))) {
        multithread->SetMultithreadProtected(TRUE);
    }
    hr = device_.As(&videoDevice_);
    if (FAILED(hr) || FAILED(context_.As(&videoContext_))) {
        error = L"ID3D11VideoDevice/ID3D11VideoContext niet beschikbaar (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }

    hr = MFCreateDXGIDeviceManager(&resetToken_, &dxgiManager_);
    if (FAILED(hr)) {
        error = L"MFCreateDXGIDeviceManager mislukt (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }
    hr = dxgiManager_->ResetDevice(device_.Get(), resetToken_);
    if (FAILED(hr)) {
        error = L"IMFDXGIDeviceManager::ResetDevice mislukt (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }

    hasH264Dxva_ = HasDxvaProfile(D3D11_DECODER_PROFILE_H264_VLD_NOFGT) ||
                   HasDxvaProfile(D3D11_DECODER_PROFILE_H264_VLD_FGT) ||
                   HasDxvaProfile(D3D11_DECODER_PROFILE_H264_VLD_WITHFMOASO_NOFGT) ||
                   HasDxvaProfile(D3D11_DECODER_PROFILE_H264_VLD_MULTIVIEW_NOFGT);
    hasHevcDxva_ = HasDxvaProfile(D3D11_DECODER_PROFILE_HEVC_VLD_MAIN) ||
                   HasDxvaProfile(D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10);
    LogInfo(Format("DXVA/D3D11 decodeerprofielen: totaal %u; H.264 VLD=%s; HEVC Main/Main10=%s; D3D11-device-manager actief",
                   videoDevice_->GetVideoDecoderProfileCount(), hasH264Dxva_.load() ? "ja" : "nee", hasHevcDxva_.load() ? "ja" : "nee"));
    return true;
}

bool MediaEngine::Impl::CreateSwapChain(std::wstring& error) {
    RECT rc = {};
    GetClientRect(hwnd_, &rc);
    UINT width = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
    UINT height = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));

    ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr = device_.As(&dxgiDevice);
    if (FAILED(hr)) {
        error = L"IDXGIDevice niet beschikbaar";
        return false;
    }
    ComPtr<IDXGIAdapter> adapter;
    dxgiDevice->GetAdapter(&adapter);
    ComPtr<IDXGIFactory2> factory2;
    hr = adapter->GetParent(IID_PPV_ARGS(&factory2));
    if (FAILED(hr)) {
        error = L"IDXGIFactory2 niet beschikbaar (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }

    // DXGI tearing-ondersteuning controleren via IDXGIFactory5::CheckFeatureSupport.
    ComPtr<IDXGIFactory5> factory5;
    const HRESULT factory5Hr = factory2.As(&factory5);
    if (SUCCEEDED(factory5Hr) && factory5 != nullptr) {
        BOOL tearingSupported = FALSE;
        const HRESULT tearHr = factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearingSupported,
                                                             sizeof(tearingSupported));
        tearingSupported_ = SUCCEEDED(tearHr) && tearingSupported == TRUE;
        LogInfo(Format("DXGI tearing: CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING) -> hr=%s, supported=%s",
                       HrString(tearHr).c_str(), tearingSupported_ ? "ja" : "nee"));
    } else {
        tearingSupported_ = false;
        LogWarn("DXGI tearing: IDXGIFactory5 niet beschikbaar (" + HrString(factory5Hr) + "); tearing uit");
    }
    // ALLOW_TEARING alleen op de swapchain zetten wanneer VSync uit staat (en DXGI het ondersteunt).
    const bool wantTearing = tearingSupported_ && !vsync_.load();
    UINT swapFlags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (wantTearing) {
        swapFlags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    DXGI_SWAP_CHAIN_DESC1 desc = {};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    // Flip-model vereist minimaal 2 buffers; SetMaximumFrameLatency(1) begrenst het
    // aantal frames dat tegelijk in de presentatiewachtrij zit tot 1.
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    desc.Flags = swapFlags;
    hr = factory2->CreateSwapChainForHwnd(device_.Get(), hwnd_, &desc, nullptr, nullptr, &swapChain_);
    if (FAILED(hr)) {
        error = L"CreateSwapChainForHwnd(FLIP_DISCARD) mislukt (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }
    swapChainFlags_ = swapFlags;
    swapChainAllowsTearing_ = wantTearing;
    factory2->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);

    if (SUCCEEDED(swapChain_.As(&swapChain2_)) && swapChain2_ != nullptr) {
        const HRESULT latencyHr = swapChain2_->SetMaximumFrameLatency(1);
        frameLatencyWaitable_ = swapChain2_->GetFrameLatencyWaitableObject();
        LogInfo(Format("swapchain: FLIP_DISCARD, flags=0x%X (ALLOW_TEARING=%s), %u buffers, SetMaximumFrameLatency(1) -> %s, waitable=%s",
                       swapFlags, wantTearing ? "ja" : "nee", desc.BufferCount, HrString(latencyHr).c_str(),
                       frameLatencyWaitable_ != nullptr ? "ja" : "nee"));
    } else {
        LogWarn("swapchain: IDXGISwapChain2 niet beschikbaar; geen frame-latency-waitable");
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) {
        error = L"swapchain GetBuffer mislukt (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }
    hr = device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &rtv_);
    if (FAILED(hr)) {
        error = L"CreateRenderTargetView mislukt (" + Utf8ToWide(HrString(hr)) + L")";
        return false;
    }
    swapWidth_ = width;
    swapHeight_ = height;

    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    context_->ClearRenderTargetView(rtv_.Get(), black);
    swapChain_->Present(0, 0);
    LogInfo(Format("swapchain: %ux%u BGRA8, FLIP_DISCARD, hwnd=%p, vsync=%s, tearing-present=%s", width, height, static_cast<void*>(hwnd_),
                   vsync_.load() ? "aan" : "uit (SyncInterval 0)",
                   swapChainAllowsTearing_ ? "Present(0, DXGI_PRESENT_ALLOW_TEARING)" : "Present(0, 0)"));
    return true;
}

bool MediaEngine::Impl::ResizeSwapChain(UINT width, UINT height) {
    if (swapChain_ == nullptr) {
        return false;
    }
    width = std::max<UINT>(1, width);
    height = std::max<UINT>(1, height);
    ReleaseD2DTarget();
    rtv_.Reset();
    vp_.Reset();
    vpEnum_.Reset();
    vpInputWidth_ = vpInputHeight_ = vpOutputWidth_ = vpOutputHeight_ = 0;
    const HRESULT hr = swapChain_->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, swapChainFlags_);
    if (FAILED(hr)) {
        LogWarn(Format("swapchain ResizeBuffers(%ux%u) mislukt: %s", width, height, HrString(hr).c_str()));
        return false;
    }
    ComPtr<ID3D11Texture2D> backBuffer;
    if (FAILED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer)))) {
        return false;
    }
    if (FAILED(device_->CreateRenderTargetView(backBuffer.Get(), nullptr, &rtv_))) {
        return false;
    }
    swapWidth_ = width;
    swapHeight_ = height;
    if (frameLatencyWaitable_ != nullptr) {
        WaitForSingleObjectEx(frameLatencyWaitable_, 8, TRUE);
    }
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    context_->ClearRenderTargetView(rtv_.Get(), black);
    swapChain_->Present(0, 0);
    LogInfo(Format("swapchain geresized naar %ux%u (FLIP_DISCARD)", width, height));
    return true;
}

bool MediaEngine::Impl::EnsureVideoProcessor(UINT inputWidth, UINT inputHeight, UINT outputWidth, UINT outputHeight) {
    if (vpEnum_ != nullptr && vp_ != nullptr && vpInputWidth_ == inputWidth && vpInputHeight_ == inputHeight &&
        vpOutputWidth_ == outputWidth && vpOutputHeight_ == outputHeight) {
        return true;
    }
    vp_.Reset();
    vpEnum_.Reset();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputWidth = inputWidth;
    desc.InputHeight = inputHeight;
    desc.OutputWidth = outputWidth;
    desc.OutputHeight = outputHeight;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    HRESULT hr = videoDevice_->CreateVideoProcessorEnumerator(&desc, &vpEnum_);
    if (FAILED(hr)) {
        LogError("CreateVideoProcessorEnumerator mislukt: " + HrString(hr));
        return false;
    }
    hr = videoDevice_->CreateVideoProcessor(vpEnum_.Get(), 0, &vp_);
    if (FAILED(hr)) {
        LogError("CreateVideoProcessor mislukt: " + HrString(hr));
        return false;
    }
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputSpace = {};
    inputSpace.YCbCr_Matrix = 1;
    inputSpace.YCbCr_xvYCC = 0;
    inputSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoContext_->VideoProcessorSetStreamColorSpace(vp_.Get(), 0, &inputSpace);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outputSpace = {};
    outputSpace.RGB_Range = 0;
    outputSpace.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    videoContext_->VideoProcessorSetOutputColorSpace(vp_.Get(), &outputSpace);
    vpInputWidth_ = inputWidth;
    vpInputHeight_ = inputHeight;
    vpOutputWidth_ = outputWidth;
    vpOutputHeight_ = outputHeight;
    LogInfo(Format("video processor: input %ux%u NV12 -> output %ux%u BGRA (aspect-fit, VideoProcessorBlt)", inputWidth, inputHeight, outputWidth, outputHeight));
    return true;
}

int MediaEngine::Impl::RenderFrame(const DecodedTexture& frame, bool vsync, int64_t& renderBusyUs) {
    renderBusyUs = 0;
    if (frame.texture == nullptr || rtv_ == nullptr) {
        return -1;
    }
    D3D11_TEXTURE2D_DESC td = {};
    frame.texture->GetDesc(&td);
    if (!EnsureVideoProcessor(td.Width, td.Height, swapWidth_, swapHeight_)) {
        return -1;
    }

    // Wacht kort tot de flip-swapchain weer een framepresentatie toestaat. Zo bouwt
    // zich nooit een presentatiewachtrij op (max. 1 frame in de flip-queue).
    if (frameLatencyWaitable_ != nullptr) {
        const DWORD wait = WaitForSingleObjectEx(frameLatencyWaitable_, 4, TRUE);
        if (wait != WAIT_OBJECT_0) {
            return 0;  // uitgesteld; frame is verouderd en wordt door de renderthread verlaten
        }
    }

    const int64_t t0 = QpcUs();
    const UINT slice = td.ArraySize > 0 ? (frame.subresource % td.ArraySize) : 0;
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputViewDesc = {};
    inputViewDesc.FourCC = 0;
    inputViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputViewDesc.Texture2D.MipSlice = 0;
    inputViewDesc.Texture2D.ArraySlice = slice;
    ComPtr<ID3D11VideoProcessorInputView> inputView;
    HRESULT hr = videoDevice_->CreateVideoProcessorInputView(frame.texture.Get(), vpEnum_.Get(), &inputViewDesc, &inputView);
    if (FAILED(hr)) {
        LogError("CreateVideoProcessorInputView mislukt: " + HrString(hr));
        return -1;
    }

    ComPtr<ID3D11Texture2D> backBuffer;
    hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) {
        LogError("swapchain GetBuffer mislukt: " + HrString(hr));
        return -1;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputViewDesc = {};
    outputViewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outputViewDesc.Texture2D.MipSlice = 0;
    ComPtr<ID3D11VideoProcessorOutputView> outputView;
    hr = videoDevice_->CreateVideoProcessorOutputView(backBuffer.Get(), vpEnum_.Get(), &outputViewDesc, &outputView);
    if (FAILED(hr)) {
        LogError("CreateVideoProcessorOutputView mislukt: " + HrString(hr));
        return -1;
    }

    // Bron-rect mag nooit buiten de decodertextuur vallen (defensief tegen resolutie-mismatch).
    const int srcW = std::clamp(frame.width, 1, static_cast<int>(td.Width));
    const int srcH = std::clamp(frame.height, 1, static_cast<int>(td.Height));
    RECT srcRect = {0, 0, srcW, srcH};
    const double scale = std::min(static_cast<double>(swapWidth_) / srcW, static_cast<double>(swapHeight_) / srcH);
    const LONG dstW = std::max<LONG>(1, static_cast<LONG>(std::lround(srcW * scale)));
    const LONG dstH = std::max<LONG>(1, static_cast<LONG>(std::lround(srcH * scale)));
    RECT dstRect = {(static_cast<LONG>(swapWidth_) - dstW) / 2, (static_cast<LONG>(swapHeight_) - dstH) / 2,
                    (static_cast<LONG>(swapWidth_) - dstW) / 2 + dstW, (static_cast<LONG>(swapHeight_) - dstH) / 2 + dstH};

    videoContext_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    videoContext_->VideoProcessorSetStreamSourceRect(vp_.Get(), 0, TRUE, &srcRect);
    videoContext_->VideoProcessorSetStreamDestRect(vp_.Get(), 0, TRUE, &dstRect);
    D3D11_VIDEO_COLOR background = {};
    background.RGBA.R = 0.0f;
    background.RGBA.G = 0.0f;
    background.RGBA.B = 0.0f;
    background.RGBA.A = 1.0f;
    videoContext_->VideoProcessorSetOutputBackgroundColor(vp_.Get(), FALSE, &background);

    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    context_->ClearRenderTargetView(rtv_.Get(), black);

    D3D11_VIDEO_PROCESSOR_STREAM stream = {};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.pInputSurface = inputView.Get();
    hr = videoContext_->VideoProcessorBlt(vp_.Get(), outputView.Get(), 0, 1, &stream);
    renderBusyUs = QpcUs() - t0;
    if (FAILED(hr)) {
        LogError("VideoProcessorBlt mislukt: " + HrString(hr));
        return -1;
    }

    // SyncInterval 0 bij VSync uit. Is de swapchain met ALLOW_TEARING aangemaakt, dan
    // presenteren we met DXGI_PRESENT_ALLOW_TEARING (geen vsync-wachttijd, tearing toegestaan);
    // anders (VSync aan of geen tearing-ondersteuning) gewone Present.
    UINT presentFlags = 0;
    if (!vsync && swapChainAllowsTearing_) {
        presentFlags = DXGI_PRESENT_ALLOW_TEARING;
    }
    hr = swapChain_->Present(vsync ? 1 : 0, presentFlags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        deviceLost_ = true;
        LogError("swapchain Present: D3D11-device verloren (" + HrString(hr) + ")");
        metrics_.SetText(metrics_.lastError, L"D3D11-device verloren (" + Utf8ToWide(HrString(hr)) + L")");
        return -1;
    }
    if (FAILED(hr) && hr != DXGI_STATUS_OCCLUDED) {
        LogWarn("swapchain Present mislukt: " + HrString(hr));
        return -1;
    }
    return 1;
}

void MediaEngine::Impl::ClearVideo(const std::wstring& statusMessage) {
    {
        std::lock_guard<std::mutex> lock(clearMutex_);
        clearStatus_ = statusMessage;
    }
    clearGeneration_.fetch_add(1);
    // Beide media-threads direct wekken zodat oude frames niet meer verwerkt/gerenderd worden.
    SetEvent(queue_.NewFrameEvent());
    if (mailbox_.event != nullptr) {
        SetEvent(mailbox_.event);
    }
}

void MediaEngine::Impl::ReleaseD2DTarget() {
    statusBrush_.Reset();
    d2dTarget_.Reset();
}

void MediaEngine::Impl::RenderStatusScreen(const std::wstring& statusMessage) {
    if (swapChain_ == nullptr || rtv_ == nullptr) {
        return;
    }
    if (!d2dInitAttempted_) {
        d2dInitAttempted_ = true;
        const HRESULT d2dHr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr,
                                                reinterpret_cast<void**>(d2dFactory_.GetAddressOf()));
        HRESULT dwriteHr = E_FAIL;
        if (SUCCEEDED(d2dHr) && d2dFactory_ != nullptr) {
            dwriteHr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                           reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf()));
        }
        if (SUCCEEDED(d2dHr) && SUCCEEDED(dwriteHr) && dwriteFactory_ != nullptr) {
            const HRESULT formatHr = dwriteFactory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 26.0f,
                                                                      L"nl-nl", &statusTextFormat_);
            d2dAvailable_ = SUCCEEDED(formatHr) && statusTextFormat_ != nullptr;
            if (d2dAvailable_) {
                statusTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                statusTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                statusTextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                LogInfo("render: statusscherm (zwart met melding) via Direct2D/DirectWrite gereed");
            } else {
                LogWarn("render: statusscherm-tekst kon niet worden aangemaakt (" + HrString(formatHr) + "); zwart scherm gebruikt");
            }
        } else {
            LogWarn("render: Direct2D/DirectWrite niet beschikbaar (" + HrString(d2dHr) + "/" + HrString(dwriteHr) + "); zwart scherm gebruikt");
        }
    }

    bool drawn = false;
    if (d2dAvailable_ && d2dFactory_ != nullptr && statusTextFormat_ != nullptr) {
        if (d2dTarget_ == nullptr) {
            ComPtr<ID3D11Texture2D> backBuffer;
            ComPtr<IDXGISurface> surface;
            if (SUCCEEDED(swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer))) && backBuffer != nullptr &&
                SUCCEEDED(backBuffer.As(&surface)) && surface != nullptr) {
                D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
                props.pixelFormat = D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE);
                props.dpiX = 96.0f;
                props.dpiY = 96.0f;
                const HRESULT hr = d2dFactory_->CreateDxgiSurfaceRenderTarget(surface.Get(), &props, &d2dTarget_);
                if (SUCCEEDED(hr) && d2dTarget_ != nullptr) {
                    d2dTarget_->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.92f, 0.92f, 1.0f), &statusBrush_);
                } else {
                    LogWarn("render: CreateDxgiSurfaceRenderTarget mislukt: " + HrString(hr));
                }
            }
        }
        if (d2dTarget_ != nullptr && statusBrush_ != nullptr) {
            const std::wstring text = statusMessage.empty()
                                          ? std::wstring(L"Verbinding verbroken \u2014 opnieuw verbinden\u2026")
                                          : statusMessage;
            d2dTarget_->BeginDraw();
            d2dTarget_->SetTransform(D2D1::Matrix3x2F::Identity());
            d2dTarget_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
            const D2D1_RECT_F rect = D2D1::RectF(12.0f, 0.0f, static_cast<float>(swapWidth_) - 12.0f, static_cast<float>(swapHeight_));
            d2dTarget_->DrawText(text.c_str(), static_cast<UINT32>(text.size()), statusTextFormat_.Get(), rect, statusBrush_.Get(),
                                 D2D1_DRAW_TEXT_OPTIONS_CLIP);
            const HRESULT endHr = d2dTarget_->EndDraw();
            if (SUCCEEDED(endHr)) {
                drawn = true;
            } else {
                LogWarn("render: EndDraw statusscherm mislukt (" + HrString(endHr) + "); zwart scherm gebruikt");
                ReleaseD2DTarget();
            }
        }
    }
    if (!drawn) {
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context_->ClearRenderTargetView(rtv_.Get(), black);
    }
    if (frameLatencyWaitable_ != nullptr) {
        WaitForSingleObjectEx(frameLatencyWaitable_, 4, TRUE);
    }
    swapChain_->Present(0, 0);
}

void MediaEngine::Impl::CleanupRenderResources() {
    if (frameLatencyWaitable_ != nullptr) {
        CloseHandle(frameLatencyWaitable_);
        frameLatencyWaitable_ = nullptr;
    }
    ReleaseD2DTarget();
    vp_.Reset();
    vpEnum_.Reset();
    rtv_.Reset();
    swapChain2_.Reset();
    swapChain_.Reset();
}

void MediaEngine::Impl::CleanupSharedDevice() {
    dxgiManager_.Reset();
    videoContext_.Reset();
    videoDevice_.Reset();
    context_.Reset();
    device_.Reset();
}

// ===========================================================================
// Start/Stop en de twee media-threads
// ===========================================================================

bool MediaEngine::Impl::Start(HWND previewWindow, std::wstring& error) {
    if (running_.load()) {
        return true;
    }
    hwnd_ = previewWindow;
    running_ = true;
    deviceLost_ = false;
    initDecodeSucceeded_ = false;
    initRenderSucceeded_ = false;
    initDecodeError_.clear();
    initRenderError_.clear();
    ResetEvent(initDecodeEvent_);
    ResetEvent(initRenderEvent_);
    ResetEvent(mailbox_.event);

    // Renderthread start eerst en wacht op de decodethread (device + DXGI-manager).
    renderThread_ = std::thread(&Impl::RenderThreadMain, this);
    decodeThread_ = std::thread(&Impl::DecodeThreadMain, this);

    const DWORD wait = WaitForSingleObject(initRenderEvent_, 8000);
    const bool ok = wait == WAIT_OBJECT_0 && initRenderSucceeded_.load() && initDecodeSucceeded_.load();
    if (!ok) {
        if (!initDecodeError_.empty()) {
            error = initDecodeError_;
        } else if (!initRenderError_.empty()) {
            error = initRenderError_;
        } else {
            error = L"media-initialisatie timeout";
        }
        running_ = false;
        SetEvent(initDecodeEvent_);
        SetEvent(queue_.NewFrameEvent());
        SetEvent(mailbox_.event);
        if (renderThread_.joinable()) renderThread_.join();
        if (decodeThread_.joinable()) decodeThread_.join();
        CleanupSharedDevice();
        return false;
    }
    return true;
}

void MediaEngine::Impl::Stop() {
    running_ = false;
    if (initDecodeEvent_ != nullptr) SetEvent(initDecodeEvent_);
    SetEvent(queue_.NewFrameEvent());
    if (mailbox_.event != nullptr) SetEvent(mailbox_.event);
    if (renderThread_.joinable()) {
        renderThread_.join();
    }
    if (decodeThread_.joinable()) {
        decodeThread_.join();
    }
    CleanupSharedDevice();
}

void MediaEngine::Impl::DecodeThreadMain() {
    HANDLE mmHandle = EnableRealtimeMultimediaThread("decode-thread");
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const HRESULT mfHr = SUCCEEDED(comHr) ? MFStartup(MF_VERSION) : comHr;
    std::wstring error;
    bool ok = SUCCEEDED(comHr) && SUCCEEDED(mfHr);
    if (FAILED(comHr)) {
        error = L"CoInitializeEx(MTA) mislukt (" + Utf8ToWide(HrString(comHr)) + L")";
    } else if (FAILED(mfHr)) {
        error = L"MFStartup mislukt (" + Utf8ToWide(HrString(mfHr)) + L")";
    }
    if (ok) {
        ok = CreateDevice(error);
    }
    if (ok) {
        decoder_ = std::make_unique<DecoderPipeline>(*this);
    }
    initDecodeSucceeded_ = ok;
    if (!ok) {
        initDecodeError_ = error;
        LogError("decode-thread initialisatie mislukt: " + WideToUtf8(error));
        metrics_.SetText(metrics_.lastError, error);
        SetEvent(initDecodeEvent_);
        if (SUCCEEDED(mfHr)) MFShutdown();
        if (SUCCEEDED(comHr)) CoUninitialize();
        DisableRealtimeMultimediaThread(mmHandle, "decode-thread");
        return;
    }
    SetEvent(initDecodeEvent_);
    LogInfo("decode-thread gestart: D3D11-device, DXGI-device-manager en decoderpipeline gereed");

    int64_t lastStatsUs = QpcUs();
    uint64_t decodedAtStats = metrics_.framesDecoded.load();
    uint64_t busyIntervalUs = 0;
    int64_t pendingWorkUs = 0;
    double emaDecodeMs = 0.0;
    double emaQueueMs = 0.0;
    bool decodeEmaInit = false;
    bool queueEmaInit = false;
    int64_t lastProgressUs = QpcUs();
    uint64_t logThrottle = 0;
    bool havePending = false;
    DecodedFrame pendingFrame;
    uint64_t lastClearGen = clearGeneration_.load();

    while (running_.load() && !deviceLost_.load()) {
        bool didWork = false;
        const uint64_t genNow = clearGeneration_.load();
        if (genNow != lastClearGen) {
            // Nieuwe wis-opdracht (disconnect/time-out/stopped): decoder en alle buffers direct
            // leegmaken; frames uit de oude generatie mogen niet meer gerenderd worden.
            lastClearGen = genNow;
            if (decoder_ != nullptr) {
                decoder_->Reset();
            }
            queue_.Clear();
            mailbox_.Clear();
            pendingWorkUs = 0;
            havePending = false;
            lastProgressUs = QpcUs();
            LogInfo("decode-thread: clear-opdracht ontvangen; decoder, wachtrij en framebuffers gereset");
            didWork = true;
        }
        const uint64_t genAtLoop = genNow;

        // 1) Volgend access unit uit de begrensde wachtrij (max. 2 frames).
        if (!havePending) {
            DecodedFrame f;
            if (queue_.TryPop(f)) {
                pendingFrame = std::move(f);
                havePending = true;
                const double waitMs = static_cast<double>(QpcUs() - pendingFrame.receivedQpcUs) / 1000.0;
                emaQueueMs = queueEmaInit ? (emaQueueMs * 0.9 + waitMs * 0.1) : waitMs;
                queueEmaInit = true;
                metrics_.queueLatencyMs = std::max(0.0, emaQueueMs);
                didWork = true;
            }
        }

        // 2) Input naar de decoder (max. 2 frames in flight).
        if (havePending && decoder_ != nullptr && decoder_->HasInputCapacity()) {
            if (pendingFrame.decoderResetRequired) {
                // Eerste keyframe na packetverlies/reorder-gat: decoder eerst flushen/resetten
                // zodat corrupte referentieframes niet doorwerken; daarna direct verder met IDR.
                decoder_->Reset();
                pendingFrame.decoderResetRequired = false;
                LogInfo("decode: keyframe na packetverlies; decoder geflusht/gereset, wacht op schone IDR en hervat direct");
            }
            int64_t busy = 0;
            const auto status = decoder_->Submit(pendingFrame, busy);
            pendingWorkUs += busy;
            busyIntervalUs += static_cast<uint64_t>(std::max<int64_t>(0, busy));
            if (status == DecoderPipeline::SubmitStatus::Accepted) {
                havePending = false;
                lastProgressUs = QpcUs();
                didWork = true;
            } else if (status == DecoderPipeline::SubmitStatus::NotAccepting) {
                // Laat pending staan; eerst outputs leeghalen.
            } else if (status == DecoderPipeline::SubmitStatus::NeedKeyframe) {
                havePending = false;
                metrics_.framesDropped.fetch_add(1);
                rtp_.RequestKeyframe();
                if (logThrottle++ < 10 || (logThrottle % 240) == 0) {
                    LogDebug("decode: frame overgeslagen (wacht op keyframe/parameterts); keyframe aangevraagd");
                }
                didWork = true;
            } else {
                havePending = false;
                metrics_.framesDropped.fetch_add(1);
                metrics_.decodeErrors.fetch_add(1);
                rtp_.RequestKeyframe();
                didWork = true;
            }
        }

        // 3) Alle beschikbare decoder-outputs direct drainen en in de "laatste frame"-
        //    mailbox publiceren. Een ouder, nog niet gepresenteerd frame valt daarbij af.
        if (decoder_ != nullptr && decoder_->InFlight() > 0) {
            std::vector<DecodedTexture> outputs;
            int64_t busy = 0;
            decoder_->DrainOutputs(outputs, busy);
            pendingWorkUs += busy;
            busyIntervalUs += static_cast<uint64_t>(std::max<int64_t>(0, busy));
            if (!outputs.empty()) {
                if (pendingWorkUs > 0) {
                    const double sampleMs = static_cast<double>(pendingWorkUs) / static_cast<double>(outputs.size()) / 1000.0;
                    emaDecodeMs = decodeEmaInit ? (emaDecodeMs * 0.9 + sampleMs * 0.1) : sampleMs;
                    decodeEmaInit = true;
                    metrics_.decodeMs = emaDecodeMs;
                    pendingWorkUs = 0;
                }
                for (auto& out : outputs) {
                    metrics_.framesDecoded.fetch_add(1);
                    out.generation = genAtLoop;
                    mailbox_.Publish(std::move(out));
                }
                lastProgressUs = QpcUs();
                didWork = true;
            }
        }

        // 4) Stall-detectie (bijv. host stopt midden in een GOP): decoder resetten en
        //    direct een nieuw keyframe aanvragen.
        const int64_t nowUs = QpcUs();
        if (decoder_ != nullptr && decoder_->InFlight() > 0 && nowUs - lastProgressUs > 600000) {
            LogWarn(Format("decode: decoderstall gedetecteerd (%d frame(s) in flight zonder output); decoder reset + keyframe aanvragen", decoder_->InFlight()));
            decoder_->Reset();
            pendingWorkUs = 0;
            if (havePending) {
                metrics_.framesDropped.fetch_add(1);
                havePending = false;
            }
            rtp_.RequestKeyframe();
            lastProgressUs = nowUs;
            didWork = true;
        }

        // 5) Decode-statistieken, één keer per seconde (echt gemeten).
        if (nowUs - lastStatsUs >= 1000000) {
            const double elapsedUs = static_cast<double>(nowUs - lastStatsUs);
            const double seconds = elapsedUs / 1000000.0;
            const uint64_t decodedNow = metrics_.framesDecoded.load();
            const double decodedFps = seconds > 0.0 ? static_cast<double>(decodedNow - decodedAtStats) / seconds : 0.0;
            const double load = elapsedUs > 0.0 ? std::min(100.0, (static_cast<double>(busyIntervalUs) * 100.0) / elapsedUs) : 0.0;
            metrics_.decodedFps = decodedFps;
            metrics_.decoderLoadPercent = load;
            if (decodedNow > decodedAtStats) {
                metrics_.decodeActiveSeconds = metrics_.decodeActiveSeconds.load() + seconds;
                double peak = metrics_.decodedFpsPeak.load();
                while (decodedFps > peak && !metrics_.decodedFpsPeak.compare_exchange_weak(peak, decodedFps)) {
                }
            }
            decodedAtStats = decodedNow;
            LogInfo(Format("decode-thread: rx=%llu decoded=%llu decode_fps=%.1f dropped=%llu (corrupt=%llu, queue/stale=%llu, decodeErr=%llu) loss=%.2f%% jitter=%.2fms decode=%.2fms queue=%.1fms load=%.1f%% mode=%s",
                           static_cast<unsigned long long>(metrics_.framesReceived.load()),
                           static_cast<unsigned long long>(decodedNow), decodedFps,
                           static_cast<unsigned long long>(metrics_.TotalDropped()),
                           static_cast<unsigned long long>(metrics_.corruptFramesDropped.load()),
                           static_cast<unsigned long long>(metrics_.framesDropped.load()),
                           static_cast<unsigned long long>(metrics_.decodeErrors.load()),
                           metrics_.lossPercent.load(), metrics_.jitterMs.load(), emaDecodeMs, emaQueueMs, load,
                           WideToUtf8(metrics_.GetText(metrics_.decoderMode)).c_str()));
            busyIntervalUs = 0;
            lastStatsUs = nowUs;
        }

        if (!didWork) {
            const DWORD waitMs = (havePending || (decoder_ != nullptr && decoder_->InFlight() > 0)) ? 1 : 4;
            WaitForSingleObject(queue_.NewFrameEvent(), waitMs);
        }
    }

    if (decoder_ != nullptr) {
        decoder_->Reset();
        decoder_.reset();
    }
    mailbox_.Clear();
    if (SUCCEEDED(mfHr)) {
        MFShutdown();
    }
    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }
    DisableRealtimeMultimediaThread(mmHandle, "decode-thread");
    LogInfo("decode-thread gestopt");
}

void MediaEngine::Impl::RenderThreadMain() {
    HANDLE mmHandle = EnableRealtimeMultimediaThread("render-thread");
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // Wacht tot de decodethread het D3D11-device en de DXGI-device-manager heeft aangemaakt.
    bool ready = false;
    if (WaitForSingleObject(initDecodeEvent_, 8000) == WAIT_OBJECT_0 && initDecodeSucceeded_.load()) {
        std::wstring error;
        ready = CreateSwapChain(error);
        if (!ready) {
            initRenderError_ = error;
            LogError("render-thread initialisatie mislukt: " + WideToUtf8(error));
            metrics_.SetText(metrics_.lastError, error);
        }
    } else if (initDecodeError_.empty()) {
        initRenderError_ = L"decoder/D3D11-device niet op tijd gereed";
    } else {
        initRenderError_ = initDecodeError_;
    }
    initRenderSucceeded_ = ready;
    SetEvent(initRenderEvent_);

    if (ready) {
        LogInfo("render-thread gestart: flip-model swapchain (FLIP_DISCARD, max. 1 frame latency) en video processor gereed");
    }

    int64_t lastStatsUs = QpcUs();
    int64_t lastResizeAttemptUs = 0;
    int64_t lastRenderErrorLogUs = 0;
    uint64_t renderedAtStats = metrics_.framesRendered.load();
    double emaRenderMs = 0.0;
    double emaInputToPhotonMs = 0.0;
    bool renderEmaInit = false;
    bool inputToPhotonEmaInit = false;
    bool haveTaken = false;
    DecodedTexture taken;
    uint64_t takenSequence = 0;
    uint64_t lastClearGen = clearGeneration_.load();

    while (ready && running_.load() && !deviceLost_.load()) {
        bool gotFrame = false;

        // 0) Wijzigt de gebruiker VSync tijdens het draaien, maak de flip-swapchain dan
        //    opnieuw aan zodat ALLOW_TEARING alleen bij VSync=uit wordt gezet (of weg blijft).
        if (tearingSupported_ && swapChain_ != nullptr && swapChainAllowsTearing_ != (!vsync_.load())) {
            LogInfo(Format("VSync gewijzigd naar %s; swapchain opnieuw aanmaken (%s tearing)",
                           vsync_.load() ? "aan" : "uit", vsync_.load() ? "zonder" : "met"));
            CleanupRenderResources();
            std::wstring recreateError;
            if (!CreateSwapChain(recreateError)) {
                LogError("swapchain opnieuw aanmaken na VSync-wijziging mislukt: " + WideToUtf8(recreateError));
                ready = false;
                initRenderSucceeded_ = false;
                break;
            }
        }

        // Wis-opdracht (disconnect/time-out/stopped): trek het laatste frame onmiddellijk
        // weg, gooi oudere frames weg en toon een zwart scherm met statusmelding.
        const uint64_t clearGenNow = clearGeneration_.load();
        if (clearGenNow != lastClearGen) {
            lastClearGen = clearGenNow;
            std::wstring statusMessage;
            {
                std::lock_guard<std::mutex> lock(clearMutex_);
                statusMessage = clearStatus_;
            }
            mailbox_.Clear();
            if (haveTaken) {
                if (taken.slot) taken.slot->inUse = false;
                taken = DecodedTexture{};
                haveTaken = false;
            }
            RenderStatusScreen(statusMessage);
            LogInfo("render-thread: videovenster gewist; statusscherm getoond: " + WideToUtf8(statusMessage));
        }

        // 1) Volg de clientgrootte (windowed <-> borderless fullscreen) en resize de swapchain.
        RECT rc = {};
        if (GetClientRect(hwnd_, &rc)) {
            const UINT clientW = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
            const UINT clientH = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));
            if ((clientW != swapWidth_ || clientH != swapHeight_) && QpcUs() - lastResizeAttemptUs >= 100000) {
                lastResizeAttemptUs = QpcUs();
                ResizeSwapChain(clientW, clientH);
            }
        }

        // 2) Wacht op een nieuw gedecodeerd frame (of stop/resize-poll).
        const DWORD wait = WaitForSingleObject(mailbox_.event, 4);
        if (wait == WAIT_OBJECT_0) {
            // Neem altijd het meest recente frame; nieuwere frames in de mailbox
            // verdringen een zojuist gepakt maar nog niet gerenderd ouder frame.
            DecodedTexture candidate;
            uint64_t candidateSequence = 0;
            while (mailbox_.Take(candidate, candidateSequence)) {
                if (candidate.generation != clearGeneration_.load()) {
                    // Frame uit een oude generatie (van vóór een wis-opdracht): nooit renderen.
                    if (candidate.slot) candidate.slot->inUse = false;
                    continue;
                }
                if (haveTaken) {
                    if (taken.slot) taken.slot->inUse = false;
                    metrics_.decodedSuperseded.fetch_add(1);
                    metrics_.framesDropped.fetch_add(1);
                }
                taken = std::move(candidate);
                takenSequence = candidateSequence;
                haveTaken = true;
                (void)takenSequence;
            }
        }
        if (haveTaken) {
            int64_t renderUs = 0;
            const int result = RenderFrame(taken, vsync_.load(), renderUs);
            const int64_t presentDoneUs = QpcUs();
            if (result == 1) {
                metrics_.framesRendered.fetch_add(1);
                if (renderUs > 0) {
                    const double sampleMs = static_cast<double>(renderUs) / 1000.0;
                    emaRenderMs = renderEmaInit ? (emaRenderMs * 0.9 + sampleMs * 0.1) : sampleMs;
                    renderEmaInit = true;
                    metrics_.renderMs = emaRenderMs;
                }
                if (taken.receivedQpcUs > 0) {
                    const double i2pMs = std::max(0.0, static_cast<double>(presentDoneUs - taken.receivedQpcUs) / 1000.0);
                    emaInputToPhotonMs = inputToPhotonEmaInit ? (emaInputToPhotonMs * 0.9 + i2pMs * 0.1) : i2pMs;
                    inputToPhotonEmaInit = true;
                    metrics_.inputToPhotonMs = emaInputToPhotonMs;
                }
                gotFrame = true;
            } else if (result == 0) {
                // Geen frame-latency-slot vrij binnen 4 ms: verouderd frame laten vallen.
                metrics_.framesDropped.fetch_add(1);
            } else {
                const int64_t now = QpcUs();
                if (now - lastRenderErrorLogUs > 2000000) {
                    lastRenderErrorLogUs = now;
                    LogWarn("render: frame kon niet worden gerenderd; frame valt af");
                }
                metrics_.framesDropped.fetch_add(1);
            }
            if (taken.slot) {
                taken.slot->inUse = false;
            }
            taken = DecodedTexture{};
            haveTaken = false;
        }

        // 3) Render-statistieken, één keer per seconde.
        const int64_t nowUs = QpcUs();
        if (nowUs - lastStatsUs >= 1000000) {
            const double elapsedUs = static_cast<double>(nowUs - lastStatsUs);
            const double seconds = elapsedUs / 1000000.0;
            const uint64_t renderedNow = metrics_.framesRendered.load();
            const double renderedFps = seconds > 0.0 ? static_cast<double>(renderedNow - renderedAtStats) / seconds : 0.0;
            metrics_.renderedFps = renderedFps;
            if (renderedNow > renderedAtStats) {
                double peak = metrics_.renderedFpsPeak.load();
                while (renderedFps > peak && !metrics_.renderedFpsPeak.compare_exchange_weak(peak, renderedFps)) {
                }
            }
            renderedAtStats = renderedNow;
            LogInfo(Format("render-thread: rendered=%llu render_fps=%.1f render=%.2fms input-to-photon=%.2fms (geschat, vsync=%s) flip=FLIP_DISCARD",
                           static_cast<unsigned long long>(renderedNow), renderedFps, emaRenderMs, emaInputToPhotonMs,
                           vsync_.load() ? "aan" : "uit"));
            lastStatsUs = nowUs;
        }
        (void)gotFrame;
    }

    mailbox_.Clear();
    CleanupRenderResources();
    DisableRealtimeMultimediaThread(mmHandle, "render-thread");
    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }
    LogInfo("render-thread gestopt");
}

// ===========================================================================
// MediaEngine facade
// ===========================================================================

MediaEngine::MediaEngine(Metrics& metrics, FrameQueue& queue, RtpSession& rtp)
    : impl_(std::make_unique<Impl>(metrics, queue, rtp)) {}

MediaEngine::~MediaEngine() {
    impl_->Stop();
}

bool MediaEngine::Start(HWND previewWindow, std::wstring& error) {
    return impl_->Start(previewWindow, error);
}

void MediaEngine::Stop() {
    impl_->Stop();
}

bool MediaEngine::IsRunning() const {
    return impl_->IsRunning();
}

void MediaEngine::SetVSync(bool enabled) {
    impl_->SetVSync(enabled);
}

bool MediaEngine::VSync() const {
    return impl_->VSync();
}

void MediaEngine::ClearVideo(const std::wstring& statusMessage) {
    impl_->ClearVideo(statusMessage);
}

}  // namespace fd
