#pragma once
#include <d3d12.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// Only this fixed source/entry/profile/flags tuple is cached. No GPU objects,
// device/context references, image data or mutable job state may be retained here.
namespace InputPackShader {
inline std::vector<uint8_t> Compile() {
    static const char code[] = R"(
Texture2D<float4> image : register(t0);
RWByteAddressBuffer tensor : register(u0);
cbuffer Shape : register(b0) { uint width; uint height; };
cbuffer Normalization : register(b1) { float4 normalized[64]; };
float value(float channel) {
    uint b = (uint)round(saturate(channel) * 255.0f);
    return normalized[b >> 2][b & 3];
}
[numthreads(16,16,1)] void main(uint3 p : SV_DispatchThreadID) {
    if (p.x >= width || p.y >= height) return;
    // BGRA format swizzle is performed by the typed SRV: x/y/z are R/G/B.
    float4 pixel = image.Load(int3(p.xy,0));
    uint offset = 4 * (p.y * width + p.x), plane = 4 * width * height;
    tensor.Store(offset, asuint(value(pixel.x)));
    tensor.Store(offset + plane, asuint(value(pixel.y)));
    tensor.Store(offset + 2 * plane, asuint(value(pixel.z)));
})";
    Microsoft::WRL::ComPtr<ID3DBlob> shader, errors;
    const HRESULT compiled = D3DCompile(code, sizeof(code)-1, nullptr, nullptr, nullptr,
        "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
        0, &shader, &errors);
    if (FAILED(compiled) && errors)
        throw std::runtime_error(std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
    if (FAILED(compiled)) throw std::runtime_error("compile input packing shader HRESULT=" +
        std::to_string(static_cast<unsigned long>(compiled)));
    if (!shader || !shader->GetBufferSize()) throw std::runtime_error("empty input packing shader");
    const auto* begin = static_cast<const uint8_t*>(shader->GetBufferPointer());
    return {begin, begin + shader->GetBufferSize()};
}

class Cache final {
public:
    D3D12_SHADER_BYTECODE Get() { return Load([] { return Compile(); }); }
private:
#ifdef AIFRAME_SHADER_CACHE_TEST
    friend struct CacheTestAccess;
#endif
    template<class Compiler> D3D12_SHADER_BYTECODE Load(Compiler&& compile) {
        // Publish only after successful compilation and validation. Failed calls
        // propagate and can retry. All readers synchronize before seeing bytes_.
        std::call_once(once_, [&] {
            auto bytes = compile();
            if (bytes.empty()) throw std::runtime_error("empty input packing shader");
            bytes_ = std::move(bytes);
        });
        return {bytes_.data(), bytes_.size()};
    }
    std::once_flag once_;
    std::vector<uint8_t> bytes_;
};

inline D3D12_SHADER_BYTECODE Shared() {
    // One bounded CPU allocation per linked module, released on normal shutdown.
    // A const view prevents callers from modifying the retained bytes.
    static Cache cache;
    return cache.Get();
}
}