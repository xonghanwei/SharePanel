#include "D3D11Renderer.h"

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <thread>
#include <vector>

#include "syncplayer/log/Log.h"

namespace syncplayer::player::render {
namespace {

constexpr std::size_t kMaxInFlight = 3;
constexpr int kFlushTimeoutMs = 200;
constexpr std::size_t kUploadSlotCount = kMaxInFlight + 1;

template <typename T>
class ComPtr
{
public:
    ComPtr() = default;
    explicit ComPtr(T* pointer) : pointer_(pointer) {}
    ComPtr(const ComPtr& other) : pointer_(other.pointer_)
    {
        if (pointer_ != nullptr) {
            pointer_->AddRef();
        }
    }
    ComPtr& operator=(const ComPtr& other)
    {
        if (this != &other) {
            reset();
            pointer_ = other.pointer_;
            if (pointer_ != nullptr) {
                pointer_->AddRef();
            }
        }
        return *this;
    }
    ComPtr(ComPtr&& other) noexcept : pointer_(other.pointer_) { other.pointer_ = nullptr; }
    ComPtr& operator=(ComPtr&& other) noexcept
    {
        if (this != &other) {
            reset();
            pointer_ = other.pointer_;
            other.pointer_ = nullptr;
        }
        return *this;
    }
    ~ComPtr() { reset(); }

    void reset()
    {
        if (pointer_ != nullptr) {
            pointer_->Release();
            pointer_ = nullptr;
        }
    }
    T* get() const { return pointer_; }
    T** put()
    {
        reset();
        return &pointer_;
    }
    T* operator->() const { return pointer_; }
    explicit operator bool() const { return pointer_ != nullptr; }

private:
    T* pointer_ = nullptr;
};

bool isSupportedFormat(DXGI_FORMAT format)
{
    return format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010 ||
           format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM;
}

DXGI_FORMAT formatOf(PixelFormat format)
{
    switch (format) {
    case PixelFormat::NV12:
        return DXGI_FORMAT_NV12;
    case PixelFormat::P010:
        return DXGI_FORMAT_P010;
    case PixelFormat::RGBA8:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case PixelFormat::BGRA8:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// 等比缩放并在输出内居中（黑边由 ClearRenderTargetView 提供）。
D3D11_RECT fitRect(int outputWidth, int outputHeight, int inputWidth, int inputHeight)
{
    D3D11_RECT rect = {0, 0, outputWidth, outputHeight};
    if (outputWidth <= 0 || outputHeight <= 0 || inputWidth <= 0 || inputHeight <= 0) {
        return rect;
    }
    const double scale = std::min(double(outputWidth) / double(inputWidth),
                                  double(outputHeight) / double(inputHeight));
    const int width = std::max(1, int(inputWidth * scale));
    const int height = std::max(1, int(inputHeight * scale));
    rect.left = (outputWidth - width) / 2;
    rect.top = (outputHeight - height) / 2;
    rect.right = rect.left + width;
    rect.bottom = rect.top + height;
    return rect;
}

} // namespace

struct D3D11Renderer::Impl {
    struct InFlight {
        ComPtr<ID3D11Query> query;
        std::function<void(void*)> release;
        void* surface = nullptr;

        void releaseSurfaceOnce()
        {
            if (release) {
                release(surface);
                release = nullptr;
                surface = nullptr;
            }
        }
    };

    struct UploadSlot {
        ComPtr<ID3D11Texture2D> texture;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT width = 0;
        UINT height = 0;
    };

    HWND hwnd = nullptr;
    UINT width = 0;
    UINT height = 0;
    bool configured = false;
    bool deviceLost = false;

    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain1> swapChain;
    ComPtr<ID3D11RenderTargetView> renderTargetView;

    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoProcessorEnumerator> videoEnumerator;
    ComPtr<ID3D11VideoProcessor> videoProcessor;
    ComPtr<ID3D11VideoProcessorOutputView> outputView;
    DXGI_FORMAT processorFormat = DXGI_FORMAT_UNKNOWN;
    UINT processorInputWidth = 0;
    UINT processorInputHeight = 0;

    std::vector<UploadSlot> uploadSlots;
    std::size_t uploadCursor = 0;

    std::deque<InFlight> inFlight;

    // 轮播切换保留末帧：保存最近一帧的上传纹理与呈现参数，hold 期间重绘它。
    // CPU 帧来自本渲染器自持的 uploadSlots，换素材前内容不会被覆盖。
    ComPtr<ID3D11Texture2D> lastTexture;
    DXGI_FORMAT lastFormat = DXGI_FORMAT_UNKNOWN;
    FrameDescriptor lastFrame;
    bool lastFrameValid = false;
    bool hold = false;

    void releaseAllInFlight()
    {
        while (!inFlight.empty()) {
            inFlight.front().releaseSurfaceOnce();
            inFlight.pop_front();
        }
    }

    void pollInFlight()
    {
        while (!inFlight.empty()) {
            InFlight& entry = inFlight.front();
            if (!entry.query) {
                entry.releaseSurfaceOnce();
                inFlight.pop_front();
                continue;
            }
            const HRESULT hr = context->GetData(entry.query.get(), nullptr, 0,
                                                D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr != S_OK) {
                break;
            }
            entry.releaseSurfaceOnce();
            inFlight.pop_front();
        }
    }

    bool createDevice()
    {
        if (device) {
            return true;
        }
        static const D3D_FEATURE_LEVEL levels[] = {
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_1,
            D3D_FEATURE_LEVEL_10_0,
        };
        D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_10_0;
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                                       UINT(sizeof(levels) / sizeof(levels[0])),
                                       D3D11_SDK_VERSION, device.put(), &obtained, context.put());
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels,
                                   UINT(sizeof(levels) / sizeof(levels[0])),
                                   D3D11_SDK_VERSION, device.put(), &obtained, context.put());
        }
        if (FAILED(hr) || !device || !context) {
            device.reset();
            context.reset();
            return false;
        }
        if (FAILED(device->QueryInterface(__uuidof(ID3D11VideoDevice),
                                          reinterpret_cast<void**>(videoDevice.put())))) {
            videoDevice.reset();
            return false;
        }
        if (FAILED(context->QueryInterface(__uuidof(ID3D11VideoContext),
                                           reinterpret_cast<void**>(videoContext.put())))) {
            videoContext.reset();
            return false;
        }
        return true;
    }

    void destroySwapChain()
    {
        outputView.reset();
        renderTargetView.reset();
        swapChain.reset();
        processorFormat = DXGI_FORMAT_UNKNOWN;
        processorInputWidth = 0;
        processorInputHeight = 0;
    }

    bool createRenderTargetView()
    {
        ComPtr<ID3D11Texture2D> backBuffer;
        if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                        reinterpret_cast<void**>(backBuffer.put())))) {
            return false;
        }
        return SUCCEEDED(device->CreateRenderTargetView(backBuffer.get(), nullptr,
                                                        renderTargetView.put()));
    }

    bool createSwapChain()
    {
        ComPtr<IDXGIDevice> dxgiDevice;
        if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice),
                                          reinterpret_cast<void**>(dxgiDevice.put())))) {
            return false;
        }
        ComPtr<IDXGIAdapter> adapter;
        if (FAILED(dxgiDevice->GetAdapter(adapter.put()))) {
            return false;
        }
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(adapter->GetParent(__uuidof(IDXGIFactory2),
                                      reinterpret_cast<void**>(factory.put())))) {
            return false;
        }

        DXGI_SWAP_CHAIN_DESC1 desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

        HRESULT hr = factory->CreateSwapChainForHwnd(device.get(), hwnd, &desc, nullptr, nullptr,
                                                     swapChain.put());
        if (FAILED(hr)) {
            // 老系统不支持 FLIP_DISCARD 时退到 FLIP_SEQUENTIAL / DISCARD。
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            hr = factory->CreateSwapChainForHwnd(device.get(), hwnd, &desc, nullptr, nullptr,
                                                 swapChain.put());
        }
        if (FAILED(hr)) {
            desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            desc.BufferCount = 1;
            hr = factory->CreateSwapChainForHwnd(device.get(), hwnd, &desc, nullptr, nullptr,
                                                 swapChain.put());
        }
        if (FAILED(hr) || !swapChain) {
            swapChain.reset();
            return false;
        }
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        return createRenderTargetView();
    }

    bool ensureProcessor(DXGI_FORMAT inputFormat, UINT inputWidth, UINT inputHeight)
    {
        if (videoProcessor && processorFormat == inputFormat &&
            processorInputWidth == inputWidth && processorInputHeight == inputHeight &&
            outputView) {
            return true;
        }
        outputView.reset();
        videoProcessor.reset();
        videoEnumerator.reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content = {};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate.Numerator = 30;
        content.InputFrameRate.Denominator = 1;
        content.OutputFrameRate.Numerator = 30;
        content.OutputFrameRate.Denominator = 1;
        content.InputWidth = inputWidth;
        content.InputHeight = inputHeight;
        content.OutputWidth = width;
        content.OutputHeight = height;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        if (FAILED(videoDevice->CreateVideoProcessorEnumerator(&content,
                                                               videoEnumerator.put()))) {
            return false;
        }
        if (FAILED(videoDevice->CreateVideoProcessor(videoEnumerator.get(), 0,
                                                     videoProcessor.put()))) {
            return false;
        }
        videoContext->VideoProcessorSetStreamFrameFormat(videoProcessor.get(), 0,
                                                         D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        videoContext->VideoProcessorSetStreamAutoProcessingMode(videoProcessor.get(), 0, FALSE);
        videoContext->VideoProcessorSetOutputTargetRect(videoProcessor.get(), FALSE, nullptr);

        ComPtr<ID3D11Texture2D> backBuffer;
        if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D),
                                        reinterpret_cast<void**>(backBuffer.put())))) {
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc = {};
        outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        outputDesc.Texture2D.MipSlice = 0;
        if (FAILED(videoDevice->CreateVideoProcessorOutputView(
                backBuffer.get(), videoEnumerator.get(), &outputDesc, outputView.put()))) {
            return false;
        }

        processorFormat = inputFormat;
        processorInputWidth = inputWidth;
        processorInputHeight = inputHeight;
        return true;
    }

    UploadSlot* acquireUploadSlot(DXGI_FORMAT format, UINT textureWidth, UINT textureHeight)
    {
        if (uploadSlots.empty()) {
            uploadSlots.resize(kUploadSlotCount);
        }
        UploadSlot& slot = uploadSlots[uploadCursor];
        uploadCursor = (uploadCursor + 1) % uploadSlots.size();
        if (slot.texture && slot.format == format && slot.width == textureWidth &&
            slot.height == textureHeight) {
            return &slot;
        }

        slot.texture.reset();
        slot.format = DXGI_FORMAT_UNKNOWN;
        slot.width = textureWidth;
        slot.height = textureHeight;

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = textureWidth;
        desc.Height = textureHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        if (format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010) {
            desc.BindFlags = D3D11_BIND_DECODER;
        } else {
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        }
        if (FAILED(device->CreateTexture2D(&desc, nullptr, slot.texture.put())) || !slot.texture) {
            return nullptr;
        }
        slot.format = format;
        return &slot;
    }

    // 把 CPU 帧写入上传纹理；返回 false 表示格式/参数不受支持。
    bool uploadCpuFrame(const FrameDescriptor& frame, DXGI_FORMAT format,
                        ID3D11Texture2D** outTexture)
    {
        UploadSlot* slot = acquireUploadSlot(format, UINT(frame.width), UINT(frame.height));
        if (slot == nullptr) {
            return false;
        }
        if (format == DXGI_FORMAT_NV12) {
            if (frame.data[1] == nullptr) {
                return false;
            }
            const D3D11_BOX yBox = {0, 0, 0, UINT(frame.width), UINT(frame.height), 1};
            context->UpdateSubresource(slot->texture.get(), 0, &yBox, frame.data[0],
                                       UINT(frame.stride[0]), 0);
            const D3D11_BOX uvBox = {0, 0, 0, UINT(frame.width), UINT(frame.height / 2), 1};
            context->UpdateSubresource(slot->texture.get(), 1, &uvBox, frame.data[1],
                                       UINT(frame.stride[1]), 0);
        } else {
            const D3D11_BOX box = {0, 0, 0, UINT(frame.width), UINT(frame.height), 1};
            context->UpdateSubresource(slot->texture.get(), 0, &box, frame.data[0],
                                       UINT(frame.stride[0]), 0);
        }
        *outTexture = slot->texture.get();
        return true;
    }

    PresentResult blit(ID3D11Texture2D* texture, DXGI_FORMAT format,
                       const FrameDescriptor& frame)
    {
        if (!ensureProcessor(format, UINT(frame.width), UINT(frame.height))) {
            return PresentResult::Failed;
        }
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc = {};
        inputDesc.FourCC = 0;
        inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inputDesc.Texture2D.MipSlice = 0;
        inputDesc.Texture2D.ArraySlice = 0;
        ComPtr<ID3D11VideoProcessorInputView> inputView;
        if (FAILED(videoDevice->CreateVideoProcessorInputView(
                texture, videoEnumerator.get(), &inputDesc, inputView.put()))) {
            return PresentResult::Unsupported;
        }

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE colorSpace = {};
        colorSpace.Usage = 0;
        colorSpace.RGB_Range = 0;
        colorSpace.YCbCr_Matrix = frame.colorMatrix == ColorMatrix::BT601 ? 0 : 1;
        colorSpace.YCbCr_xvYCC = 0;
        colorSpace.Nominal_Range =
            frame.fullRange ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                            : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext->VideoProcessorSetStreamColorSpace(videoProcessor.get(), 0, &colorSpace);

        const D3D11_RECT destination =
            fitRect(int(width), int(height), frame.width, frame.height);
        videoContext->VideoProcessorSetStreamDestRect(videoProcessor.get(), 0, TRUE,
                                                      &destination);

        const FLOAT black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        context->ClearRenderTargetView(renderTargetView.get(), black);

        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = inputView.get();
        const HRESULT hr = videoContext->VideoProcessorBlt(videoProcessor.get(), outputView.get(),
                                                           0, 1, &stream);
        if (FAILED(hr)) {
            return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET
                ? PresentResult::Failed
                : PresentResult::Unsupported;
        }
        const HRESULT presentHr = swapChain->Present(0, 0);
        if (presentHr == DXGI_ERROR_DEVICE_REMOVED || presentHr == DXGI_ERROR_DEVICE_RESET) {
            return PresentResult::Failed;
        }
        return PresentResult::Presented;
    }

    // 重新呈现最近一帧：hold 期间替代清黑，解锁前画面保持冻结。
    bool redrawLast()
    {
        if (!configured || !lastFrameValid || !lastTexture || !renderTargetView) {
            return false;
        }
        return blit(lastTexture.get(), lastFormat, lastFrame) ==
            PresentResult::Presented;
    }

    void submitFence(std::function<void(void*)> release, void* surface)
    {        D3D11_QUERY_DESC queryDesc = {};
        queryDesc.Query = D3D11_QUERY_EVENT;
        queryDesc.MiscFlags = 0;
        InFlight entry;
        entry.release = std::move(release);
        entry.surface = surface;
        if (FAILED(device->CreateQuery(&queryDesc, entry.query.put()))) {
            entry.releaseSurfaceOnce();
            return;
        }
        context->End(entry.query.get());
        inFlight.push_back(std::move(entry));
    }
};

D3D11Renderer::D3D11Renderer() : impl_(new Impl) {}

D3D11Renderer::~D3D11Renderer()
{
    if (impl_) {
        // 析构前等在途归零，超时强制释放（第59章 §8.4）。
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kFlushTimeoutMs);
        while (!impl_->inFlight.empty() && std::chrono::steady_clock::now() < deadline) {
            impl_->pollInFlight();
        }
        impl_->releaseAllInFlight();
        impl_->destroySwapChain();
        impl_->videoProcessor.reset();
        impl_->videoEnumerator.reset();
        impl_->videoContext.reset();
        impl_->videoDevice.reset();
        impl_->context.reset();
        impl_->device.reset();
    }
}

bool D3D11Renderer::configure(const PresenterConfig& config)
{
    Impl& state = *impl_;
    if (config.targetHandle == nullptr || config.width <= 0 || config.height <= 0) {
        state.configured = false;
        return false;
    }
    if (!state.createDevice()) {
        SP_LOG_WARN(QStringLiteral("Render"),
                    QStringLiteral("D3D11 设备或视频处理接口不可用，无法启用 D3D11 呈现"));
        state.configured = false;
        return false;
    }

    const HWND hwnd = static_cast<HWND>(config.targetHandle);
    const UINT width = UINT(config.width);
    const UINT height = UINT(config.height);
    if (!state.swapChain || state.hwnd != hwnd) {
        state.releaseAllInFlight();
        state.destroySwapChain();
        state.hwnd = hwnd;
        state.width = width;
        state.height = height;
        if (!state.createSwapChain()) {
            SP_LOG_WARN(QStringLiteral("Render"), QStringLiteral("D3D11 交换链创建失败"));
            state.destroySwapChain();
            state.configured = false;
            return false;
        }
    } else if (state.width != width || state.height != height) {
        state.releaseAllInFlight();
        state.outputView.reset();
        state.renderTargetView.reset();
        if (FAILED(state.swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) {
            state.destroySwapChain();
            state.width = width;
            state.height = height;
            if (!state.createSwapChain()) {
                state.configured = false;
                return false;
            }
        } else {
            state.width = width;
            state.height = height;
            if (!state.createRenderTargetView()) {
                state.configured = false;
                return false;
            }
        }
        state.processorFormat = DXGI_FORMAT_UNKNOWN;
    }

    state.deviceLost = false;
    state.configured = true;
    return true;
}

PresentResult D3D11Renderer::present(const FrameDescriptor& frame)
{
    Impl& state = *impl_;
    if (!state.configured || state.deviceLost) {
        return PresentResult::Failed;
    }
    if (state.device->GetDeviceRemovedReason() != S_OK) {
        state.deviceLost = true;
        state.configured = false;
        state.releaseAllInFlight();
        SP_LOG_ERROR(QStringLiteral("Render"),
                     QStringLiteral("D3D11 设备丢失，停止呈现并交由上层回退"));
        return PresentResult::Failed;
    }
    state.pollInFlight();
    if (state.inFlight.size() >= kMaxInFlight) {
        // 在途满：丢最旧，绝不阻塞解码/呈现线程（第59章 §11.2）。
        Impl::InFlight& oldest = state.inFlight.front();
        oldest.releaseSurfaceOnce();
        state.inFlight.pop_front();
    }

    auto releaseOnce = [&frame] {
        if (frame.releaseSurface) {
            frame.releaseSurface(frame.nativeSurface);
        }
    };

    if (frame.surfaceType == SurfaceType::D3D11Texture2D) {
        auto* texture = static_cast<ID3D11Texture2D*>(frame.nativeSurface);
        if (texture == nullptr) {
            releaseOnce();
            return PresentResult::Unsupported;
        }
        D3D11_TEXTURE2D_DESC textureDesc = {};
        texture->GetDesc(&textureDesc);
        if (!isSupportedFormat(textureDesc.Format)) {
            releaseOnce();
            return PresentResult::Unsupported;
        }
        const PresentResult result = state.blit(texture, textureDesc.Format, frame);
        if (result == PresentResult::Presented) {
            // 保存最近一帧（AddRef）：hold 期间用它重绘，避免交换链内容被清空。
            state.lastTexture = ComPtr<ID3D11Texture2D>(texture);
            state.lastFormat = textureDesc.Format;
            state.lastFrame = frame;
            state.lastFrame.releaseSurface = nullptr;
            state.lastFrame.nativeSurface = nullptr;
            state.lastFrameValid = true;
            if (state.hold) {
                state.hold = false;
                SP_LOG_INFO(QStringLiteral("Render"),
                            QStringLiteral("hold 快照 释放（新首帧已呈现）"));
            }
            // 无拷贝表面：等 GPU 完成后释放恰好一次（第57章 §5）。
            state.submitFence(frame.releaseSurface, frame.nativeSurface);
        } else {
            releaseOnce();
        }
        return result;
    }

    if (frame.surfaceType != SurfaceType::None) {
        releaseOnce();
        return PresentResult::Unsupported;
    }
    if (frame.data[0] == nullptr) {
        releaseOnce();
        return PresentResult::Dropped;
    }

    const DXGI_FORMAT format = formatOf(frame.format);
    if (format == DXGI_FORMAT_UNKNOWN || format == DXGI_FORMAT_P010) {
        // P010 的 CPU 上传首期不支持（第59章 §7.3）。
        releaseOnce();
        return PresentResult::Unsupported;
    }
    ID3D11Texture2D* uploadTexture = nullptr;
    if (!state.uploadCpuFrame(frame, format, &uploadTexture) || uploadTexture == nullptr) {
        releaseOnce();
        return PresentResult::Failed;
    }
    const PresentResult result = state.blit(uploadTexture, format, frame);
    if (result == PresentResult::Presented) {
        // 保存最近一帧的上传纹理与参数：hold 期间重绘，避免窗口重绘变黑。
        state.lastTexture = ComPtr<ID3D11Texture2D>(uploadTexture);
        state.lastFormat = format;
        state.lastFrame = frame;
        state.lastFrame.releaseSurface = nullptr;
        state.lastFrame.nativeSurface = nullptr;
        state.lastFrameValid = true;
        if (state.hold) {
            state.hold = false;
            SP_LOG_INFO(QStringLiteral("Render"),
                        QStringLiteral("hold 快照 释放（新首帧已呈现）"));
        }
    }
    releaseOnce();
    return result;
}

void D3D11Renderer::flush()
{
    Impl& state = *impl_;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kFlushTimeoutMs);
    while (!state.inFlight.empty() && std::chrono::steady_clock::now() < deadline) {
        state.pollInFlight();
        if (!state.inFlight.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    if (!state.inFlight.empty()) {
        SP_LOG_WARN(QStringLiteral("Render"),
                    QStringLiteral("D3D11 flush 超时，强制释放 %1 个在途帧")
                        .arg(static_cast<qulonglong>(state.inFlight.size())));
        state.releaseAllInFlight();
    }
    if (state.configured && state.renderTargetView && state.context && state.swapChain) {
        if (state.hold && state.redrawLast()) {
            // 轮播切换保留期：清屏改为重绘末帧，避免交换链被清成黑色。
            SP_LOG_INFO(QStringLiteral("Render"),
                        QStringLiteral("hold 快照 重绘（flush 被转为末帧）"));
            return;
        }
        const FLOAT black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        state.context->ClearRenderTargetView(state.renderTargetView.get(), black);
        state.swapChain->Present(0, 0);
    }
    state.configured = false;
}

void D3D11Renderer::setHoldFrame(bool hold)
{
    Impl& state = *impl_;
    state.hold = hold;
    if (!hold) {
        return;
    }
    state.pollInFlight();
    const bool ok = state.redrawLast();
    SP_LOG_INFO(QStringLiteral("Render"),
                QStringLiteral("hold 快照 %1")
                    .arg(ok ? QStringLiteral("捕获并重绘末帧")
                            : QStringLiteral("无可用末帧")));
}

void D3D11Renderer::repaintHeldFrame()
{
    Impl& state = *impl_;
    if (state.hold) {
        state.redrawLast();
    }
}

PresenterCaps D3D11Renderer::caps() const
{
    PresenterCaps caps;
    caps.surfaces = {SurfaceType::D3D11Texture2D};
    caps.formats = {PixelFormat::NV12, PixelFormat::P010, PixelFormat::RGBA8,
                    PixelFormat::BGRA8};
    return caps;
}

ID3D11Device* D3D11Renderer::device() const
{
    return impl_->device.get();
}

} // namespace syncplayer::player::render

#else // !_WIN32

namespace syncplayer::player::render {

struct D3D11Renderer::Impl {
};

D3D11Renderer::D3D11Renderer() : impl_(new Impl) {}
D3D11Renderer::~D3D11Renderer() = default;

bool D3D11Renderer::configure(const PresenterConfig&)
{
    return false;
}

PresentResult D3D11Renderer::present(const FrameDescriptor& frame)
{
    if (frame.releaseSurface) {
        frame.releaseSurface(frame.nativeSurface);
    }
    return PresentResult::Unsupported;
}

void D3D11Renderer::flush() {}

void D3D11Renderer::setHoldFrame(bool) {}

void D3D11Renderer::repaintHeldFrame() {}

PresenterCaps D3D11Renderer::caps() const
{
    return PresenterCaps();
}

ID3D11Device* D3D11Renderer::device() const
{
    return nullptr;
}

} // namespace syncplayer::player::render

#endif // _WIN32
