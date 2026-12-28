#pragma once
#include "plain_texture.h"
#include <d3d11_4.h>
#include <dxgi1_4.h>

// Single reconstruction, same-adapter output sharing. No pixel copy or CPU mapping.
// The entire object AND callback resources must be held by the outer retirement
// owner (GpuFlowOutput dependencies / GpuResidentRun hookResources). D3D11 immediate
// context access must be exclusive. Borrowed views must not escape the callback.
// Split calls require exclusive ownership transfer (e.g. a synchronized mailbox),
// not concurrent calls. ConsumeReady/RetryConsumerSignal and private lease draws
// touch the immediate context and must run on its owner thread. Discard never draws.
// Signal/wait recovery never replays reconstruction or the consumer callback.
// Device-loss recovery is deliberately not implemented: retain or fail fast.
class TextureHandoff {
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    struct Handle {
        HANDLE value = nullptr;
        ~Handle() { if (value) CloseHandle(value); }
    };
    static void Check(HRESULT hr, const char* text) { GpuOrtInputs::Check(hr, text); }
public:
    enum class Stage { Ready, ReconstructionUnfenced, ReadySignaled,
        ConsumerUnfenced, ConsumerSignaled, Joined, Discarded, LeaseOpen };
    using Observation = GpuOrtInputs::Observation;
    using QueueSignal = GpuOrtInputs::Signal;
    using ConsumerSignal = HRESULT(*)(ID3D11DeviceContext4*, ID3D11Fence*, UINT64);
    using ConsumerWait = HRESULT(*)(ID3D11DeviceContext4*, ID3D11Fence*, UINT64);
    using ReturnWait = HRESULT(*)(ID3D12CommandQueue*, ID3D12Fence*, UINT64);
    static HRESULT SignalConsumer(ID3D11DeviceContext4* c, ID3D11Fence* f, UINT64 v) { return c->Signal(f,v); }
    static HRESULT WaitConsumer(ID3D11DeviceContext4* c, ID3D11Fence* f, UINT64 v) { return c->Wait(f,v); }
    static HRESULT WaitReturn(ID3D12CommandQueue* q, ID3D12Fence* f, UINT64 v) { return q->Wait(f,v); }
    TextureHandoff(std::shared_ptr<GpuProviderContext> context,
        std::shared_ptr<PlainTexture> reconstruction, ID3D11DeviceContext* immediate)
        : context_(std::move(context)), reconstruction_(std::move(reconstruction)) {
        if (!context_ || !reconstruction_ || !immediate || immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
            throw std::invalid_argument("handoff requires context, reconstruction and immediate consumer");
        Ptr<ID3D12Device> owner;
        Check(reconstruction_->Output()->GetDevice(IID_PPV_ARGS(&owner)), "handoff output device");
        if (!GpuOrtInputs::SameObject(owner.Get(), context_->Device()))
            throw std::invalid_argument("handoff output device mismatch");
        Ptr<ID3D11Device> device; immediate->GetDevice(&device);
        Check(device.As(&device_), "handoff device5");
        Check(immediate->QueryInterface(IID_PPV_ARGS(&immediate_)), "handoff context4");
        Ptr<IDXGIDevice> dxgi; Ptr<IDXGIAdapter> adapter; DXGI_ADAPTER_DESC desc{};
        Check(device.As(&dxgi), "handoff DXGI device"); Check(dxgi->GetAdapter(&adapter), "handoff adapter");
        Check(adapter->GetDesc(&desc), "handoff adapter desc");
        const auto luid = context_->Device()->GetAdapterLuid();
        if (desc.AdapterLuid.HighPart != luid.HighPart || desc.AdapterLuid.LowPart != luid.LowPart)
            throw std::invalid_argument("handoff adapter mismatch");
        D3D12_HEAP_PROPERTIES heap{}; D3D12_HEAP_FLAGS flags{};
        Check(reconstruction_->Output()->GetHeapProperties(&heap, &flags), "handoff output heap");
        if (!(flags & D3D12_HEAP_FLAG_SHARED)) throw std::invalid_argument("handoff output must be shared");
        Handle textureHandle, fenceHandle;
        Check(context_->Device()->CreateSharedHandle(reconstruction_->Output(), nullptr, GENERIC_ALL,
            nullptr, &textureHandle.value), "handoff texture handle");
        Check(device_->OpenSharedResource1(textureHandle.value, IID_PPV_ARGS(&texture_)), "handoff open texture");
        Check(device_->CreateShaderResourceView(texture_.Get(), nullptr, &view_), "handoff view");
        Check(context_->Device()->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence12_)), "handoff fence");
        Check(context_->Device()->CreateSharedHandle(fence12_.Get(), nullptr, GENERIC_ALL,
            nullptr, &fenceHandle.value), "handoff fence handle");
        Check(device_->OpenSharedFence(fenceHandle.value, IID_PPV_ARGS(&fence11_)), "handoff open fence");
    }
    TextureHandoff(const TextureHandoff&) = delete;
    TextureHandoff& operator=(const TextureHandoff&) = delete;
    TextureHandoff(TextureHandoff&&) = delete;
    TextureHandoff& operator=(TextureHandoff&&) = delete;
    ~TextureHandoff() {
        // Merely retaining the texture does not retain GPU command resources.
        if (stage_ != Stage::Ready && PollRetirement() != Observation::Complete)
            std::terminate();
    }
    Stage GetStage() const noexcept { return stage_; }
    // Worker phase. Finite-output validation must already have succeeded.
    void SubmitReconstruction(ID3D12Resource* flow, ID3D12CommandQueue* queue,
        QueueSignal signal = GpuOrtInputs::QueueSignal) {
        if (stage_ != Stage::Ready) throw std::logic_error("handoff already submitted");
        if (!queue || !signal || !GpuOrtInputs::SameObject(queue, context_->Queue()))
            throw std::invalid_argument("handoff provider queue mismatch");
        reconstruction_->Submit(flow, queue);
        stage_ = Stage::ReconstructionUnfenced;
        RetryReadySignal(signal);
    }
    void RetryReadySignal(QueueSignal signal = GpuOrtInputs::QueueSignal) {
        if (stage_ != Stage::ReconstructionUnfenced || !signal)
            throw std::logic_error("handoff ready retry unavailable");
        Check(signal(context_->Queue(), fence12_.Get(), 1), "handoff ready signal");
        stage_ = Stage::ReadySignaled;
    }
    Observation PollReady() const {
        if (stage_ != Stage::ReadySignaled && stage_ != Stage::ReconstructionUnfenced)
            throw std::logic_error("handoff readiness unavailable");
        const auto status = Observe(1);
        if (status == Observation::DeviceLost) return status;
        return stage_ == Stage::ReadySignaled ? status : Observation::Pending;
    }
    // Renderer phase. Pending returns without issuing a D3D11 wait or callback.
    // Borrowed view must not escape: repeated presentation needs a separate lease.
    template<class Consumer> bool ConsumeReady(Consumer&& consume,
        ConsumerWait wait = WaitConsumer, ConsumerSignal signal = SignalConsumer,
        ReturnWait join = WaitReturn) {
        if (!wait || !signal || !join) throw std::invalid_argument("handoff consumer hooks missing");
        if (stage_ != Stage::ReadySignaled) throw std::logic_error("handoff consumer unavailable");
        const auto status = PollReady();
        if (status == Observation::DeviceLost) throw std::runtime_error("handoff device lost");
        if (status == Observation::Pending) return false;
        Consume(std::forward<Consumer>(consume), wait, signal, join);
        return true;
    }
    // Reject expired/disabled output without touching D3D11. Completion of value 1
    // is still required; discarding does not cancel GPU commands or release owners.
    void Discard() {
        if (stage_ != Stage::ReadySignaled) throw std::logic_error("handoff discard unavailable");
        stage_ = Stage::Discarded;
    }
    void RetryConsumerSignal(ConsumerSignal signal = SignalConsumer) {
        if (stage_ != Stage::ConsumerUnfenced || !signal)
            throw std::logic_error("handoff consumer signal retry unavailable");
        Check(signal(immediate_.Get(), fence11_.Get(), consumerTarget_), "handoff consumer signal");
        immediate_->Flush();
        stage_ = Stage::ConsumerSignaled;
    }
    void JoinConsumer(ReturnWait wait = WaitReturn) {
        if (stage_ != Stage::ConsumerSignaled || !wait)
            throw std::logic_error("handoff return retry unavailable");
        Check(wait(context_->Queue(), fence12_.Get(), consumerTarget_), "handoff return wait");
        stage_ = Stage::Joined;
    }
    Observation PollRetirement() const noexcept {
        const auto status = Observe(stage_ == Stage::Discarded ? 1 : consumerTarget_);
        if (status == Observation::DeviceLost) return status;
        return stage_ == Stage::Joined || stage_ == Stage::Discarded ? status : Observation::Pending;
    }
    // Compatibility path: enqueue the D3D11 wait immediately, as before.
    template<class Consumer> void Submit(ID3D12Resource* flow, ID3D12CommandQueue* queue, Consumer&& consume) {
        SubmitReconstruction(flow, queue);
        Consume(std::forward<Consumer>(consume), WaitConsumer, SignalConsumer, WaitReturn);
    }
private:
    friend class ResidentFrameJob;
    // A lease keeps the reconstructed texture immutable. Only the typed job can
    // open/draw/close it; raw views remain callback borrows. Renderer-thread only.
    bool OpenLease() {
        if (stage_ != Stage::ReadySignaled) throw std::logic_error("handoff lease unavailable");
        const auto ready = PollReady();
        if (ready == Observation::DeviceLost) throw std::runtime_error("handoff lease device lost");
        if (ready == Observation::Pending) return false;
        consumerTarget_ = 1; // no renderer draw submitted yet
        stage_ = Stage::LeaseOpen;
        return true;
    }
    template<class Consumer> void DrawLease(Consumer&& consume, ConsumerWait wait, ConsumerSignal signal) {
        if (stage_ != Stage::LeaseOpen || !wait || !signal)
            throw std::logic_error("handoff lease draw unavailable");
        if (consumerTarget_ >= UINT64_MAX - 1) throw std::overflow_error("handoff fence exhausted");
        if (Observe(1) == Observation::DeviceLost) throw std::runtime_error("handoff lease device lost");
        // Wait only on reconstruction, never on a future draw marker. All draws
        // use this renderer's ordered immediate context; no per-draw D3D12 join.
        Check(wait(immediate_.Get(), fence11_.Get(), 1), "handoff lease wait");
        ++consumerTarget_;
        stage_ = Stage::ConsumerUnfenced;
        std::exception_ptr error;
        try { consume(immediate_.Get(), view_.Get()); }
        catch (...) { error = std::current_exception(); }
        RetryConsumerSignal(signal);
        if (error) std::rethrow_exception(error); // closed on exceptional draw
        stage_ = Stage::LeaseOpen;
    }
    void CloseLease() {
        if (stage_ != Stage::LeaseOpen) throw std::logic_error("handoff lease close unavailable");
        stage_ = consumerTarget_ == 1 ? Stage::Discarded : Stage::ConsumerSignaled;
    }
    Observation Observe(UINT64 target) const noexcept {
        const auto completed = fence12_->GetCompletedValue();
        if (completed == UINT64_MAX || FAILED(context_->Device()->GetDeviceRemovedReason()) ||
            FAILED(device_->GetDeviceRemovedReason())) return Observation::DeviceLost;
        return completed >= target ? Observation::Complete : Observation::Pending;
    }
    template<class Consumer> void Consume(Consumer&& consume, ConsumerWait wait,
        ConsumerSignal signal, ReturnWait join) {
        Check(wait(immediate_.Get(), fence11_.Get(), 1), "handoff consumer wait");
        stage_ = Stage::ConsumerUnfenced; // callback may enqueue work before throwing
        std::exception_ptr error;
        try { consume(immediate_.Get(), view_.Get()); }
        catch (...) { error = std::current_exception(); }
        // Fence callback work even when it throws; no callback/model retry.
        RetryConsumerSignal(signal);
        JoinConsumer(join);
        if (error) std::rethrow_exception(error);
    }
    std::shared_ptr<GpuProviderContext> context_;
    std::shared_ptr<PlainTexture> reconstruction_;
    Ptr<ID3D11Device5> device_;
    Ptr<ID3D11DeviceContext4> immediate_;
    Ptr<ID3D11Texture2D> texture_;
    Ptr<ID3D11ShaderResourceView> view_;
    Ptr<ID3D12Fence> fence12_;
    Ptr<ID3D11Fence> fence11_;
    Stage stage_ = Stage::Ready;
    UINT64 consumerTarget_ = 2; // compatibility/one-shot draw uses marker 2
};