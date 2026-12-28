#include "../src/resident_capture_pool.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

using Microsoft::WRL::ComPtr;
using Pool = ResidentCapturePool;
static void Require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
template<class Action> static void Reject(Action action) {
    bool caught = false;
    try { action(); } catch (const std::logic_error&) { caught = true; }
    Require(caught, "invalid capture operation accepted");
}
static Pool::Config Settings() {
    return {7, 2ull << 20, 1ull << 20, 2, 4, 4, 50000000, [](uint64_t) { return true; }};
}
static void Drain(Pool& pool) {
    pool.Begin();
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!pool.Release()) {
        pool.Poll();
        Require(std::chrono::steady_clock::now() < end, "capture drain timeout");
        std::this_thread::yield();
    }
}
static ComPtr<ID3D11Texture2D> Texture(ID3D11Device* device, DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = 4; desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = format; desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> result;
    Require(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &result)), "source texture");
    return result;
}
int main(int argc, char** argv) {
    try {
        ComPtr<ID3D11Device> device; ComPtr<ID3D11DeviceContext> context;
        Require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
            &device, nullptr, &context)), "capture WARP device");
        auto source = Texture(device.Get());
        if (argc == 2) {
            const std::string mode = argv[1];
            Require(mode == "--unreleased" || mode == "--retained-timeout", "fatal mode");
            struct Sentinel { ~Sentinel() { std::cout << "FORBIDDEN_UNWIND\n" << std::flush; } } sentinel;
            auto config = Settings();
            if (mode == "--retained-timeout") config.drainBudget100ns = 1;
            std::cout << "capture_fatal_ready=1\n" << std::flush;
            {
                Pool pool(context.Get(), config, std::make_shared<int>(1));
                if (mode == "--retained-timeout") {
                    auto frame = pool.Copy(source.Get(), std::make_shared<int>(2), {0, 0, 4, 4}, 1);
                    pool.Begin();
                    for (;;) pool.Poll();
                }
            }
            throw std::runtime_error("fatal returned");
        }
        Require(argc == 1, "unexpected arguments");
        unsigned cases = 0;
        Reject([&] { Pool pool(nullptr, Settings(), std::make_shared<int>(1)); }); ++cases;
        Reject([&] { Pool pool(context.Get(), Settings(), {}); }); ++cases;
        auto invalid = Settings(); invalid.perFrameBytes = 64;
        Reject([&] { Pool pool(context.Get(), invalid, std::make_shared<int>(1)); }); ++cases;
        invalid = Settings(); invalid.pressure = {};
        Reject([&] { Pool pool(context.Get(), invalid, std::make_shared<int>(1)); }); ++cases;
        auto dependency = std::make_shared<int>(1); std::weak_ptr<int> weakDependency = dependency;
        Pool pool(context.Get(), Settings(), dependency); dependency.reset();
        Require(!pool.Release(), "release without drain");
        Reject([&] { pool.Copy(nullptr, std::make_shared<int>(1), {0,0,4,4}, 1); }); ++cases;
        Reject([&] { pool.Copy(source.Get(), {}, {0,0,4,4}, 1); }); ++cases;
        Reject([&] { pool.Copy(source.Get(), std::make_shared<int>(1), {UINT32_MAX,0,4,4}, 1); }); ++cases;
        Reject([&] { pool.Copy(source.Get(), std::make_shared<int>(1), {0,0,4,4}, 0); }); ++cases;
        auto wrongFormat = Texture(device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
        Reject([&] { pool.Copy(wrongFormat.Get(), std::make_shared<int>(1), {0,0,4,4}, 1); }); ++cases;
        ComPtr<ID3D11Device> otherDevice; ComPtr<ID3D11DeviceContext> otherContext;
        Require(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
            D3D11_SDK_VERSION, &otherDevice, nullptr, &otherContext)), "foreign device");
        auto foreign = Texture(otherDevice.Get());
        Reject([&] { pool.Copy(foreign.Get(), std::make_shared<int>(1), {0,0,4,4}, 1); }); ++cases;
        bool wrongThread = false;
        std::thread wrong([&] { try { pool.Poll(); } catch (const std::logic_error&) { wrongThread = true; } });
        wrong.join(); Require(wrongThread, "wrong-thread poll"); ++cases;

        std::array<uint32_t, 16> pixels{};
        for (uint32_t i = 0; i < pixels.size(); ++i) pixels[i] = 0xff000000u | (i * 0x010203u);
        context->UpdateSubresource(source.Get(), 0, nullptr, pixels.data(), 16, 0);
        auto acquisition = std::make_shared<int>(2); std::weak_ptr<int> weakSource = acquisition;
        auto frame = pool.Copy(source.Get(), acquisition, {1,1,2,2}, 10); acquisition.reset();
        Require(bool(frame) && !weakSource.expired(), "source not retained before completion poll");
        const auto info = frame.Inspect();
        Require(info.generation == 7 && info.captureTime == 10 && info.width == 2 && info.height == 2,
            "capture metadata");
        auto alias = frame;
        std::array<uint32_t, 16> overwrite{};
        context->UpdateSubresource(source.Get(), 0, nullptr, overwrite.data(), 16, 0);
        D3D11_TEXTURE2D_DESC readDesc{}; readDesc.Width = readDesc.Height = 2;
        readDesc.MipLevels = readDesc.ArraySize = readDesc.SampleDesc.Count = 1;
        readDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; readDesc.Usage = D3D11_USAGE_STAGING;
        readDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> readback;
        Require(SUCCEEDED(device->CreateTexture2D(&readDesc, nullptr, &readback)), "test readback");
        Require(pool.Draw(frame, [&](auto* dc, auto* view) {
            Reject([&] { pool.Begin(); });
            ComPtr<ID3D11Resource> resource; view->GetResource(&resource);
            dc->CopyResource(readback.Get(), resource.Get());
        }), "snapshot draw");
        D3D11_MAPPED_SUBRESOURCE mapped{};
        Require(SUCCEEDED(context->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &mapped)), "test map");
        bool parity = true;
        for (unsigned y = 0; y < 2; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch);
            for (unsigned x = 0; x < 2; ++x) parity = parity && row[x] == pixels[(y+1)*4+x+1];
        }
        context->Unmap(readback.Get(), 0);
        Require(parity, "snapshot changed after source overwrite"); ++cases;
        Require(!pool.Copy(source.Get(), std::make_shared<int>(1), {0,0,4,4}, 10), "duplicate time"); ++cases;
        auto second = pool.Copy(source.Get(), std::make_shared<int>(1), {0,0,4,4}, 11);
        Require(bool(second) && !pool.Copy(source.Get(), std::make_shared<int>(1), {0,0,4,4}, 12), "capture capacity");
        Require(pool.Inspect().bytes == 2ull << 20 && pool.Inspect().frames == 2, "capture accounting"); ++cases;
        bool threw = false;
        try { pool.Draw(frame, [](auto*, auto*) { throw std::runtime_error("consumer failed"); }); }
        catch (const std::runtime_error&) { threw = true; }
        Require(threw, "draw exception suppressed"); ++cases;
        Pool another(context.Get(), Settings(), std::make_shared<int>(1));
        Reject([&] { another.Draw(frame, [](auto*, auto*) {}); }); Drain(another); ++cases;
        frame = {}; pool.Poll();
        Require(pool.Inspect().frames == 2, "alias refunded reservation"); ++cases;
        pool.Begin(); pool.Begin();
        Require(!pool.Draw(alias, [](auto*, auto*) {}) &&
            !pool.Copy(source.Get(), std::make_shared<int>(1), {0,0,4,4}, 12) && !pool.Release(), "drain revocation");
        Require(!weakDependency.expired(), "draw dependencies released early"); ++cases;
        alias = {}; second = {}; Drain(pool);
        Require(weakDependency.expired() && weakSource.expired() && pool.Release() && pool.Inspect().bytes == 0,
            "capture release"); ++cases;
        for (unsigned mode = 0; mode < 2; ++mode) {
            auto config = Settings();
            config.pressure = [mode](uint64_t charge) -> bool {
                Require(charge == 1ull << 20, "pressure proposed charge");
                if (mode) throw std::runtime_error("unknown pressure");
                return false;
            };
            Pool pressure(context.Get(), config, std::make_shared<int>(1));
            Require(!pressure.Copy(source.Get(), std::make_shared<int>(1), {0,0,4,4}, 1) &&
                pressure.Inspect().draining && pressure.Inspect().frames == 0, "pressure fail closed");
            Drain(pressure); ++cases;
        }
        std::cout << "PASS resident_capture_cases=" << cases << " model_runs=0 live_capture=0\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << std::endl; return 1; }
}