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

// Fixed source/entry/profile/flags only. Retains CPU bytes, never GPU objects,
// device/context references, image data, dimensions or mutable job state.
namespace ReconstructionShader {
enum class Stage { Vertex, Pixel };

inline std::vector<uint8_t> Compile(Stage stage) {
    const char* entry;
    const char* profile;
    switch (stage) {
    case Stage::Vertex: entry = "VSMain"; profile = "vs_5_0"; break;
    case Stage::Pixel: entry = "PSMain"; profile = "ps_5_0"; break;
    default: throw std::invalid_argument("invalid reconstruction shader stage");
    }
    static const char shader[] = R"(
Texture2D<float4> imageA : register(t0);
Texture2D<float4> imageB : register(t1);
Texture2DArray<float> fields : register(t2);
SamplerState linearClamp : register(s0);
struct V { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
V VSMain(uint id : SV_VertexID) {
    V o; o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2,-2) + float2(-1,1), 0, 1); return o;
}
float4 PSMain(V v) : SV_TARGET {
    float4 f=float4(fields.SampleLevel(linearClamp,float3(v.uv,0),0),
                    fields.SampleLevel(linearClamp,float3(v.uv,1),0),
                    fields.SampleLevel(linearClamp,float3(v.uv,2),0),
                    fields.SampleLevel(linearClamp,float3(v.uv,3),0));
    float m=saturate(fields.SampleLevel(linearClamp,float3(v.uv,4),0));
    float3 a = imageA.SampleLevel(linearClamp, v.uv + f.xy/float2(576,320),0).rgb;
    float3 b = imageB.SampleLevel(linearClamp, v.uv + f.zw/float2(576,320),0).rgb;
    return float4(lerp(b,a,m),1);
})";
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, entry, profile,
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &code, &errors);
    if (FAILED(hr) && errors) throw std::runtime_error(std::string(
        static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()));
    if (FAILED(hr)) throw std::runtime_error("reconstruction shader HRESULT=" +
        std::to_string(static_cast<unsigned long>(hr)));
    if (!code || !code->GetBufferSize()) throw std::runtime_error("empty reconstruction shader");
    const auto* begin = static_cast<const uint8_t*>(code->GetBufferPointer());
    return {begin, begin + code->GetBufferSize()};
}

template<Stage stage> class Cache final {
    static_assert(stage == Stage::Vertex || stage == Stage::Pixel);
public:
    D3D12_SHADER_BYTECODE Get() { return Load([] { return Compile(stage); }); }
private:
#ifdef AIFRAME_RECONSTRUCTION_SHADER_TEST
    friend struct CacheTestAccess;
#endif
    template<class Compiler> D3D12_SHADER_BYTECODE Load(Compiler&& compile) {
        // No partial publication. A throwing or empty compilation can retry;
        // all successful readers synchronize before observing immutable bytes_.
        std::call_once(once_, [&] {
            auto bytes = compile();
            if (bytes.empty()) throw std::runtime_error("empty reconstruction shader");
            bytes_ = std::move(bytes);
        });
        return {bytes_.data(), bytes_.size()};
    }
    std::once_flag once_;
    std::vector<uint8_t> bytes_;
};

inline D3D12_SHADER_BYTECODE Shared(Stage stage) {
    // Two bounded CPU allocations per linked module, freed on normal shutdown.
    // Separate initialization preserves the VS/PS timing boundaries and retries.
    switch (stage) {
    case Stage::Vertex: {
        static Cache<Stage::Vertex> cache;
        return cache.Get();
    }
    case Stage::Pixel: {
        static Cache<Stage::Pixel> cache;
        return cache.Get();
    }
    default: throw std::invalid_argument("invalid reconstruction shader stage");
    }
}
}