#include "reconstruction_shader.h"
#include <array>
#include <atomic>
#include <cstring>
#include <exception>
#include <iostream>
#include <thread>
#include <type_traits>

namespace ReconstructionShader {
struct CacheTestAccess {
    template<Stage stage, class Compiler>
    static D3D12_SHADER_BYTECODE Load(Cache<stage>& cache, Compiler&& compile) {
        return cache.Load(std::forward<Compiler>(compile));
    }
};
}
D3D12_SHADER_BYTECODE ReconstructionShaderFromPeer(ReconstructionShader::Stage stage);
namespace {
using namespace ReconstructionShader;
void Require(bool value) { if (!value) throw std::runtime_error("reconstruction cache assertion"); }
bool Equal(D3D12_SHADER_BYTECODE a, D3D12_SHADER_BYTECODE b) {
    return a.BytecodeLength && a.BytecodeLength == b.BytecodeLength &&
        std::memcmp(a.pShaderBytecode, b.pShaderBytecode, a.BytecodeLength) == 0;
}
template<Stage stage> void CheckStage() {
    static_assert(!std::is_copy_constructible_v<Cache<stage>>);
    static_assert(!std::is_move_constructible_v<Cache<stage>>);
    Cache<stage> retry;
    unsigned attempts = 0;
    auto compiler = [&]() -> std::vector<uint8_t> {
        if (++attempts == 1) throw std::runtime_error("injected compiler failure");
        if (attempts == 2) return {};
        return Compile(stage);
    };
    for (unsigned i = 0; i < 2; ++i) {
        bool rejected = false;
        try { (void)CacheTestAccess::Load(retry, compiler); }
        catch (const std::runtime_error&) { rejected = true; }
        Require(rejected);
    }
    const auto recovered = CacheTestAccess::Load(retry, compiler);
    Require(attempts == 3 && retry.Get().pShaderBytecode == recovered.pShaderBytecode);
    Cache<stage> concurrent;
    std::atomic<unsigned> calls{0}, ready{0};
    std::atomic<bool> start{false};
    std::array<D3D12_SHADER_BYTECODE, 8> views{};
    std::array<std::exception_ptr, 8> errors{};
    std::array<std::thread, 8> workers;
    for (size_t i = 0; i < workers.size(); ++i) workers[i] = std::thread([&, i] {
        ++ready;
        while (!start.load()) std::this_thread::yield();
        try {
            views[i] = CacheTestAccess::Load(concurrent, [&] { ++calls; return Compile(stage); });
        } catch (...) { errors[i] = std::current_exception(); }
    });
    while (ready.load() != workers.size()) std::this_thread::yield();
    start = true;
    for (auto& worker : workers) worker.join();
    Require(calls == 1);
    for (size_t i = 0; i < views.size(); ++i) {
        if (errors[i]) std::rethrow_exception(errors[i]);
        Require(views[i].pShaderBytecode == views[0].pShaderBytecode && Equal(views[i], recovered));
    }
    const auto fresh = Compile(stage);
    Require(Equal(Shared(stage), {fresh.data(), fresh.size()}));
    Require(Shared(stage).pShaderBytecode == ReconstructionShaderFromPeer(stage).pShaderBytecode);
    Require(Equal(Shared(stage), concurrent.Get()));
    // A later failing compiler must never be invoked once bytes are published.
    Require(CacheTestAccess::Load(retry, []() -> std::vector<uint8_t> {
        throw std::runtime_error("published cache compiled again");
    }).pShaderBytecode == recovered.pShaderBytecode);
}
void CheckConcurrentFailure() {
    Cache<Stage::Pixel> cache;
    std::atomic<unsigned> calls{0}, failures{0};
    std::array<D3D12_SHADER_BYTECODE, 8> views{};
    std::array<std::exception_ptr, 8> errors{};
    std::array<std::thread, 8> workers;
    for (size_t i = 0; i < workers.size(); ++i) workers[i] = std::thread([&, i] {
        try {
            views[i] = CacheTestAccess::Load(cache, [&] {
                if (++calls == 1) throw std::runtime_error("concurrent injected failure");
                return Compile(Stage::Pixel);
            });
        } catch (const std::runtime_error&) { ++failures; }
        catch (...) { errors[i] = std::current_exception(); }
    });
    for (auto& worker : workers) worker.join();
    Require(calls == 2 && failures == 1);
    const auto recovered = cache.Get();
    unsigned successes = 0;
    for (size_t i = 0; i < views.size(); ++i) {
        if (errors[i]) std::rethrow_exception(errors[i]);
        if (views[i].pShaderBytecode) {
            ++successes;
            Require(views[i].pShaderBytecode == recovered.pShaderBytecode && Equal(views[i], recovered));
        }
    }
    Require(successes == 7);
}
}
int main() {
    static_assert(std::is_same_v<decltype(D3D12_SHADER_BYTECODE::pShaderBytecode), const void*>);
    try {
        CheckStage<Stage::Vertex>();
        CheckStage<Stage::Pixel>();
        CheckConcurrentFailure();
        const auto vs = Shared(Stage::Vertex), ps = Shared(Stage::Pixel);
        Require(vs.pShaderBytecode != ps.pShaderBytecode && !Equal(vs, ps));
        for (bool shared : {false, true}) {
            bool rejected = false;
            try {
                if (shared) (void)Shared(static_cast<Stage>(99));
                else (void)Compile(static_cast<Stage>(99));
            } catch (const std::invalid_argument&) { rejected = true; }
            Require(rejected);
        }
        std::cout << "PASS reconstruction_shader stages=2 concurrent=8 compile_once=1 retry=1 empty_rejected=1 byte_equal=1 cross_tu=1 concurrent_retry=1 invalid_stage=1 model_runs=0\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}