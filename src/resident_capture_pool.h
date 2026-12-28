#pragma once
#include <cstdint>
#include <functional>
#include <memory>

struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct ID3D11ShaderResourceView;

// Renderer-only immutable GPU snapshots. No texture/view escapes the handle.
// This is not a WGC acquisition wrapper: the caller must order source production
// on this same immediate context and retain the source's acquisition owner.
class ResidentCapturePool final {
    friend class ResidentCaptureBridge;
    struct Record;
public:
    struct Info {
        uint64_t generation = 0;
        int64_t captureTime = 0;
        uint32_t width = 0, height = 0;
    };
    class Frame {
    public:
        Frame() = default;
        explicit operator bool() const noexcept { return bool(record_); }
        Info Inspect() const noexcept;
    private:
        friend class ResidentCapturePool;
        friend class ResidentCaptureBridge;
        std::shared_ptr<Record> record_;
    };
    struct Config {
        uint64_t generation = 0, totalBytes = 0, perFrameBytes = 0;
        uint32_t maxFrames = 0, maxWidth = 0, maxHeight = 0;
        int64_t drainBudget100ns = 0;
        // Explicit accounting allowance, not measured VRAM. Must include texture
        // allocation/alignment, view/query/driver overhead and retained source.
        // Pressure returns whether the proposed TOTAL retained charge is allowed.
        std::function<bool(uint64_t)> pressure;
    };
    struct Crop { uint32_t x, y, width, height; };
    struct Usage { uint64_t bytes; uint32_t frames; bool draining, released; };
    using Consumer = std::function<void(ID3D11DeviceContext*, ID3D11ShaderResourceView*)>;
    // drawDependencies must own every resource used by Consumer callbacks. Keep
    // this pool through drain/release BEFORE replacing those resources/windows.
    ResidentCapturePool(ID3D11DeviceContext* immediate, Config config,
        std::shared_ptr<void> drawDependencies);
    ~ResidentCapturePool() noexcept;
    ResidentCapturePool(const ResidentCapturePool&) = delete;
    ResidentCapturePool& operator=(const ResidentCapturePool&) = delete;
    // Empty on pressure/capacity denial, stale timestamp or a draining pool.
    // Source acquisition owner is held until observed GPU completion. Never pass
    // a token that does not actually keep that source/acquisition alive.
    Frame Copy(ID3D11Texture2D* source, std::shared_ptr<void> sourceOwner,
        Crop crop, int64_t captureTime);
    // Callback-only access: may read, never mutate/retain/rebind the source for
    // writes. False means no callback. Exceptions propagate after fencing use.
    // This is a submitted draw, NOT successful swapchain presentation.
    bool Draw(const Frame& frame, const Consumer& consume);
    // Nonblocking completion polling; never releases pending GPU work. Dropped
    // handles are reclaimed only after completion. Begin revokes all Draw/Copy.
    void Poll();
    void Begin();
    bool Release();
    Usage Inspect() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};