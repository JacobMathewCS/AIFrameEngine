#pragma once
#include "resident_frame_job.h"
#include <array>
#include <thread>

// Immutable timeline token (copy the shared_ptr). Owns no GPU objects or view.
// Last-reference destruction may happen anywhere: it NEVER invokes an API or
// destroys a pending job. All GPU ownership stays in the renderer-owned pool.
class ResidentPresentationLease final {
public:
    const ResidentFrameJob::Identity& Id() const noexcept { return identity_; }
    ResidentPresentationLease(const ResidentPresentationLease&) = delete;
    ResidentPresentationLease& operator=(const ResidentPresentationLease&) = delete;
private:
    friend class ResidentPresentationPool;
    explicit ResidentPresentationLease(ResidentFrameJob::Identity identity) : identity_(identity) {}
    const ResidentFrameJob::Identity identity_;
};

// Renderer-thread-only, bounded retention. No mutex/worker mailbox here. Tokens
// may be copied by a timeline/presentation guard, but Present/Poll/Revoke and all
// job access are serialized on the constructing thread. Consumer dependencies
// must belong to the job's consumerOwner; callbacks must not retain the view.
class ResidentPresentationPool {
public:
    using Lease = std::shared_ptr<const ResidentPresentationLease>;
    using Observation = ResidentFrameJob::Observation;
    static constexpr size_t Capacity = 8;
    ResidentPresentationPool() = default;
    ResidentPresentationPool(const ResidentPresentationPool&) = delete;
    ResidentPresentationPool& operator=(const ResidentPresentationPool&) = delete;
    ~ResidentPresentationPool() {
        // Explicit revoke + drain is required, including after timeout/failure.
        for (const auto& slot : slots_) if (slot.job) std::terminate();
    }
    // Admission is transactional: no capacity/pending/stale result or exception
    // consumes the caller's unique_ptr. Caller must retire any rejected job.
    Lease Acquire(std::unique_ptr<ResidentFrameJob>& job, int64_t now, uint64_t generation, bool enabled) {
        CheckThread(); CheckIdle();
        if (!job) throw std::invalid_argument("lease job missing");
        for (auto& slot : slots_) if (!slot.job) {
            Lease token(new ResidentPresentationLease(job->Id())); // allocate before state change
            if (!job->OpenPresentation(now, generation, enabled)) return {};
            slot.token = token;
            slot.job = std::move(job); // noexcept ownership transfer, no submitted gap
            return token;
        }
        return {}; // backpressure: never evict a live/pending GPU job
    }
    bool Present(const Lease& token, int64_t pair, int64_t now, uint64_t generation,
        bool enabled, const ResidentFrameJob::Consumer& consume) {
        CheckThread(); CheckIdle();
        for (auto& slot : slots_) if (token && slot.token == token) {
            // Forbid reentrant Close/Poll from a draw callback before its fence.
            struct Guard { bool& active; ~Guard() { active = false; } } guard{presenting_};
            presenting_ = true;
            return slot.job->Present(pair, now, generation, enabled, consume);
        }
        return false; // foreign, expired, or already retired token
    }
    void Revoke(const Lease& token) {
        CheckThread(); CheckIdle();
        for (auto& slot : slots_) if (token && slot.token == token &&
            slot.job->GetStage() == ResidentFrameJob::Stage::Leased) slot.job->Cancel();
    }
    void RevokeAll() {
        CheckThread(); CheckIdle();
        for (auto& slot : slots_) if (slot.job && slot.job->GetStage() == ResidentFrameJob::Stage::Leased)
            slot.job->Cancel();
    }
    // Call every renderer tick even without drawing. Expiry/generation/disable
    // closes all affected tokens, including copies in a presentation guard.
    // No waiting, no draw replay, and no freeing on device loss.
    Observation Poll(int64_t now, uint64_t generation, bool enabled) {
        CheckThread(); CheckIdle();
        bool pending = false, lost = false;
        std::exception_ptr error;
        for (auto& slot : slots_) if (slot.job) {
            if (slot.job->GetStage() == ResidentFrameJob::Stage::Leased &&
                (slot.token.use_count() == 1 || !slot.job->Eligible(now, generation, enabled)))
                slot.job->Cancel();
            if (slot.job->GetStage() == ResidentFrameJob::Stage::Leased) { pending = true; continue; }
            try {
                const auto result = slot.job->TryRetire();
                if (result == Observation::Complete) { slot.job.reset(); slot.token.reset(); }
                else { pending = true; lost = lost || result == Observation::DeviceLost; }
            } catch (...) { pending = true; if (!error) error = std::current_exception(); }
        }
        // Device loss must not be hidden by an earlier recoverable slot error.
        if (lost) return Observation::DeviceLost;
        if (error) std::rethrow_exception(error);
        return lost ? Observation::DeviceLost : pending ? Observation::Pending : Observation::Complete;
    }
    size_t Occupied() const {
        CheckThread();
        size_t count = 0; for (const auto& slot : slots_) if (slot.job) ++count;
        return count;
    }
#ifdef AIFRAME_COMBINED_TEST_ORACLES
    void SetHooksForTest(const Lease& token, const ResidentFrameJob::TestHooks& hooks) {
        CheckThread(); CheckIdle();
        for (auto& slot : slots_) if (slot.token == token && slot.job) { slot.job->SetHooksForTest(hooks); return; }
        throw std::logic_error("test lease not found");
    }
#endif
private:
    friend class ResidentShutdown;
    friend class ResidentResultCollector;
    friend class ResidentOwnerLoop;
    void CheckThread() const {
        if (std::this_thread::get_id() != renderer_) throw std::logic_error("lease pool renderer thread required");
    }
    void CheckIdle() const {
        if (presenting_) throw std::logic_error("reentrant lease operation");
    }
    struct Slot { Lease token; std::unique_ptr<ResidentFrameJob> job; };
    const std::thread::id renderer_ = std::this_thread::get_id();
    bool presenting_ = false;
    std::array<Slot, Capacity> slots_{};
};