#pragma once
#include "adapter_pin.h"
#include <windows.h>
#include <winternl.h>
#include <dxgi1_4.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3dkmthk.h>
#include <wrl/client.h>

namespace ResidentProbe {
using Microsoft::WRL::ComPtr;
inline void CheckStatus(HRESULT hr) {
    if (hr != S_OK) throw std::runtime_error("graphics identity query failed");
}

inline AdapterPin Describe(IDXGIAdapter1* adapter) {
    DXGI_ADAPTER_DESC1 d{};
    CheckStatus(adapter->GetDesc1(&d));
    if (d.Flags) throw std::runtime_error("non-local or software adapter");
    LARGE_INTEGER version{};
    CheckStatus(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version));
    D3DKMT_OPENADAPTERFROMLUID open{};
    open.AdapterLuid = d.AdapterLuid;
    if (D3DKMTOpenAdapterFromLuid(&open)) throw std::runtime_error("adapter mapping failed");
    D3DKMT_ADAPTERADDRESS pci{};
    D3DKMT_QUERYADAPTERINFO query{};
    query.hAdapter = open.hAdapter;
    query.Type = KMTQAITYPE_ADAPTERADDRESS;
    query.pPrivateDriverData = &pci;
    query.PrivateDriverDataSize = sizeof(pci);
    const auto status = D3DKMTQueryAdapterInfo(&query);
    D3DKMT_CLOSEADAPTER close{};
    close.hAdapter = open.hAdapter;
    if (D3DKMTCloseAdapter(&close) || status) throw std::runtime_error("PCI address unavailable");
    AdapterPin result{d.Description, d.VendorId, d.DeviceId, d.SubSysId, d.Revision, version.QuadPart,
        {d.AdapterLuid.LowPart, d.AdapterLuid.HighPart}, pci.BusNumber, pci.DeviceNumber, pci.FunctionNumber};
    if (!result.valid()) throw std::runtime_error("invalid identity");
    return result;
}

inline ComPtr<IDXGIAdapter1> UniqueAdapter(uint32_t vendor, uint32_t device) {
    ComPtr<IDXGIFactory1> factory;
    CheckStatus(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIAdapter1> result;
    for (UINT index = 0; ; ++index) {
        ComPtr<IDXGIAdapter1> a;
        const auto hr = factory->EnumAdapters1(index, &a);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        CheckStatus(hr);
        DXGI_ADAPTER_DESC1 d{};
        CheckStatus(a->GetDesc1(&d));
        if (d.VendorId != vendor || d.DeviceId != device) continue;
        if (result || d.Flags) throw std::runtime_error("ambiguous or unsupported adapter");
        result = a;
    }
    if (!result || !factory->IsCurrent()) throw std::runtime_error("missing or stale adapter");
    return result;
}

inline ComPtr<IDXGIAdapter1> Select(const AdapterPin& expected) {
    auto adapter = UniqueAdapter(expected.vendor, expected.device);
    if (!(Describe(adapter.Get()) == expected)) throw std::runtime_error("DXGI pin mismatch");
    return adapter;
}

inline void CheckGraphics(const AdapterPin& expected, ID3D11Device* renderer, ID3D12Device* compute) {
    ComPtr<IDXGIDevice> dxgi;
    ComPtr<IDXGIAdapter> base;
    ComPtr<IDXGIAdapter1> actual;
    CheckStatus(renderer->QueryInterface(IID_PPV_ARGS(&dxgi)));
    CheckStatus(dxgi->GetAdapter(&base));
    CheckStatus(base.As(&actual));
    const auto id = compute->GetAdapterLuid();
    CheckDevices(expected, Describe(actual.Get()), {id.LowPart, id.HighPart});
    CheckStatus(renderer->GetDeviceRemovedReason());
    CheckStatus(compute->GetDeviceRemovedReason());
}
}