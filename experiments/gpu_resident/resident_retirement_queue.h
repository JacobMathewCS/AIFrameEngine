#pragma once
#include "resident_frame_job.h"
#include <array>
#include <thread>

// Renderer-only bounded holding area for rejected/failed/unused jobs. Must be
// drained alongside the presentation pool before provider/session teardown.
// A full queue leaves ownership with the caller: stop admission, never drop work.
class ResidentRetirementQueue {
public:
    using Observation = ResidentFrameJob::Observation;
    static constexpr size_t Capacity = 4;
    ResidentRetirementQueue() = default;
    ResidentRetirementQueue(const ResidentRetirementQueue&) = delete;
    ResidentRetirementQueue& operator=(const ResidentRetirementQueue&) = delete;
    ~ResidentRetirementQueue() {
        for (const auto& job : jobs_) if (job) std::terminate();
    }
    bool TryAdopt(std::unique_ptr<ResidentFrameJob>& job) {
        CheckThread();
        if (!job || job->GetStage() == ResidentFrameJob::Stage::Leased)
            throw std::invalid_argument("retirement job unavailable");
        for (auto& slot : jobs_) if (!slot) {
            if (job->GetStage() != ResidentFrameJob::Stage::Published &&
                job->GetStage() != ResidentFrameJob::Stage::Retired) job->Cancel();
            slot = std::move(job);
            return true;
        }
        return false;
    }
    Observation Poll() {
        CheckThread();
        bool pending = false, lost = false;
        // Isolate recovery exceptions so one failed signal does not starve other
        // retirees. Report the first error after observing all occupied slots.
        std::exception_ptr error;
        for (auto& job : jobs_) if (job) {
            try {
                const auto result = job->TryRetire();
                if (result == Observation::Complete) job.reset();
                else { pending = true; lost = lost || result == Observation::DeviceLost; }
            } catch (...) { pending = true; if (!error) error = std::current_exception(); }
        }
        // Device loss takes precedence over a recoverable error in another slot.
        if (lost) return Observation::DeviceLost;
        if (error) std::rethrow_exception(error);
        return lost ? Observation::DeviceLost : pending ? Observation::Pending : Observation::Complete;
    }
    size_t Occupied() const {
        CheckThread(); size_t count = 0; for (const auto& job : jobs_) if (job) ++count; return count;
    }
#ifdef AIFRAME_COMBINED_TEST_ORACLES
    void ResetHooksForTest() {
        CheckThread(); for (auto& job : jobs_) if (job) job->SetHooksForTest({});
    }
#endif
private:
    friend class ResidentShutdown;
    friend class ResidentResultCollector;
    void CheckThread() const {
        if (std::this_thread::get_id() != renderer_) throw std::logic_error("retirement renderer thread required");
    }
    const std::thread::id renderer_ = std::this_thread::get_id();
    std::array<std::unique_ptr<ResidentFrameJob>, Capacity> jobs_{};
};