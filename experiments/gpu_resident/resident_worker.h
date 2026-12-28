#pragma once
#include "resident_job_mailbox.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#ifdef _WIN32
#include <windows.h>
#endif

// One scheduler per mailbox/provider/session. Clock returns fresh QPC-derived
// 100ns time on the worker, must be thread-safe, and must not use the immediate
// context. Wake after successful mailbox admission. Pending polls never replay Run.
class ResidentWorker {
public:
    using Clock = std::function<int64_t()>;
    ResidentWorker(ResidentJobMailbox& mailbox, Clock clock)
        : ResidentWorker(mailbox, std::move(clock), [&mailbox](int64_t now) { return mailbox.WorkerStep(now); }) {}
    ResidentWorker(const ResidentWorker&) = delete;
    ResidentWorker& operator=(const ResidentWorker&) = delete;
    ~ResidentWorker() { if (thread_.joinable()) std::terminate(); }
    void Wake() {
        CheckRenderer();
        { std::lock_guard<std::mutex> lock(mutex_);
          if (stop_ || exited_) throw std::logic_error("resident worker stopped");
          wake_ = true; }
        Notify();
    }
    void RequestStop() {
        CheckRenderer();
        mailbox_.RequestStop(); // invalidate claimed work before scheduler exit
        { std::lock_guard<std::mutex> lock(mutex_); stop_ = true; }
        Notify(); // wakes both idle and pending waits
    }
    // Never join an active inference callback. Once exit is reported, join still
    // synchronizes thread epilogue; it is not a hard real-time latency guarantee.
    bool TryJoin() {
        CheckRenderer();
        if (!exited_.load(std::memory_order_acquire)) return false;
        if (thread_.joinable()) thread_.join();
        return true;
    }
    std::exception_ptr Error() const {
        std::lock_guard<std::mutex> lock(mutex_); return error_;
    }
#ifdef AIFRAME_COMBINED_TEST_ORACLES
    using TestStep = std::function<ResidentJobMailbox::Step(int64_t)>;
    ResidentWorker(ResidentJobMailbox& mailbox, Clock clock, TestStep step, bool)
        : ResidentWorker(mailbox, std::move(clock), std::move(step)) {}
#endif
private:
    friend class ResidentShutdown;
    friend class ResidentAdmission;
    friend class ResidentOwnerLoop;
    // Renderer never waits for inference. Holding this gate excludes the entire
    // worker step (Run, continuation, and exception recovery), not just mailbox
    // extraction. The caller must hold it through all retirement submissions.
    template<class Action> bool TryRendererStep(Action&& action) {
        CheckRenderer();
        if (rendererStep_) throw std::logic_error("reentrant resident queue access");
        std::unique_lock<std::mutex> lock(submissionMutex_, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        struct Guard { bool& active; ~Guard() { active = false; } } guard{rendererStep_};
        rendererStep_ = true;
        action();
        return true;
    }
    using StepFunction = std::function<ResidentJobMailbox::Step(int64_t)>;
    ResidentWorker(ResidentJobMailbox& mailbox, Clock clock, StepFunction step)
        : mailbox_(mailbox), clock_(std::move(clock)), step_(std::move(step)) {
        if (!clock_ || !step_) throw std::invalid_argument("resident worker callbacks missing");
        thread_ = std::thread([this] { Loop(); });
    }
    void CheckRenderer() const {
        if (std::this_thread::get_id() != renderer_) throw std::logic_error("worker renderer thread required");
    }
    // A 1 ms condition-variable timeout can cost a full scheduler tick for
    // EACH pending stage. Use an interruptible one-shot only between polls;
    // neither handle signals GPU completion. Lifetime spans worker join.
#if defined(_WIN32) && defined(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)
    struct PendingWait {
        const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE);
        const HANDLE interrupt = timer ? CreateEventW(nullptr, FALSE, FALSE, nullptr) : nullptr;
        ~PendingWait() {
            if (interrupt) CloseHandle(interrupt);
            if (timer) CloseHandle(timer);
        }
    } wait_;
#endif
    void Notify() noexcept {
#if defined(_WIN32) && defined(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)
        if (wait_.interrupt) SetEvent(wait_.interrupt);
#endif
        cv_.notify_one();
    }
    void WaitPending(std::unique_lock<std::mutex>& lock) {
        if (stop_ || wake_) return;
#if defined(_WIN32) && defined(CREATE_WAITABLE_TIMER_HIGH_RESOLUTION)
        // Clear stale notifications under the same lock as the predicates.
        // A notification after unlock remains signaled until consumed.
        LARGE_INTEGER due{};
        due.QuadPart = -10000; // relative 1 ms in 100 ns units
        if (wait_.interrupt && ResetEvent(wait_.interrupt) &&
            SetWaitableTimer(wait_.timer, &due, 0, nullptr, nullptr, FALSE)) {
            const HANDLE handles[] = {wait_.interrupt, wait_.timer};
            lock.unlock();
            const auto result = WaitForMultipleObjects(2, handles, FALSE, 16);
            lock.lock();
            if (result == WAIT_OBJECT_0 || result == WAIT_OBJECT_0 + 1 || result == WAIT_TIMEOUT) return;
        }
#endif
        cv_.wait_for(lock, std::chrono::milliseconds(1), [&] { return stop_ || wake_; });
    }
    void Loop() noexcept {
        try {
            bool pending = false;
            for (;;) {
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    if (pending) WaitPending(lock);
                    else cv_.wait(lock, [&] { return stop_ || wake_; });
                    if (stop_) break;
                    wake_ = false;
                }
                {
                    std::lock_guard<std::mutex> submission(submissionMutex_);
                    // Stop may arrive while waiting for a renderer retirement pass.
                    { std::lock_guard<std::mutex> lock(mutex_); if (stop_) break; }
                    pending = step_(clock_()) == ResidentJobMailbox::Step::Pending;
                }
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(mutex_);
            error_ = std::current_exception(); stop_ = true;
        }
        // Step has returned ownership to the mailbox, including exceptional work.
        exited_.store(true, std::memory_order_release);
    }
    const std::thread::id renderer_ = std::this_thread::get_id();
    ResidentJobMailbox& mailbox_;
    Clock clock_;
    StepFunction step_;
    mutable std::mutex mutex_;
    std::mutex submissionMutex_;
    bool rendererStep_ = false; // renderer-thread-only reentrancy check
    std::condition_variable cv_;
    bool stop_ = false, wake_ = false;
    std::exception_ptr error_;
    std::atomic<bool> exited_{false};
    std::thread thread_;
};