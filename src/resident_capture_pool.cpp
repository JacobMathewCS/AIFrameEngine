#include "resident_capture_pool.h"
#include "resident_capture_bridge.h"
#include "../experiments/gpu_resident/resident_fatal_process.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <chrono>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace {
void CheckHr(HRESULT hr, const char* message) {
    if (FAILED(hr)) throw std::runtime_error(message);
}
bool Same(IUnknown* a, IUnknown* b) {
    ComPtr<IUnknown> x, y;
    return a && b && SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&x))) &&
        SUCCEEDED(b->QueryInterface(IID_PPV_ARGS(&y))) && x.Get() == y.Get();
}
struct Active {
    bool& busy;
    explicit Active(bool& value) : busy(value) { busy = true; }
    ~Active() { busy = false; }
};
}

struct ResidentCapturePool::Record {
    std::shared_ptr<int> domain;
    Info info;
    std::shared_ptr<void> sourceOwner;
    ComPtr<ID3D11Texture2D> source, texture;
    ComPtr<ID3D11ShaderResourceView> view;
    ComPtr<ID3D11Query> completion;
    bool pending = false;
};

struct ResidentCapturePool::Impl {
    const std::thread::id renderer = std::this_thread::get_id();
    Config config;
    std::shared_ptr<void> dependencies;
    std::shared_ptr<int> domain = std::make_shared<int>(0);
    ComPtr<ID3D11DeviceContext> immediate;
    ComPtr<ID3D11Device> device;
    std::vector<std::shared_ptr<Record>> records;
    uint64_t bytes = 0;
    int64_t lastCapture = 0;
    bool busy = false, draining = false, released = false;
    std::chrono::steady_clock::time_point drainStart;

    Impl(ID3D11DeviceContext* context, Config settings, std::shared_ptr<void> owner)
        : config(std::move(settings)), dependencies(std::move(owner)), immediate(context) {
        if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !dependencies ||
            !config.generation || !config.maxFrames || !config.maxWidth || !config.maxHeight ||
            config.maxWidth > 16384 || config.maxHeight > 16384 || !config.perFrameBytes ||
            config.perFrameBytes > config.totalBytes || config.drainBudget100ns <= 0 || !config.pressure ||
            config.perFrameBytes <= 4ull * config.maxWidth * config.maxHeight)
            throw std::invalid_argument("invalid resident capture configuration");
        context->GetDevice(&device);
        records.reserve(config.maxFrames); // no container allocation after Copy submission
    }
    void Check() const {
        if (std::this_thread::get_id() != renderer || busy)
            throw std::logic_error("capture renderer thread/non-reentrancy required");
    }
    void Health() const noexcept {
        if (FAILED(device->GetDeviceRemovedReason()))
            ResidentFatalProcess::Exit(ResidentFatalProcess::Reason::DeviceLost);
    }
    void Fence(Record& record) noexcept {
        record.pending = true;
        immediate->End(record.completion.Get());
        immediate->Flush();
    }
    void Begin() noexcept {
        if (draining || released) return;
        draining = true;
        drainStart = std::chrono::steady_clock::now();
    }
    void Poll() {
        if (released) return;
        Health();
        for (auto it = records.begin(); it != records.end();) {
            auto& record = **it;
            if (record.pending) {
                BOOL complete = FALSE;
                const auto hr = immediate->GetData(record.completion.Get(), &complete, sizeof(complete),
                    D3D11_ASYNC_GETDATA_DONOTFLUSH);
                if (FAILED(hr)) {
                    Health();
                    ResidentFatalProcess::Exit(ResidentFatalProcess::Reason::DrainTimeout);
                }
                if (hr == S_OK && complete) {
                    record.pending = false;
                    record.source.Reset(); record.sourceOwner.reset();
                }
            }
            if (!record.pending && it->use_count() == 1) {
                bytes -= config.perFrameBytes;
                it = records.erase(it);
            } else ++it;
        }
        if (draining && !records.empty() && std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - drainStart).count() / 100 >= config.drainBudget100ns)
            ResidentFatalProcess::Exit(ResidentFatalProcess::Reason::DrainTimeout);
    }
};

ResidentCapturePool::Info ResidentCapturePool::Frame::Inspect() const noexcept {
    return record_ ? record_->info : Info{};
}
ResidentCapturePool::ResidentCapturePool(ID3D11DeviceContext* immediate, Config config,
    std::shared_ptr<void> dependencies)
    : impl_(std::make_unique<Impl>(immediate, std::move(config), std::move(dependencies))) {}
ResidentCapturePool::~ResidentCapturePool() noexcept {
    if (!impl_->released) ResidentFatalProcess::Exit(ResidentFatalProcess::Reason::DrainTimeout);
}

ResidentCapturePool::Frame ResidentCapturePool::Copy(ID3D11Texture2D* source,
    std::shared_ptr<void> sourceOwner, Crop crop, int64_t captureTime) {
    impl_->Check(); Active active(impl_->busy);
    if (impl_->draining || impl_->released) return {};
    if (!source || !sourceOwner || captureTime <= 0 || !crop.width || !crop.height ||
        crop.width > impl_->config.maxWidth || crop.height > impl_->config.maxHeight)
        throw std::invalid_argument("invalid resident capture source/crop/time");
    ComPtr<ID3D11Device> device; source->GetDevice(&device);
    D3D11_TEXTURE2D_DESC desc{}; source->GetDesc(&desc);
    if (!Same(device.Get(), impl_->device.Get()) || desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
        desc.MipLevels != 1 || desc.ArraySize != 1 || desc.SampleDesc.Count != 1 ||
        desc.SampleDesc.Quality != 0 || desc.Usage != D3D11_USAGE_DEFAULT || desc.CPUAccessFlags ||
        crop.x > desc.Width || crop.width > desc.Width - crop.x ||
        crop.y > desc.Height || crop.height > desc.Height - crop.y)
        throw std::invalid_argument("resident capture device/format/extent mismatch");
    if (captureTime <= impl_->lastCapture) return {};
    impl_->Poll();
    if (impl_->records.size() >= impl_->config.maxFrames ||
        impl_->config.perFrameBytes > impl_->config.totalBytes - impl_->bytes) return {};
    const auto proposed = impl_->bytes + impl_->config.perFrameBytes;
    bool allowed = false;
    try { allowed = impl_->config.pressure(proposed); } catch (...) {}
    if (!allowed) { impl_->Begin(); return {}; }

    auto record = std::make_shared<Record>();
    record->domain = impl_->domain;
    record->info = {impl_->config.generation, captureTime, crop.width, crop.height};
    record->sourceOwner = std::move(sourceOwner); record->source = source;
    desc.Width = crop.width; desc.Height = crop.height;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE; desc.MiscFlags = 0;
    CheckHr(device->CreateTexture2D(&desc, nullptr, &record->texture), "capture snapshot allocation failed");
    CheckHr(device->CreateShaderResourceView(record->texture.Get(), nullptr, &record->view), "capture view failed");
    const D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
    CheckHr(device->CreateQuery(&query, &record->completion), "capture completion query failed");
    impl_->records.push_back(record); // install ownership BEFORE first GPU command
    impl_->bytes = proposed;
    impl_->lastCapture = captureTime;
    const D3D11_BOX box{crop.x, crop.y, 0, crop.x + crop.width, crop.y + crop.height, 1};
    impl_->immediate->CopySubresourceRegion(record->texture.Get(), 0, 0, 0, 0, source, 0, &box);
    impl_->Fence(*record);
    Frame frame; frame.record_ = std::move(record); return frame;
}

bool ResidentCapturePool::Draw(const Frame& frame, const Consumer& consume) {
    impl_->Check(); Active active(impl_->busy);
    if (impl_->draining || impl_->released || !frame.record_) return false;
    if (frame.record_->domain != impl_->domain || !consume)
        throw std::invalid_argument("capture draw domain/callback mismatch");
    impl_->Health();
    auto record = frame.record_; // callback may clear the caller's handle
    try { consume(impl_->immediate.Get(), record->view.Get()); }
    catch (...) { impl_->Fence(*record); throw; }
    impl_->Fence(*record);
    return true;
}
void ResidentCapturePool::Poll() { impl_->Check(); Active active(impl_->busy); impl_->Poll(); }
void ResidentCapturePool::Begin() { impl_->Check(); Active active(impl_->busy); impl_->Begin(); }
bool ResidentCapturePool::Release() {
    impl_->Check(); Active active(impl_->busy);
    if (impl_->released) return true;
    if (!impl_->draining || !impl_->records.empty()) return false;
    impl_->dependencies.reset(); impl_->released = true; return true;
}
ResidentCapturePool::Usage ResidentCapturePool::Inspect() const {
    impl_->Check();
    return {impl_->bytes, static_cast<uint32_t>(impl_->records.size()), impl_->draining, impl_->released};
}

void ResidentCaptureBridge::Validate(ResidentCapturePool& pool,
    const std::array<ResidentCapturePool::Frame, 2>& frames,
    ID3D11DeviceContext* immediate, uint64_t generation, int64_t captureTime,
    uint32_t width, uint32_t height) {
    auto& impl = *pool.impl_;
    impl.Check(); Active active(impl.busy);
    if (impl.draining || impl.released || !Same(immediate, impl.immediate.Get()))
        throw std::invalid_argument("admitted capture renderer/state mismatch");
    for (const auto& frame : frames) {
        if (!frame.record_ || frame.record_->domain != impl.domain)
            throw std::invalid_argument("admitted capture domain mismatch");
        const auto info = frame.Inspect();
        if (info.generation != generation || info.width != width || info.height != height)
            throw std::invalid_argument("admitted capture metadata mismatch");
    }
    if (frames[0].Inspect().captureTime >= frames[1].Inspect().captureTime ||
        frames[1].Inspect().captureTime != captureTime)
        throw std::invalid_argument("admitted capture timestamp mismatch");
}

std::unique_ptr<GpuProducerBridge> ResidentCaptureBridge::Create(ResidentCapturePool& pool,
    std::array<ResidentCapturePool::Frame, 2> frames,
    std::shared_ptr<GpuProviderContext> provider, UINT width, UINT height,
    std::shared_ptr<GpuBoundSession> session) {
    auto& impl = *pool.impl_;
    impl.Check(); Active active(impl.busy);
    if (impl.draining || impl.released)
        throw std::logic_error("capture bridge unavailable during drain/release");
    for (const auto& frame : frames) {
        if (!frame.record_ || frame.record_->domain != impl.domain)
            throw std::invalid_argument("capture bridge requires this pool's owned frames");
    }
    const auto first = frames[0].Inspect(), second = frames[1].Inspect();
    if (first.generation != second.generation || first.width != second.width ||
        first.height != second.height || first.captureTime >= second.captureTime)
        throw std::invalid_argument("capture bridge pair metadata mismatch");
    impl.Health();
    // These typed handles keep pool credit and snapshots alive even after callers
    // drop every alias. The bridge owns them before any deferred work can execute,
    // through failed signals/waits/consumers, until observed cross-API retirement.
    auto owner = std::make_shared<std::array<ResidentCapturePool::Frame, 2>>(std::move(frames));
    std::array<GpuProducerBridge::Capture, 2> captures{{
        {(*owner)[0].record_->view.Get(), owner}, {(*owner)[1].record_->view.Get(), owner}}};
    return std::make_unique<GpuProducerBridge>(std::move(provider), impl.immediate.Get(),
        std::move(captures), width, height, std::move(session));
}