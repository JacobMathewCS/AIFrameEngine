#pragma once
#include "resident_shutdown.h"

template<class Predicate> static void LifecycleWait(Predicate&& ready) {
    const auto start = std::chrono::steady_clock::now();
    while (!ready()) {
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(30)) std::terminate();
        Sleep(1);
    }
}
static void DrainShutdown(ResidentShutdown& shutdown) {
    LifecycleWait([&] {
        const auto status = shutdown.Poll();
        if (status == ResidentShutdown::Status::DeviceLost) std::terminate();
        return status == ResidentShutdown::Status::Complete;
    });
}

static void ResidentLifecycleTests(ID3D11Device* device, ID3D11DeviceContext* immediate,
    const std::shared_ptr<GpuProviderContext>& context) {
    using Status = ResidentShutdown::Status;
    using Mailbox = ResidentJobMailbox;
    Pair pair(device, 1);
    unsigned cases = 0;
    // Idle wake/stop, idempotence, affinity, and domain mismatch.
    {
        Mailbox mailbox(7, true), foreign(7, true);
        ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::unique_ptr<ResidentFrameJob> local;
        ResidentWorker worker(mailbox, [] { return int64_t{150}; });
        Reject([&] { ResidentShutdown wrong(foreign, worker, pool, retirement, local); });
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        Reject([&] { shutdown.Poll(); });
        MailboxTestWorker other;
        other.Run([&] {
            Reject([&] { worker.Wake(); }); Reject([&] { worker.RequestStop(); });
            Reject([&] { worker.TryJoin(); }); Reject([&] { shutdown.Begin(); });
            Reject([&] { shutdown.Poll(); });
            Reject([&] { ResidentShutdown wrongThread(mailbox, worker, pool, retirement, local); });
        });
        worker.Wake(); shutdown.Begin(); shutdown.Begin(); DrainShutdown(shutdown);
        Require(worker.TryJoin() && shutdown.Poll(true) == Status::Complete && !shutdown.Error(), "idle shutdown");
        Reject([&] { worker.Wake(); }); ++cases;
    }
    // Reentrant shutdown must fail before stopping admission, even when the draw
    // callback propagates the exception and its own presentation becomes failed.
    for (unsigned mode = 0; mode < 2; ++mode) {
        Mailbox mailbox(7, true); ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::weak_ptr<JobTestResources> weak, queued;
        auto local = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(local, 150, 7, true);
        local = MailboxProducer(device, immediate, context, pair, queued);
        Require(mailbox.TrySubmit(local, 150), "reentrant shutdown admission");
        ResidentWorker worker(mailbox, [] { return int64_t{150}; });
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        unsigned draws = 0;
        auto present = [&] {
            return pool.Present(token, 41, 150, 7, true, [&](auto* dc, auto* view) {
                ++draws;
                if (mode == 1) { shutdown.Begin(); return; }
                Reject([&] { shutdown.Begin(); });
                Reject([&] { shutdown.Poll(); });
                weak.lock()->draw.Execute(dc, view);
            });
        };
        if (mode == 0) Require(present(), "caught reentrant shutdown broke presentation");
        else Reject(present);
        const auto snapshot = mailbox.Inspect();
        Require(!snapshot.stopped && snapshot.state == Mailbox::State::Queued &&
            !weak.expired() && !queued.expired() && pool.Occupied() == 1,
            "reentrant shutdown partially mutated ownership domain");
        if (mode == 0) Require(pool.Present(token, 41, 150, 7, true, [&](auto* dc, auto* view) {
            ++draws; weak.lock()->draw.Execute(dc, view);
        }), "reentrant shutdown revoked lease");
        // Return queued work before waking: no real inference on a synthetic job.
        mailbox.RequestStop(); worker.Wake();
        shutdown.Begin(); DrainShutdown(shutdown);
        Require(weak.expired() && queued.expired() && draws == (mode == 0 ? 2u : 1u),
            "reentrant shutdown leak or replay");
        ++cases;
    }
    // Interrupted Begin retains the domain. Poll retries start before collection.
    {
        Mailbox mailbox(7, true); ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::weak_ptr<JobTestResources> weak, queued;
        auto local = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(local, 150, 7, true);
        local = MailboxProducer(device, immediate, context, pair, queued);
        Require(mailbox.TrySubmit(local, 150), "partial begin admission");
        ResidentWorker worker(mailbox, [] { return int64_t{150}; });
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        shutdown.SetBeginHookForTest([] { throw std::runtime_error("partial begin failure"); });
        Reject([&] { shutdown.Begin(); });
        LifecycleWait([&] { return worker.TryJoin(); });
        Require(shutdown.Poll(true) == Status::RetryError && shutdown.Error() &&
            mailbox.Inspect().stopped && mailbox.Inspect().state == Mailbox::State::Returned &&
            !local && pool.Occupied() == 1 && !weak.expired() && !queued.expired(),
            "partial begin released or collected ownership");
        shutdown.SetBeginHookForTest({});
        DrainShutdown(shutdown);
        Require(weak.expired() && queued.expired() && shutdown.Error() &&
            !pool.Present(token, 41, 150, 7, true, [](auto*, auto*) {}), "partial begin retry leak");
        ++cases;
    }
    // Stop before wake: queued ownership is collected without invoking inference.
    {
        Mailbox mailbox(7, true); ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::weak_ptr<JobTestResources> weak;
        auto local = MailboxProducer(device, immediate, context, pair, weak);
        Require(mailbox.TrySubmit(local, 150), "queued lifecycle admission");
        ResidentWorker worker(mailbox, [] { return int64_t{150}; });
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        shutdown.Begin(); DrainShutdown(shutdown);
        Require(weak.expired() && mailbox.Inspect().stopped && !shutdown.Error(), "queued stop retention"); ++cases;
    }
    // Persistent scheduler: GPU pending, ready return, and callback failure.
    for (unsigned mode = 0; mode < 3; ++mode) {
        Mailbox mailbox(7, true); ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::weak_ptr<JobTestResources> weak;
        auto local = MailboxProducer(device, immediate, context, pair, weak);
        Require(mailbox.TrySubmit(local, 150), "scheduled lifecycle admission");
        std::unique_ptr<JobQueueGate> gate;
        if (mode == 0) gate = std::make_unique<JobQueueGate>(*context);
        std::atomic<unsigned> runs{0};
        ResidentWorker worker(mailbox, [] { return int64_t{150}; }, [&](int64_t now) {
            return mailbox.WorkerStepForTest(now, [&](auto*, auto* fields, auto* queue) {
                ++runs; weak.lock()->writer.Execute(fields, queue, 921599, 0x3f000000u);
                if (mode == 2) throw std::runtime_error("lifecycle writer failure");
            });
        }, true);
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        worker.Wake();
        LifecycleWait([&] {
            const auto state = mailbox.Inspect();
            return mode == 0 ? runs.load() == 1 && !state.stepping : state.state == Mailbox::State::Returned;
        });
        shutdown.Begin();
        if (gate) {
            LifecycleWait([&] { return worker.TryJoin(); });
            Require(shutdown.Poll(true) == Status::TimedOut && !weak.expired(), "pending timeout freed work");
            Require(shutdown.Poll(true) == Status::TimedOut && !weak.expired(), "repeated timeout freed work");
            gate->Open();
        }
        DrainShutdown(shutdown);
        Require(weak.expired() && runs == 1 && bool(shutdown.Error()) == (mode == 2), "scheduler leak/replay/error");
        ++cases;
    }
    // Stop during a blocked CPU callback: no join or retirement until it returns.
    {
        Mailbox mailbox(7, true); ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::weak_ptr<JobTestResources> weak, localWeak;
        auto local = MailboxProducer(device, immediate, context, pair, weak);
        Require(mailbox.TrySubmit(local, 150), "blocked lifecycle admission");
        local = MailboxProducer(device, immediate, context, pair, localWeak, 42);
        std::promise<void> release; auto released = release.get_future();
        std::atomic<bool> entered{false}; unsigned runs = 0;
        ResidentWorker worker(mailbox, [] { return int64_t{150}; }, [&](int64_t now) {
            return mailbox.WorkerStepForTest(now, [&](auto*, auto* fields, auto* queue) {
                ++runs; entered = true;
                if (released.wait_for(std::chrono::seconds(30)) != std::future_status::ready) std::terminate();
                weak.lock()->writer.Execute(fields, queue, 921599, 0x3f000000u);
            });
        }, true);
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        worker.Wake(); LifecycleWait([&] { return entered.load(); });
        shutdown.Begin();
        Require(!worker.TryJoin() && shutdown.Poll() == Status::WaitingWorker &&
            shutdown.Poll(true) == Status::TimedOut && !weak.expired() && !localWeak.expired() && local,
            "active callback was joined or ownership retired");
        release.set_value(); DrainShutdown(shutdown);
        Require(runs == 1 && weak.expired() && localWeak.expired(), "blocked callback leak/replay"); ++cases;
    }
    // Scheduler clock exception occurs before claim; stop must still collect it.
    {
        Mailbox mailbox(7, true); ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::weak_ptr<JobTestResources> weak;
        auto local = MailboxProducer(device, immediate, context, pair, weak);
        Require(mailbox.TrySubmit(local, 150), "clock lifecycle admission");
        std::atomic<unsigned> clocks{0};
        ResidentWorker worker(mailbox, [&]() -> int64_t {
            if (++clocks == 1) throw std::runtime_error("clock failure");
            return 150;
        });
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        worker.Wake(); LifecycleWait([&] { return worker.TryJoin(); });
        Require(bool(worker.Error()) && !weak.expired(), "clock error lost queued owner");
        shutdown.Begin(); DrainShutdown(shutdown);
        Require(weak.expired() && shutdown.Error() && clocks == 1, "clock failure cleanup"); ++cases;
    }
    // All retirement slots plus local plus mailbox remain owned under backpressure.
    {
        Mailbox mailbox(7, true); ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::array<std::weak_ptr<JobTestResources>, 6> weak;
        for (size_t i = 0; i < ResidentRetirementQueue::Capacity; ++i) {
            auto job = MailboxProducer(device, immediate, context, pair, weak[i], 41 + static_cast<int64_t>(i));
            Require(retirement.TryAdopt(job), "full lifecycle setup");
        }
        auto local = MailboxProducer(device, immediate, context, pair, weak[4], 45);
        Require(mailbox.TrySubmit(local, 150), "full lifecycle admission");
        local = MailboxProducer(device, immediate, context, pair, weak[5], 46);
        JobQueueGate gate(*context);
        ResidentWorker worker(mailbox, [] { return int64_t{150}; });
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        shutdown.Begin(); LifecycleWait([&] { return worker.TryJoin(); });
        Require(shutdown.Poll(true) == Status::TimedOut && local && retirement.Occupied() == 4 &&
            mailbox.Inspect().state == Mailbox::State::Returned, "full shutdown lost owner");
        for (const auto& item : weak) Require(!item.expired(), "full timeout released job");
        gate.Open(); DrainShutdown(shutdown);
        for (const auto& item : weak) Require(item.expired(), "full shutdown leaked job");
        ++cases;
    }
    // One failed lease signal must not starve independent leases. Copies are revoked.
    {
        Mailbox mailbox(7, true); ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::weak_ptr<JobTestResources> first, second;
        auto local = ReadyPresentationJob(device, immediate, context, pair, first);
        auto token = pool.Acquire(local, 150, 7, true); auto copy = token;
        local = ReadyPresentationJob(device, immediate, context, pair, second, 42);
        auto other = pool.Acquire(local, 150, 7, true);
        ResidentFrameJob::TestHooks hooks; hooks.consumerSignal = JobFailConsumer;
        pool.SetHooksForTest(token, hooks); unsigned draws = 0;
        Reject([&] { pool.Present(token, 41, 150, 7, true, [&](auto* dc, auto* view) {
            ++draws; first.lock()->draw.Execute(dc, view);
        }); });
        ResidentWorker worker(mailbox, [] { return int64_t{150}; });
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        shutdown.Begin(); LifecycleWait([&] { return worker.TryJoin(); });
        Require(!pool.Present(copy, 41, 150, 7, true, [](auto*, auto*) {}) &&
            !pool.Present(other, 42, 150, 7, true, [](auto*, auto*) {}), "shutdown lease still live");
        Require(shutdown.Poll(true) == Status::RetryError && shutdown.Error(), "lease failure not reported");
        Drain(*context);
        Require(shutdown.Poll() == Status::RetryError && second.expired() && !first.expired() &&
            pool.Occupied() == 1, "failed lease starved independent retirement");
        pool.SetHooksForTest(token, {}); // test-only recovery injection
        DrainShutdown(shutdown);
        Require(first.expired() && draws == 1 && shutdown.Error(), "lease retry leak/replay"); ++cases;
    }
    // Already-published or retired caller owners need no Cancel transition.
    for (unsigned mode = 0; mode < 2; ++mode) {
        Mailbox mailbox(7, true); ResidentPresentationPool pool; ResidentRetirementQueue retirement;
        std::weak_ptr<JobTestResources> weak;
        auto local = ReadyPresentationJob(device, immediate, context, pair, weak);
        Require(local->TryPublish(150, 7, true, [](auto*, auto*) {}), "published lifecycle setup");
        if (mode == 1) RetireFrameJob(*local);
        ResidentWorker worker(mailbox, [] { return int64_t{150}; });
        ResidentShutdown shutdown(mailbox, worker, pool, retirement, local);
        shutdown.Begin(); DrainShutdown(shutdown);
        Require(!local && weak.expired(), "published lifecycle leak"); ++cases;
    }
    // Exhaustive pure status precedence; not actual device-removal evidence.
    for (unsigned mask = 0; mask < 32; ++mask) {
        const bool lost = (mask & 1) != 0, error = (mask & 2) != 0, joined = (mask & 4) != 0;
        const bool empty = (mask & 8) != 0, expired = (mask & 16) != 0;
        const auto result = ResidentShutdown::Classify(lost, error, joined, empty, expired);
        if (lost) Require(result == Status::DeviceLost, "loss precedence");
        else if (error) Require(result == Status::RetryError, "error precedence");
        else if (joined && empty) Require(result == Status::Complete, "completion precedence");
        else if (expired) Require(result == Status::TimedOut, "timeout precedence");
        else Require(result == (joined ? Status::Draining : Status::WaitingWorker), "pending classification");
    }
    ++cases;
    std::cout << "PASS resident_lifecycle_cases=" << cases << " model_runs=0 device_removal_tested=0\n" << std::flush;
}