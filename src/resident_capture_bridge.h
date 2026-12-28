#pragma once
#include "resident_capture_pool.h"
#include "../experiments/gpu_resident/interop/gpu_producer_bridge.h"

// Private resident-domain adapter; never include in compositor/public host headers.
// Construction records only. The caller must install the returned bridge in its
// job owner BEFORE submission and use the existing bridge recovery/retirement path.
// SubmitProducer must run on this pool's renderer immediate context in order after
// Copy, with exclusive submission access. Pool Begin alone does not revoke a bridge
// already prepared here: host shutdown must stop admission and drain jobs first.
class ResidentCaptureBridge final {
public:
    static std::unique_ptr<GpuProducerBridge> Create(ResidentCapturePool& pool,
        std::array<ResidentCapturePool::Frame, 2> frames,
        std::shared_ptr<GpuProviderContext> provider, UINT width, UINT height,
        std::shared_ptr<GpuBoundSession> session = {});
    // Allocation-free provenance/metadata check for admitted jobs. captureTime is
    // the newer source timestamp; pair IDs/deadlines belong to the owner loop.
    static void Validate(ResidentCapturePool& pool,
        const std::array<ResidentCapturePool::Frame, 2>& frames,
        ID3D11DeviceContext* immediate, uint64_t generation, int64_t captureTime,
        uint32_t width, uint32_t height);
};