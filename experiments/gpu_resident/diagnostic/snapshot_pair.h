#pragma once
#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ResidentProbe {
// Single renderer thread, one instance per immutable fixture generation.
// Snapshot is a typed owning handle with Inspect(), not a WGC lease or SRV.
// All clock values are unadjusted QPC times in 100 ns units.
template<class Snapshot> class SnapshotPair final {
public:
    using Time = int64_t;
    enum class Result { Anchor, Gap, Ready, Sequence, Future, Stale, Content,
                        Missing, Expired, Verified, Lost, Invalid };
    static constexpr Time Lifetime = 2000000, MinGap = 200000;

    SnapshotPair(uint64_t generation, uint32_t width, uint32_t height)
        : generation_(generation), width_(width), height_(height) {
        if (!generation || !width || !height) throw std::invalid_argument("snapshot domain");
    }
    SnapshotPair(const SnapshotPair&) = delete;
    SnapshotPair& operator=(const SnapshotPair&) = delete;

    // Terminal, including when invoked from the preparation callback.
    void Stop() noexcept { stopped_ = true; Clear(); }

    // firstRead is sampled immediately after reading the raw timestamp, never
    // after the copy. A rejection breaks continuity; no queue of deferred offers.
    Result Receive(Snapshot next, Time stamp, Time firstRead, uint32_t marker) {
        if (stopped_) return Result::Lost;
        if (preparing_ || !Advance(firstRead) || stamp <= 0 ||
            stamp > (std::numeric_limits<Time>::max)() - Lifetime) return Fault();
        if (!next) { Stop(); return Result::Lost; }
        const auto info = next.Inspect();
        if (info.generation != generation_ || info.width != width_ || info.height != height_ ||
            info.captureTime != stamp) return Fault();

        // Burn both high-water marks even on a rejected observation. An ID is
        // decoded from this snapshot, not inferred from paint or notice times.
        const bool advances = marker > seenMarker_;
        if (advances) seenMarker_ = marker;
        if (stamp <= seen_) return Reject(Result::Sequence);
        seen_ = stamp;
        if (stamp > firstRead) return Reject(Result::Future);
        if (firstRead - stamp >= Lifetime) return Reject(Result::Stale);
        if (!advances) return Reject(Result::Content);

        const bool anchor = !last_;
        const bool ready = !anchor && stamp - lastStamp_ >= MinGap &&
                           stamp - lastStamp_ < Lifetime && firstRead - lastStamp_ < Lifetime;
        left_ = ready ? std::move(last_) : Snapshot{};
        last_ = std::move(next);
        lastStamp_ = stamp;
        return ready ? Result::Ready : anchor ? Result::Anchor : Result::Gap;
    }

    // Dry construction only. No submission in prepare. Validate provenance
    // against the actual pool there. Recheck source health and time afterward.
    // The offer is spent before any external callback, including on exceptions.
    template<class Prepare, class Healthy, class Clock>
    Result Consume(Time now, Prepare prepare, Healthy healthy, Clock clock) {
        if (stopped_) return Result::Lost;
        if (preparing_ || !Advance(now)) return Fault();
        if (!left_) return Result::Missing;
        const auto oldest = left_.Inspect().captureTime;
        const auto deadline = lastStamp_ + Lifetime;
        if (now - oldest >= Lifetime || now >= deadline) return Reject(Result::Expired);
        preparing_ = true;
        try {
            const std::array<Snapshot, 2> pair{std::move(left_), last_};
            left_ = {};
            if (!prepare(pair, deadline) || stopped_ || !healthy() || stopped_) {
                Stop(); return Result::Lost;
            }
            const auto fresh = clock();
            preparing_ = false;
            if (stopped_) return Result::Lost;
            if (!Advance(fresh)) return Fault();
            if (fresh - oldest >= Lifetime || fresh >= deadline) return Reject(Result::Expired);
            return Result::Verified;
        } catch (...) { Stop(); throw; }
    }

private:
    bool Advance(Time value) noexcept {
        if (value <= 0 || value < now_) return false;
        now_ = value;
        return true;
    }
    void Clear() noexcept { left_ = {}; last_ = {}; lastStamp_ = 0; }
    Result Reject(Result reason) noexcept { Clear(); return reason; }
    Result Fault() noexcept { Stop(); return Result::Invalid; }
    const uint64_t generation_;
    const uint32_t width_, height_;
    Snapshot left_{}, last_{};
    Time seen_ = 0, lastStamp_ = 0, now_ = 0;
    uint32_t seenMarker_ = 0;
    bool stopped_ = false, preparing_ = false;
};
}