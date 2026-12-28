#pragma once
#include "resident_job_mailbox.h"
#include "resident_retirement_queue.h"
#include <condition_variable>
#include <future>

// Deterministic test scheduler: one persistent worker, no GPU APIs on renderer's
// immediate context. Bounded future waits fail fast instead of hanging CTest.
class MailboxTestWorker {
public:
    MailboxTestWorker() : thread_([this] {
        for (;;) {
            std::function<void()> task;
            { std::unique_lock<std::mutex> lock(mutex_);
              cv_.wait(lock, [&] { return stop_ || bool(task_); });
              if (stop_) return;
              task = std::move(task_); }
            task();
        }
    }) {}
    ~MailboxTestWorker() {
        { std::lock_guard<std::mutex> lock(mutex_); stop_ = true; }
        cv_.notify_one(); thread_.join();
    }
    std::future<void> Begin(std::function<void()> task) {
        auto packaged = std::make_shared<std::packaged_task<void()>>(std::move(task));
        auto future = packaged->get_future();
        { std::lock_guard<std::mutex> lock(mutex_);
          if (task_) throw std::logic_error("test scheduler full");
          task_ = [packaged] { (*packaged)(); }; }
        cv_.notify_one(); return future;
    }
    static void Finish(std::future<void>& future) {
        if (future.wait_for(std::chrono::seconds(30)) != std::future_status::ready) std::terminate();
        future.get();
    }
    void Run(std::function<void()> task) { auto future = Begin(std::move(task)); Finish(future); }
private:
    std::mutex mutex_;
    std::condition_variable cv_;
    std::function<void()> task_;
    bool stop_ = false;
    std::thread thread_;
};
struct MailboxCleanup {
    ResidentJobMailbox& mailbox;
    ~MailboxCleanup() {
        try {
            mailbox.RequestStop();
            std::unique_ptr<ResidentFrameJob> job;
            ResidentJobMailbox::Outcome outcome; std::exception_ptr error;
            if (mailbox.TryTake(job, outcome, error)) {
                job->SetHooksForTest({}); job->Cancel(); RetireFrameJob(*job);
            }
        } catch (...) { std::terminate(); }
    }
};
static void DrainRetirementQueue(ResidentRetirementQueue& queue) {
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        const auto result = queue.Poll();
        if (result == GpuOrtInputs::Observation::Complete) return;
        if (result == GpuOrtInputs::Observation::DeviceLost ||
            std::chrono::steady_clock::now() - start > std::chrono::seconds(30)) std::terminate();
        Sleep(1);
    }
}
struct RetirementCleanup {
    ResidentRetirementQueue& queue;
    ~RetirementCleanup() { try { queue.ResetHooksForTest(); DrainRetirementQueue(queue); } catch (...) { std::terminate(); } }
};
static std::unique_ptr<ResidentFrameJob> MailboxProducer(ID3D11Device* device,
    ID3D11DeviceContext* immediate, const std::shared_ptr<GpuProviderContext>& context,
    Pair& pair, std::weak_ptr<JobTestResources>& weak, int64_t id = 41) {
    auto resources = std::make_shared<JobTestResources>(context->Device(), device); weak = resources;
    auto job = ResidentFrameJob::CreateForTest(context, immediate, pair.Captures(),
        {id, 100, 200, 7, SW, SH}, resources);
    try { job->SubmitProducer(); }
    catch (...) { job->Cancel(); RetireFrameJob(*job); throw; }
    return job;
}

static void ResidentMailboxTests(ID3D11Device* device, ID3D11DeviceContext* immediate,
    const std::shared_ptr<GpuProviderContext>& context) {
    using Mailbox = ResidentJobMailbox;
    using Outcome = Mailbox::Outcome;
    using State = Mailbox::State;
    using Step = Mailbox::Step;
    Pair pair(device, 1);
    const auto expected = ReconstructReference(device, immediate, pair, Fields(2));
    unsigned cases = 0;
    // Successful renderer->worker->renderer->lease transfer, nonfinite rejection,
    // callback/signal failures, expiry, queued stop and pending invalidation.
    for (unsigned mode = 0; mode < 10; ++mode) {
        Mailbox mailbox(7, true); MailboxCleanup cleanup{mailbox}; MailboxTestWorker worker;
        std::weak_ptr<JobTestResources> weak;
        auto job = MailboxProducer(device, immediate, context, pair, weak);
        if (mode == 3) { ResidentFrameJob::TestHooks hooks; hooks.outputSignal = FailSignal; job->SetHooksForTest(hooks); }
        Require(mailbox.TrySubmit(job, 150) && !job, "mailbox ownership transfer");
        Reject([&] { mailbox.WorkerStep(150); }); // renderer cannot run inference
        unsigned runs = 0;
        const auto write = [&](auto*, auto* fields, auto* queue) {
            ++runs;
            Reject([&] { mailbox.WorkerStep(150); }); // no reentrant worker call
            weak.lock()->writer.Execute(fields, queue, 921599, mode == 1 ? 0x7fc00000u : 0x3f000000u);
            if (mode == 2) throw std::runtime_error("mailbox writer failure");
        };
        if (mode == 5) mailbox.RequestStop();
        {
            JobQueueGate gate(*context);
            worker.Run([&] { mailbox.WorkerStepForTest(mode == 4 ? 200 : 150, write); });
            if (mode <= 1 || mode >= 6) {
                Require(mailbox.Inspect().state == State::Working && !weak.expired(), "pending mailbox owner");
                worker.Run([&] { Require(mailbox.WorkerStepForTest(150, write) == Step::Pending, "pending mailbox polling"); });
            }
            if (mode == 6) mailbox.RequestStop();
            if (mode == 7) mailbox.Configure(8, true);
            if (mode == 8) { mailbox.Configure(7, false); mailbox.Configure(7, true); }
            if (mode == 9) worker.Run([&] {
                Require(mailbox.WorkerStepForTest(200, write) == Step::Returned, "pending expiry not returned");
            });
            if (mode >= 2) {
                std::unique_ptr<ResidentFrameJob> returned; Outcome outcome = Outcome::None; std::exception_ptr error;
                Require(mailbox.TryTake(returned, outcome, error), "mailbox rejection not returned");
                FrameJobCleanup returnedCleanup{*returned};
                Require(outcome == (mode <= 3 ? Outcome::Failed : Outcome::Rejected), "mailbox outcome mismatch");
                Require(bool(error) == (mode <= 3), "mailbox error lost");
                returned->SetHooksForTest({});
                Require(returned->TryRetire() == GpuOrtInputs::Observation::Pending && !weak.expired(),
                    "returned pending job freed");
                gate.Open(); RetireFrameJob(*returned);
                Require(weak.expired() && runs == (mode == 4 || mode == 5 ? 0u : 1u), "mailbox rejection replay/leak");
                ++cases; continue;
            }
            gate.Open();
        }
        Drain(*context);
        worker.Run([&] { mailbox.WorkerStepForTest(150, write); });
        Drain(*context);
        worker.Run([&] { mailbox.WorkerStepForTest(150, write); });
        std::unique_ptr<ResidentFrameJob> returned; Outcome outcome = Outcome::None; std::exception_ptr error;
        Require(mailbox.TryTake(returned, outcome, error) && !error, "mailbox result transfer");
        if (mode == 1) {
            FrameJobCleanup returnedCleanup{*returned};
            Require(outcome == Outcome::Rejected, "nonfinite mailbox accepted"); RetireFrameJob(*returned);
        } else {
            ResidentPresentationPool pool; PresentationCleanup poolCleanup{pool, {}};
            Require(outcome == Outcome::Ready, "ready mailbox rejected");
            auto token = pool.Acquire(returned, 150, 7, true);
            Require(token && !returned, "mailbox to lease transfer");
            Require(pool.Present(token, 41, 150, 7, true,
                [&](auto* dc, auto* view) { weak.lock()->draw.Execute(dc, view); }), "mailbox lease draw");
            Require(ComparePixels(weak.lock()->draw.Read(immediate), expected) <= 1, "mailbox pipeline parity");
            pool.RevokeAll(); DrainPresentationPool(pool);
        }
        Require(weak.expired() && runs == 1 && mailbox.Inspect().state == State::Empty, "mailbox result leak/replay");
        ++cases;
    }
    // Control changes while a worker callback is actually executing. A latched
    // invalidation survives disable/re-enable with the same generation (no ABA).
    for (unsigned mode = 0; mode < 3; ++mode) {
        Mailbox mailbox(7, true); MailboxCleanup cleanup{mailbox}; MailboxTestWorker worker;
        std::weak_ptr<JobTestResources> weak;
        auto job = MailboxProducer(device, immediate, context, pair, weak);
        Require(mailbox.TrySubmit(job, 150), "racing mailbox admission");
        std::promise<void> entered, release;
        auto enteredFuture = entered.get_future(); auto released = release.get_future().share();
        struct Release { std::promise<void>& promise; ~Release() { try { promise.set_value(); } catch (...) {} } } unblock{release};
        unsigned runs = 0;
        auto future = worker.Begin([&] {
            mailbox.WorkerStepForTest(150, [&](auto*, auto* fields, auto* queue) {
                ++runs; entered.set_value();
                if (released.wait_for(std::chrono::seconds(30)) != std::future_status::ready) std::terminate();
                weak.lock()->writer.Execute(fields, queue, 921599, 0x3f000000u);
            });
        });
        MailboxTestWorker::Finish(enteredFuture);
        Require(mailbox.Inspect().stepping && !weak.expired(), "worker local owner missing");
        if (mode == 0) mailbox.RequestStop();
        if (mode == 1) mailbox.Configure(8, true);
        if (mode == 2) { mailbox.Configure(7, false); mailbox.Configure(7, true); }
        std::unique_ptr<ResidentFrameJob> returned; Outcome outcome = Outcome::None; std::exception_ptr error;
        Require(!mailbox.TryTake(returned, outcome, error), "renderer stole working job");
        release.set_value(); MailboxTestWorker::Finish(future);
        Require(mailbox.TryTake(returned, outcome, error) && outcome == Outcome::Rejected && runs == 1,
            "inflight control not rejected");
        FrameJobCleanup returnedCleanup{*returned}; RetireFrameJob(*returned);
        Require(weak.expired(), "inflight control leaked"); ++cases;
    }
    // Admission backpressure preserves both jobs; extraction cannot overwrite a
    // destination. A second simultaneous worker is rejected, stop is permanent.
    {
        Mailbox mailbox(7, true); MailboxCleanup cleanup{mailbox}; MailboxTestWorker worker, intruder;
        std::weak_ptr<JobTestResources> firstWeak, secondWeak;
        auto first = MailboxProducer(device, immediate, context, pair, firstWeak);
        auto second = MailboxProducer(device, immediate, context, pair, secondWeak, 42);
        FrameJobCleanup secondCleanup{*second};
        Require(mailbox.TrySubmit(first, 150) && !mailbox.TrySubmit(second, 150) && second, "mailbox overwrite");
        Outcome outcome = Outcome::None; std::exception_ptr error;
        Reject([&] { mailbox.TryTake(second, outcome, error); });
        mailbox.RequestStop();
        worker.Run([&] { Require(mailbox.WorkerStep(150) == Step::Idle, "stopped mailbox ran"); });
        intruder.Run([&] { Reject([&] { mailbox.WorkerStep(150); }); Reject([&] { mailbox.RequestStop(); }); });
        Reject([&] { mailbox.Configure(8, true); });
        Require(!mailbox.TrySubmit(second, 150), "stopped mailbox admitted");
        second->Cancel(); RetireFrameJob(*second); ++cases;
    }
    // Admission rejects stale/early/expired/disabled work without changing its
    // owner or stage. Boundary capture time is inclusive; deadline is exclusive.
    {
        Mailbox mailbox(7, false); MailboxCleanup cleanup{mailbox};
        std::weak_ptr<JobTestResources> weak;
        auto job = MailboxProducer(device, immediate, context, pair, weak);
        auto* original = job.get();
        Require(!mailbox.TrySubmit(job, 150), "disabled admission");
        mailbox.Configure(7, true);
        Require(!mailbox.TrySubmit(job, 99) && !mailbox.TrySubmit(job, 200), "admission time bounds");
        Require(job.get() == original && job->GetStage() == ResidentFrameJob::Stage::ProducerSubmitted,
            "rejected admission mutated owner");
        Require(mailbox.TrySubmit(job, 100), "capture boundary admission");
        mailbox.Configure(8, true);
        Outcome outcome = Outcome::None; std::exception_ptr error;
        Require(mailbox.TryTake(job, outcome, error) && outcome == Outcome::Rejected, "queued generation invalidation");
        FrameJobCleanup jobCleanup{*job}; RetireFrameJob(*job);
        std::weak_ptr<JobTestResources> staleWeak;
        auto stale = MailboxProducer(device, immediate, context, pair, staleWeak);
        FrameJobCleanup staleCleanup{*stale};
        Require(!mailbox.TrySubmit(stale, 150) && stale, "stale generation admission");
        Reject([&] { mailbox.Configure(7, true); });
        stale->Cancel(); RetireFrameJob(*stale); ++cases;
    }
    // A completed result still occupies the slot. Control changes invalidate it
    // before extraction; no-op configuration does not. Empty slots can be reused.
    for (unsigned mode = 0; mode < 3; ++mode) {
        Mailbox mailbox(7, true); MailboxCleanup cleanup{mailbox}; MailboxTestWorker worker;
        std::weak_ptr<JobTestResources> weak, extraWeak;
        auto job = MailboxProducer(device, immediate, context, pair, weak);
        auto extra = MailboxProducer(device, immediate, context, pair, extraWeak, 42);
        Require(mailbox.TrySubmit(job, 150), "returned control admission");
        unsigned runs = 0;
        const auto write = [&](auto*, auto* fields, auto* gpuQueue) {
            ++runs; weak.lock()->writer.Execute(fields, gpuQueue, 921599, 0x3f000000u);
        };
        worker.Run([&] { mailbox.WorkerStepForTest(150, write); }); Drain(*context);
        worker.Run([&] { mailbox.WorkerStepForTest(150, write); }); Drain(*context);
        worker.Run([&] { mailbox.WorkerStepForTest(150, write); });
        Require(mailbox.Inspect().outcome == Outcome::Ready, "returned control readiness");
        mailbox.Configure(7, true);
        Require(mailbox.Inspect().outcome == Outcome::Ready && !mailbox.TrySubmit(extra, 150) && extra,
            "returned result overwritten or no-op invalidated");
        if (mode == 0) mailbox.RequestStop();
        if (mode == 1) mailbox.Configure(8, true);
        if (mode == 2) { mailbox.Configure(7, false); mailbox.Configure(7, true); }
        Outcome outcome = Outcome::None; std::exception_ptr error;
        Require(mailbox.TryTake(job, outcome, error) && outcome == Outcome::Rejected && !error,
            "ready result not invalidated");
        FrameJobCleanup jobCleanup{*job}; RetireFrameJob(*job);
        Require(weak.expired() && runs == 1, "returned control replay/leak");
        if (mode == 2) {
            Require(mailbox.TrySubmit(extra, 150) && !extra, "empty mailbox not reusable");
            mailbox.RequestStop();
            Require(mailbox.TryTake(extra, outcome, error) && outcome == Outcome::Rejected && !error,
                "reused mailbox retained old outcome");
        }
        FrameJobCleanup extraCleanup{*extra}; extra->Cancel(); RetireFrameJob(*extra); ++cases;
    }
    // A failed worker result is transferred to renderer retirement without replay.
    // Stop/configure cannot erase the failure or its captured exception.
    {
        Mailbox mailbox(7, true); MailboxCleanup cleanup{mailbox}; MailboxTestWorker worker;
        ResidentRetirementQueue queue; RetirementCleanup queueCleanup{queue};
        std::weak_ptr<JobTestResources> weak;
        auto job = MailboxProducer(device, immediate, context, pair, weak);
        Require(mailbox.TrySubmit(job, 150), "failed retirement admission");
        unsigned runs = 0;
        JobQueueGate gate(*context);
        worker.Run([&] { mailbox.WorkerStepForTest(150, [&](auto*, auto* fields, auto* gpuQueue) {
            ++runs; weak.lock()->writer.Execute(fields, gpuQueue, 921599, 0x3f000000u);
            if (runs == 1) throw std::runtime_error("retirement transfer failure");
        }); });
        mailbox.Configure(8, false); mailbox.RequestStop();
        Outcome outcome = Outcome::None; std::exception_ptr error;
        Require(mailbox.TryTake(job, outcome, error) && outcome == Outcome::Failed && error,
            "control erased worker error");
        Require(queue.TryAdopt(job) && !job, "failed result retirement transfer");
        Require(queue.Poll() == GpuOrtInputs::Observation::Pending && !weak.expired(), "failed result freed early");
        worker.Run([&] { Require(mailbox.WorkerStep(150) == Step::Idle, "failed callback replay"); });
        gate.Open(); DrainRetirementQueue(queue);
        Require(queue.Occupied() == 0 && weak.expired() && runs == 1, "failed result retirement leak/replay");
        ++cases;
    }
    // Renderer retirement queue: full means backpressure, a failed marker never
    // frees its job, and other slots still retire when one recovery throws.
    {
        ResidentRetirementQueue queue; RetirementCleanup cleanup{queue};
        std::array<std::weak_ptr<JobTestResources>, ResidentRetirementQueue::Capacity> weak;
        for (size_t i = 0; i < weak.size(); ++i) {
            auto job = MailboxProducer(device, immediate, context, pair, weak[i], 41 + static_cast<int64_t>(i));
            if (i == 0) { ResidentFrameJob::TestHooks hooks; hooks.inputSignal = FailSignal; job->SetHooksForTest(hooks); }
            Require(queue.TryAdopt(job) && !job, "retirement queue ownership");
        }
        std::weak_ptr<JobTestResources> extraWeak;
        auto extra = MailboxProducer(device, immediate, context, pair, extraWeak, 99);
        FrameJobCleanup extraCleanup{*extra};
        Require(!queue.TryAdopt(extra) && extra, "retirement full lost owner");
        Reject([&] { queue.Poll(); }); Drain(*context); Reject([&] { queue.Poll(); });
        Require(queue.Occupied() == 1 && !weak[0].expired(), "retirement recovery starved other slots");
        for (size_t i = 1; i < weak.size(); ++i) Require(weak[i].expired(), "retirement independent slot leaked");
        queue.ResetHooksForTest(); DrainRetirementQueue(queue);
        Require(weak[0].expired(), "retirement retry leaked");
        MailboxTestWorker worker;
        worker.Run([&] { Reject([&] { queue.Poll(); }); });
        extra->Cancel(); RetireFrameJob(*extra); ++cases;
    }
    std::cout << "PASS resident_mailbox_cases=" << cases << " model_runs=0\n" << std::flush;
}