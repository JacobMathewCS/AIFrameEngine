#include "../src/resident_capture_bridge.h"
#include <chrono>
#include <iostream>
#include <thread>

using Microsoft::WRL::ComPtr;
using Pool = ResidentCapturePool;
using Bridge = ResidentCaptureBridge;
static void Require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class Action> static void Reject(Action action) {
    bool caught = false;
    try { action(); } catch (const std::exception&) { caught = true; }
    Require(caught, "invalid capture bridge operation accepted");
}
static Pool::Config Settings() {
    return {7, 4ull << 20, 1ull << 20, 4, 4, 4, 100000000, [](uint64_t) { return true; }};
}
static void Drain(Pool& pool) {
    pool.Begin();
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!pool.Release()) {
        pool.Poll();
        Require(std::chrono::steady_clock::now() < end, "capture drain timeout");
        std::this_thread::yield();
    }
}
static HRESULT FailProducer(ID3D11DeviceContext4*, ID3D11Fence*, UINT64) { return E_FAIL; }
static HRESULT FailWait(ID3D12CommandQueue*, ID3D12Fence*, UINT64) { return E_FAIL; }
static HRESULT FailSignal(ID3D12CommandQueue*, ID3D12Fence*, UINT64) { return E_FAIL; }

// Test-only packed-input readback. Production adapter has no CPU pixel path.
struct Oracle {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    std::array<ComPtr<ID3D12Resource>, 2> buffers;
    Oracle(ID3D12Device* device, GpuProducerBridge& bridge) {
        GpuOrtInputs::Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(&allocator)), "oracle allocator");
        GpuOrtInputs::Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "oracle list");
        for (size_t n = 0; n < 2; ++n) {
            buffers[n] = GpuInputPack::Buffer(device, 4 * 4 * 3 * sizeof(float),
                D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
            GpuInputPack::Transition(list.Get(), bridge.Output(n), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->CopyBufferRegion(buffers[n].Get(), 0, bridge.Output(n), 0, 4 * 4 * 3 * sizeof(float));
            GpuInputPack::Transition(list.Get(), bridge.Output(n), D3D12_RESOURCE_STATE_COPY_SOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        GpuOrtInputs::Check(list->Close(), "oracle close");
    }
    void Execute(ID3D12CommandQueue* queue) {
        ID3D12CommandList* lists[]{list.Get()}; queue->ExecuteCommandLists(1, lists);
    }
    void Check() {
        for (size_t n = 0; n < 2; ++n) {
            void* data = nullptr;
            D3D12_RANGE read{0, 4 * 4 * 3 * sizeof(float)}, empty{0, 0};
            GpuOrtInputs::Check(buffers[n]->Map(0, &read, &data), "oracle map");
            const auto* values = static_cast<const float*>(data);
            bool correct = true;
            for (size_t c = 0; c < 3; ++c) for (size_t i = 0; i < 16; ++i)
                correct = correct && values[c * 16 + i] == ((n == 0 ? c == 0 : c == 2) ? 1.f : 0.f);
            buffers[n]->Unmap(0, &empty);
            Require(correct, "typed capture packed pixels changed after source overwrite");
        }
    }
};

int main() {
    try {
        ComPtr<IDXGIFactory4> factory; ComPtr<IDXGIAdapter> adapter;
        GpuOrtInputs::Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "factory");
        GpuOrtInputs::Check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "WARP");
        ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> immediate;
        GpuOrtInputs::Check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            &device, nullptr, &immediate), "D3D11");
        ComPtr<ID3D12Device> device12; ComPtr<ID3D12CommandQueue> queue;
        GpuOrtInputs::Check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
            IID_PPV_ARGS(&device12)), "D3D12");
        D3D12_COMMAND_QUEUE_DESC q{}; q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        GpuOrtInputs::Check(device12->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)), "queue");
        auto provider = std::make_shared<GpuProviderContext>(device12.Get(), queue.Get());
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = desc.Height = 4; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> source;
        GpuOrtInputs::Check(device->CreateTexture2D(&desc, nullptr, &source), "source");
        unsigned cases = 0;
        {
            Pool pool(immediate.Get(), Settings(), std::make_shared<int>(1));
            auto a = pool.Copy(source.Get(), std::make_shared<int>(2), {0,0,4,4}, 1);
            auto b = pool.Copy(source.Get(), std::make_shared<int>(2), {0,0,4,4}, 2);
            auto smallerFrame = pool.Copy(source.Get(), std::make_shared<int>(2), {0,0,2,2}, 3);
            Reject([&] { Bridge::Create(pool, {{a, {}}}, provider, 4, 4); }); ++cases;
            Reject([&] { Bridge::Create(pool, {{a, a}}, provider, 4, 4); }); ++cases;
            Reject([&] { Bridge::Create(pool, {{b, a}}, provider, 4, 4); }); ++cases;
            Reject([&] { Bridge::Create(pool, {{a, smallerFrame}}, provider, 4, 4); }); ++cases;
            Pool foreign(immediate.Get(), Settings(), std::make_shared<int>(1));
            Reject([&] { Bridge::Create(foreign, {{a, b}}, provider, 4, 4); });
            Drain(foreign); ++cases;
            bool wrongThread = false;
            std::thread other([&] {
                try { Bridge::Create(pool, {{a,b}}, provider, 4, 4); }
                catch (const std::logic_error&) { wrongThread = true; }
            }); other.join(); Require(wrongThread, "wrong renderer accepted"); ++cases;
            pool.Draw(a, [&](auto*, auto*) {
                Reject([&] { Bridge::Create(pool, {{a,b}}, provider, 4, 4); });
            }); ++cases;
            Reject([&] { Bridge::Create(pool, {{a,b}}, {}, 4, 4); }); ++cases;
            Reject([&] { Bridge::Create(pool, {{a,b}}, provider, 0, 4); }); ++cases;
            auto bridge = Bridge::Create(pool, {{a,b}}, provider, 4, 4);
            Require(bridge->GetStage() == GpuProducerBridge::Stage::Ready && bridge->CpuReadbacks() == 0,
                "construction submitted/read back pixels");
            auto lifetime = bridge->ProducerLifetime(); bridge.reset();
            Require(lifetime.expired(), "unsubmitted bridge retained captures"); ++cases;
            pool.Begin();
            Reject([&] { Bridge::Create(pool, {{a,b}}, provider, 4, 4); }); ++cases;
            a = {}; b = {}; smallerFrame = {}; Drain(pool);
            Reject([&] { Bridge::Create(pool, {}, provider, 4, 4); }); ++cases;
        }
        // Normal, producer-signal failure, queue-wait failure, consumer exception,
        // and consumer-signal failure all retain captures until explicit retirement.
        for (unsigned mode = 0; mode < 5; ++mode) {
            Pool pool(immediate.Get(), Settings(), std::make_shared<int>(1));
            std::array<uint32_t, 16> pixels; pixels.fill(0xffff0000);
            immediate->UpdateSubresource(source.Get(), 0, nullptr, pixels.data(), 16, 0);
            auto a = pool.Copy(source.Get(), std::make_shared<int>(2), {0,0,4,4}, 1);
            pixels.fill(0xff0000ff);
            immediate->UpdateSubresource(source.Get(), 0, nullptr, pixels.data(), 16, 0);
            auto b = pool.Copy(source.Get(), std::make_shared<int>(2), {0,0,4,4}, 2);
            auto bridge = Bridge::Create(pool, {{a,b}}, provider, 4, 4);
            Oracle oracle(device12.Get(), *bridge);
            pixels.fill(0xff00ff00);
            immediate->UpdateSubresource(source.Get(), 0, nullptr, pixels.data(), 16, 0);
            a = {}; b = {}; pool.Poll();
            Require(pool.Inspect().frames == 2, "prepared bridge lost captures");
            if (mode == 1) {
                Reject([&] { bridge->SubmitProducer(FailProducer); });
                Require(bridge->Retire(0) == GpuSubmissionOwner::Retirement::Pending, "unfenced released");
                pool.Poll(); Require(pool.Inspect().frames == 2, "failed producer lost captures");
                bridge->RetryProducerSignal();
            } else bridge->SubmitProducer();
            auto consume = [&](const auto&, const auto&, auto* commands) { oracle.Execute(commands); };
            if (mode == 2) {
                Reject([&] { bridge->SubmitConsumer(consume, GpuOrtInputs::QueueSignal, FailWait); });
                pool.Poll(); Require(pool.Inspect().frames == 2, "failed wait lost captures");
                bridge->SubmitConsumer(consume);
            } else if (mode == 3) {
                Reject([&] { bridge->SubmitConsumer([&](const auto& names, const auto& values, auto* commands) {
                    consume(names, values, commands); throw std::runtime_error("consumer failure");
                }); });
            } else if (mode == 4) {
                Reject([&] { bridge->SubmitConsumer(consume, FailSignal); });
                pool.Poll(); Require(pool.Inspect().frames == 2, "failed consumer signal lost captures");
                bridge->RetryRetirement();
            } else bridge->SubmitConsumer(consume);
            pool.Begin(); pool.Poll();
            Require(!pool.Release() && pool.Inspect().frames == 2, "pool released before job retirement");
            const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            for (;;) {
                const auto result = bridge->Retire(0);
                if (result == GpuSubmissionOwner::Retirement::Complete) break;
                Require(result == GpuSubmissionOwner::Retirement::Pending &&
                    std::chrono::steady_clock::now() < end, "bridge retirement failed");
                std::this_thread::yield();
            }
            oracle.Check(); Drain(pool);
            Require(pool.Inspect().frames == 0, "retired bridge retained capture credit"); ++cases;
        }
        std::cout << "PASS resident_capture_bridge_cases=" << cases << " model_runs=0 live_capture=0\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << std::endl; return 1; }
}