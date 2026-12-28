#pragma once
#include "resident_presentation_pool.h"
#include <wrl/client.h>
#include <functional>
#include "../../src/resident_capture_pool.h"

// Renderer-only value payload for FrameTimeline / PresentationGuard. Real frames
// are application-owned immutable capture copies, NOT borrowed WGC pool surfaces.
// Generated frames hold only a token: no generated SRV/resource escapes the pool.
// The host retains real-frame draw dependencies through its normal D3D11 lifetime;
// generated draw dependencies must belong to the job's consumerOwner.
class ResidentDisplayFrame {
public:
    using Consumer = std::function<void(ID3D11DeviceContext*, ID3D11ShaderResourceView*)>;
    ResidentDisplayFrame() = default;
    static ResidentDisplayFrame Real(ResidentCapturePool::Frame frame) {
        if (!frame) throw std::invalid_argument("real display capture missing");
        ResidentDisplayFrame result; result.capture_ = std::move(frame); return result;
    }
    static ResidentDisplayFrame Real(ID3D11ShaderResourceView* view) {
        if (!view) throw std::invalid_argument("real display view missing");
        ResidentDisplayFrame result; result.real_ = view; return result;
    }
    static ResidentDisplayFrame Generated(ResidentPresentationPool::Lease lease) {
        if (!lease) throw std::invalid_argument("generated display lease missing");
        ResidentDisplayFrame result; result.generated_ = std::move(lease); return result;
    }
    explicit operator bool() const noexcept { return real_.Get() || bool(capture_) || bool(generated_); }
    bool IsGenerated() const noexcept { return bool(generated_); }
    // Opaque-host real frames retain the pool handle/accounting, never a bare SRV.
    bool Draw(ResidentCapturePool& captures, ResidentPresentationPool& pool,
        ID3D11DeviceContext* immediate, int64_t pair, int64_t now,
        uint64_t generation, bool enabled, const Consumer& consume) const {
        if (capture_) {
            if (!immediate || !consume) throw std::invalid_argument("display callback/context missing");
            if (capture_.Inspect().generation != generation) return false;
            return captures.Draw(capture_, consume);
        }
        return Draw(pool, immediate, pair, now, generation, enabled, consume);
    }
    // True means draw commands were submitted, NOT successful swapchain Present.
    // Commit the timeline selection only after successful swapchain presentation.
    // False never invokes consume; choose a real fallback without regressing the
    // committed content timestamp. Exceptions propagate; never replay a failed draw.
    // consume must not retain either view (including via the current DisplayCache).
    bool Draw(ResidentPresentationPool& pool, ID3D11DeviceContext* immediate,
        int64_t pair, int64_t now, uint64_t generation, bool enabled,
        const Consumer& consume) const {
        if (!immediate || !consume) throw std::invalid_argument("display callback/context missing");
        if (generated_) return pool.Present(generated_, pair, now, generation, enabled,
            [&](auto* dc, auto* view) {
                if (!GpuOrtInputs::SameObject(dc, immediate))
                    throw std::invalid_argument("display context mismatch");
                consume(dc, view);
            });
        if (!real_) return false;
        consume(immediate, real_.Get());
        return true;
    }
private:
    ResidentCapturePool::Frame capture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> real_;
    ResidentPresentationPool::Lease generated_;
};