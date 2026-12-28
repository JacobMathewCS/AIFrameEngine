#include "interop/baseline/input_pack_shader.h"
#include <array>
#include <atomic>
#include <cstring>
#include <exception>
#include <iostream>
#include <thread>
#include <type_traits>

namespace InputPackShader {
struct CacheTestAccess {
    template<class Compiler> static D3D12_SHADER_BYTECODE Load(Cache& cache, Compiler&& compile) {
        return cache.Load(std::forward<Compiler>(compile));
    }
};
}
D3D12_SHADER_BYTECODE ShaderFromPeer();
namespace {
void Require(bool value) { if (!value) throw std::runtime_error("shader cache assertion"); }
bool Equal(D3D12_SHADER_BYTECODE a, D3D12_SHADER_BYTECODE b) {
    return a.BytecodeLength && a.BytecodeLength == b.BytecodeLength &&
        std::memcmp(a.pShaderBytecode, b.pShaderBytecode, a.BytecodeLength) == 0;
}
}
int main() {
    using namespace InputPackShader;
    static_assert(std::is_same_v<decltype(D3D12_SHADER_BYTECODE::pShaderBytecode), const void*>);
    static_assert(!std::is_copy_constructible_v<Cache>);
    try {
        Cache retry;
        unsigned attempts = 0;
        auto compiler = [&]() -> std::vector<uint8_t> {
            if (++attempts == 1) throw std::runtime_error("injected compiler failure");
            if (attempts == 2) return {};
            return Compile();
        };
        for (unsigned i = 0; i < 2; ++i) {
            bool rejected = false;
            try { (void)CacheTestAccess::Load(retry, compiler); }
            catch (const std::runtime_error&) { rejected = true; }
            Require(rejected);
        }
        const auto recovered = CacheTestAccess::Load(retry, compiler);
        Require(attempts == 3 && retry.Get().pShaderBytecode == recovered.pShaderBytecode);
        Cache concurrent;
        std::atomic<unsigned> calls{0}, ready{0};
        std::atomic<bool> start{false};
        std::array<D3D12_SHADER_BYTECODE, 8> views{};
        std::array<std::exception_ptr, 8> errors{};
        std::array<std::thread, 8> workers;
        for (size_t i = 0; i < workers.size(); ++i) workers[i] = std::thread([&, i] {
            ++ready;
            while (!start.load()) std::this_thread::yield();
            try {
                views[i] = CacheTestAccess::Load(concurrent, [&] { ++calls; return Compile(); });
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
        const auto fresh = Compile();
        Require(Equal(Shared(), {fresh.data(), fresh.size()}));
        Require(Shared().pShaderBytecode == ShaderFromPeer().pShaderBytecode);
        Require(Equal(Shared(), concurrent.Get()));
        std::cout << "PASS input_pack_shader concurrent=8 compile_once=1 retry=1 empty_rejected=1 byte_equal=1 cross_tu=1 model_runs=0\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}