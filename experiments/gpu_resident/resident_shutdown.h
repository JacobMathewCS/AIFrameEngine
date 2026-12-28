#pragma once
#include "resident_worker.h"
#include "resident_presentation_pool.h"
#include "resident_retirement_queue.h"

// Renderer-only shutdown protocol over one ownership domain. All references must
// outlive this object. Stop creating jobs before Begin; local is the ONLY caller-
// owned submitted/rejected job, with every other job in mailbox/pool/retirement.
// Never mutate these owners or schedule work after Begin except through Poll.
// Complete covers this domain only, not other users of the provider/session.
class ResidentShutdown {
public:
    enum class Status { WaitingWorker, Draining, TimedOut, RetryError, DeviceLost, Complete };
    ResidentShutdown(ResidentJobMailbox& mailbox, ResidentWorker& worker,
        ResidentPresentationPool& pool, ResidentRetirementQueue& retirement,
        std::unique_ptr<ResidentFrameJob>& local)
        : mailbox_(mailbox), worker_(worker), pool_(pool), retirement_(retirement), local_(local) {
        if (&worker_.mailbox_ != &mailbox_) throw std::invalid_argument("shutdown worker mailbox mismatch");
        worker_.CheckRenderer(); mailbox_.CheckRenderer();
        pool_.CheckThread(); retirement_.CheckThread();
    }
    ResidentShutdown(const ResidentShutdown&) = delete;
    ResidentShutdown& operator=(const ResidentShutdown&) = delete;
    ~ResidentShutdown() { if (begun_ && !complete_) std::terminate(); }
    void Begin() {
        CheckRenderer();
        // Reject callback reentrancy BEFORE closing admission or stopping the worker.
        pool_.CheckIdle();
        if (beginComplete_) return;
        // Once mutation starts, a failure still requires retry/drain, never teardown.
        begun_ = true;
        worker_.RequestStop();
#ifdef AIFRAME_COMBINED_TEST_ORACLES
        if (beginHook_) beginHook_();
#endif
        pool_.RevokeAll();
        if (local_ && local_->GetStage() != ResidentFrameJob::Stage::Published &&
            local_->GetStage() != ResidentFrameJob::Stage::Retired) local_->Cancel();
        beginComplete_ = true;
    }
    // budgetExpired is diagnostic only; it does not cancel GPU work, release an
    // owner, detach a thread or authorize provider/session teardown. No GPU waits.
    Status Poll(bool budgetExpired = false) {
        CheckRenderer();
        pool_.CheckIdle();
        if (!begun_) throw std::logic_error("shutdown not begun");
        if (complete_) return Status::Complete;
        if (!beginComplete_) {
            try { Begin(); }
            catch (...) { Remember(std::current_exception()); return Status::RetryError; }
        }
        const bool joined = worker_.TryJoin();
        if (auto error = worker_.Error()) Remember(error);
        // Terminal quarantine: do not retry APIs on a device already observed lost.
        // Keep the whole domain alive. Host must use a process-level fatal/restart
        // policy; no destructor bypass or in-process device recreation is provided.
        if (lost_) return Status::DeviceLost;
        // No retirement submissions while the lifetime-bound worker is active.
        if (!joined) return budgetExpired ? Status::TimedOut : Status::WaitingWorker;
        bool retryError = false;
        auto attempt = [&](auto&& action) {
            try { if (action() == ResidentFrameJob::Observation::DeviceLost) lost_ = true; }
            catch (...) { retryError = true; Remember(std::current_exception()); }
        };
        attempt([&] { return retirement_.Poll(); });
        if (!lost_) attempt([&] { return pool_.Poll(0, 0, false); });
        if (!lost_ && local_) attempt([&] {
            const auto result = local_->TryRetire();
            if (result == ResidentFrameJob::Observation::Complete) local_.reset();
            return result;
        });
        // Only collect after the actual join. A full retirement queue cannot lose
        // the result: local remains occupied, or the mailbox keeps its returned job.
        if (!lost_) {
            if (local_) retirement_.TryAdopt(local_);
            if (!local_) {
                ResidentJobMailbox::Outcome outcome;
                std::exception_ptr error;
                if (mailbox_.TryTake(local_, outcome, error)) {
                    if (error) Remember(error);
                    local_->Cancel();
                    retirement_.TryAdopt(local_);
                }
            }
        }
        const auto snapshot = mailbox_.Inspect();
        const bool empty = snapshot.state == ResidentJobMailbox::State::Empty && !snapshot.stepping &&
            !local_ && pool_.Occupied() == 0 && retirement_.Occupied() == 0;
        const auto status = Classify(lost_, retryError, joined, empty, budgetExpired);
        complete_ = status == Status::Complete;
        return status;
    }
    std::exception_ptr Error() const { CheckRenderer(); return error_; }
#ifdef AIFRAME_COMBINED_TEST_ORACLES
    void SetBeginHookForTest(std::function<void()> hook) {
        CheckRenderer(); pool_.CheckIdle(); beginHook_ = std::move(hook);
    }
#endif
    // Pure policy seam: device-loss classification tests do not claim actual GPU
    // removal/recovery. Errors are reported for this poll; first exception persists.
    static Status Classify(bool lost, bool error, bool joined, bool empty, bool expired) noexcept {
        if (lost) return Status::DeviceLost;
        if (error) return Status::RetryError;
        if (joined && empty) return Status::Complete;
        if (expired) return Status::TimedOut;
        return joined ? Status::Draining : Status::WaitingWorker;
    }
private:
    void CheckRenderer() const {
        if (std::this_thread::get_id() != renderer_) throw std::logic_error("shutdown renderer thread required");
    }
    void Remember(std::exception_ptr error) { if (!error_) error_ = error; }
    const std::thread::id renderer_ = std::this_thread::get_id();
    ResidentJobMailbox& mailbox_;
    ResidentWorker& worker_;
    ResidentPresentationPool& pool_;
    ResidentRetirementQueue& retirement_;
    std::unique_ptr<ResidentFrameJob>& local_;
    bool begun_ = false, beginComplete_ = false, complete_ = false, lost_ = false;
    std::exception_ptr error_;
#ifdef AIFRAME_COMBINED_TEST_ORACLES
    std::function<void()> beginHook_;
#endif
};