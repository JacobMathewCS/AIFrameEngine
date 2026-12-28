#pragma once
#include "resident_frame_job.h"
#include <mutex>
#include <thread>

// One job total across queued/working/returned states, not one slot per state.
// One producer and one permanently bound inference worker for the mailbox lifetime.
// No job overwrite, detached work, GPU wait or API call while holding mutex_.
// Renderer owns admission/control/extraction. Worker owns SubmitInference/Advance.
// Caller must join the worker and extract/retire all work before destruction.
class ResidentJobMailbox {
public:
    enum class State { Empty, Queued, Working, Returned };
    enum class Outcome { None, Ready, Rejected, Failed };
    enum class Step { Idle, Pending, Returned };
    struct Snapshot { State state; Outcome outcome; bool stopped; bool stepping; };
    ResidentJobMailbox(uint64_t generation, bool enabled) : generation_(generation), enabled_(enabled) {
        if (!generation) throw std::invalid_argument("mailbox generation missing");
    }
    ResidentJobMailbox(const ResidentJobMailbox&) = delete;
    ResidentJobMailbox& operator=(const ResidentJobMailbox&) = delete;
    ~ResidentJobMailbox() {
        // Destruction is not synchronization; the caller must already have joined.
        if (job_ || stepping_ || state_ != State::Empty) std::terminate();
    }
    bool TrySubmit(std::unique_ptr<ResidentFrameJob>& job, int64_t now) {
        CheckRenderer();
        if (!job || job->GetStage() != ResidentFrameJob::Stage::ProducerSubmitted)
            throw std::invalid_argument("mailbox requires submitted producer");
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || !enabled_ || state_ != State::Empty || !Eligible(*job, now)) return false;
        job_ = std::move(job);
        state_ = State::Queued;
        return true;
    }
    // Monotonic generation; disable/re-enable changes invalidate work even when
    // generation is unchanged. Already-running GPU work is not cancelled.
    void Configure(uint64_t generation, bool enabled) {
        CheckRenderer();
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopped_ || !generation || generation < generation_)
            throw std::logic_error("mailbox configuration unavailable");
        if (generation == generation_ && enabled == enabled_) return;
        generation_ = generation; enabled_ = enabled;
        InvalidateLocked();
    }
    void RequestStop() {
        CheckRenderer();
        std::lock_guard<std::mutex> lock(mutex_);
        stopped_ = true;
        InvalidateLocked();
    }
    // Transfers every outcome, including failures. Never destroys destination
    // contents. Renderer must recheck pair/deadline before lease acquisition.
    // WorkerStep's timestamp is a snapshot, not an end-of-inference clock read.
    bool TryTake(std::unique_ptr<ResidentFrameJob>& destination, Outcome& outcome, std::exception_ptr& error) {
        CheckRenderer();
        if (destination) throw std::invalid_argument("mailbox destination occupied");
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != State::Returned) return false;
        destination = std::move(job_);
        outcome = outcome_; error = error_;
        error_ = {}; outcome_ = Outcome::None; state_ = State::Empty;
        return true;
    }
    Snapshot Inspect() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {state_, outcome_, stopped_, stepping_};
    }
    // A scheduler calls this on the same worker for each tick. No hidden thread
    // or spin loop. A pending GPU result requires a later tick, not another Run.
    Step WorkerStep(int64_t now) {
        return Tick(now, [](ResidentFrameJob& job) { job.SubmitInference(); });
    }
#ifdef AIFRAME_COMBINED_TEST_ORACLES
    template<class Writer> Step WorkerStepForTest(int64_t now, Writer&& writer) {
        return Tick(now, [&](ResidentFrameJob& job) { job.SubmitForTest(std::forward<Writer>(writer)); });
    }
#endif
private:
    friend class ResidentShutdown;
    friend class ResidentResultCollector;
    friend class ResidentAdmission;
    bool Eligible(const ResidentFrameJob& job, int64_t now) const noexcept {
        const auto& id = job.Id();
        return !stopped_ && enabled_ && id.generation == generation_ && now >= id.captureTime && now < id.deadline;
    }
    void CheckRenderer() const {
        if (std::this_thread::get_id() != renderer_) throw std::logic_error("mailbox renderer thread required");
    }
    void InvalidateLocked() {
        if (stepping_) { invalidated_ = true; return; } // worker exclusively owns local job
        if (!job_) return;
        job_->Cancel(); // state-only, never touches an API or frees resources
        if (outcome_ != Outcome::Failed) outcome_ = Outcome::Rejected;
        state_ = State::Returned;
    }
    template<class Submit> Step Tick(int64_t now, Submit&& submit) {
        std::unique_ptr<ResidentFrameJob> local;
        uint64_t generation = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto thread = std::this_thread::get_id();
            if (thread == renderer_ || (worker_ != std::thread::id{} && worker_ != thread) || stepping_)
                throw std::logic_error("mailbox single worker required");
            worker_ = thread;
            if (state_ != State::Queued && state_ != State::Working) return Step::Idle;
            if (!Eligible(*job_, now)) {
                InvalidateLocked();
                return Step::Returned;
            }
            generation = generation_;
            state_ = State::Working; stepping_ = true; invalidated_ = false;
            local = std::move(job_);
        }
        Outcome outcome = Outcome::None;
        std::exception_ptr error;
        try {
            if (local->GetStage() == ResidentFrameJob::Stage::ProducerSubmitted) submit(*local);
            const auto progress = local->Advance(now, generation, true);
            if (progress == ResidentFrameJob::Progress::Ready) outcome = Outcome::Ready;
            else if (progress == ResidentFrameJob::Progress::Rejected) outcome = Outcome::Rejected;
        } catch (...) {
            error = std::current_exception();
            local->Cancel(); // leaves Failed state intact; no GPU retirement here
            outcome = Outcome::Failed;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (invalidated_ || !Eligible(*local, now)) {
                local->Cancel();
                if (outcome != Outcome::Failed) outcome = Outcome::Rejected;
            }
            job_ = std::move(local); error_ = error; outcome_ = outcome;
            stepping_ = false; invalidated_ = false;
            state_ = outcome == Outcome::None ? State::Working : State::Returned;
        }
        return outcome == Outcome::None ? Step::Pending : Step::Returned;
    }
    const std::thread::id renderer_ = std::this_thread::get_id();
    std::thread::id worker_;
    mutable std::mutex mutex_;
    std::unique_ptr<ResidentFrameJob> job_;
    uint64_t generation_;
    bool enabled_, stopped_ = false, stepping_ = false, invalidated_ = false;
    State state_ = State::Empty;
    Outcome outcome_ = Outcome::None;
    std::exception_ptr error_;
};