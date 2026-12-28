#pragma once
#include "resident_presentation_pool.h"
#include "../../src/presentation_guard.h"

static void DrainPresentationPool(ResidentPresentationPool& pool) {
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        const auto result = pool.Poll(150, 7, true);
        if (result == GpuOrtInputs::Observation::Complete) return;
        if (result == GpuOrtInputs::Observation::DeviceLost ||
            std::chrono::steady_clock::now() - start > std::chrono::seconds(30)) std::terminate();
        Sleep(1);
    }
}
struct PresentationCleanup {
    ResidentPresentationPool& pool;
    ResidentPresentationPool::Lease hooked;
    ~PresentationCleanup() {
        try {
            if (hooked && pool.Occupied()) pool.SetHooksForTest(hooked, {});
            pool.RevokeAll(); DrainPresentationPool(pool);
        } catch (...) { std::terminate(); }
    }
};
// A renderer-only blocker, independent of the already completed D3D12 work.
struct PresentationGate {
    ComPtr<ID3D12Fence> gate;
    PresentationGate(ID3D11Device* device, ID3D11DeviceContext* immediate, GpuProviderContext& context) {
        ComPtr<ID3D11Device5> d5; ComPtr<ID3D11DeviceContext4> c4; ComPtr<ID3D11Fence> fence;
        Check(device->QueryInterface(IID_PPV_ARGS(&d5)), "lease gate device");
        Check(immediate->QueryInterface(IID_PPV_ARGS(&c4)), "lease gate context");
        Check(d5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)), "lease gate fence");
        HANDLE handle = nullptr;
        Check(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle), "lease gate handle");
        const auto opened = context.Device()->OpenSharedHandle(handle, IID_PPV_ARGS(&gate));
        CloseHandle(handle); Check(opened, "lease gate open");
        Check(c4->Wait(fence.Get(), 1), "lease gate wait");
    }
    ~PresentationGate() { if (FAILED(gate->Signal(1))) std::terminate(); }
};

static std::unique_ptr<ResidentFrameJob> ReadyPresentationJob(ID3D11Device* device,
    ID3D11DeviceContext* immediate, const std::shared_ptr<GpuProviderContext>& context,
    Pair& pair, std::weak_ptr<JobTestResources>& weak, int64_t id = 41) {
    auto resources = std::make_shared<JobTestResources>(context->Device(), device);
    weak = resources;
    auto job = ResidentFrameJob::CreateForTest(context, immediate, pair.Captures(),
        {id, 100, 200, 7, SW, SH}, resources);
    try {
        job->SubmitProducer();
        job->SubmitForTest([&](auto*, auto* fields, auto* queue) {
            resources->writer.Execute(fields, queue, 921599, 0x3f000000u);
        });
        Drain(*context);
        job->Advance(150, 7, true); Drain(*context);
        Require(job->Advance(150, 7, true) == ResidentFrameJob::Progress::Ready, "lease job ready");
    } catch (...) { job->Cancel(); RetireFrameJob(*job); throw; }
    return job;
}

static void ResidentPresentationTests(ID3D11Device* device, ID3D11DeviceContext* immediate,
    const std::shared_ptr<GpuProviderContext>& context) {
    using Pool = ResidentPresentationPool;
    using Observation = GpuOrtInputs::Observation;
    Pair pair(device, 1);
    const auto expected = ReconstructReference(device, immediate, pair, Fields(2));
    unsigned cases = 0;
    // Acquisition must never move a pending job out of the caller's ownership.
    {
        Pool pool; PresentationCleanup cleanup{pool, {}};
        auto resources = std::make_shared<JobTestResources>(context->Device(), device);
        auto job = ResidentFrameJob::CreateForTest(context, immediate, pair.Captures(),
            {41, 100, 200, 7, SW, SH}, resources);
        FrameJobCleanup jobCleanup{*job};
        Reject([&] { pool.Acquire(job, 150, 7, true); });
        Require(job && pool.Occupied() == 0, "unsubmitted acquisition moved owner");
        job->SubmitProducer();
        job->SubmitForTest([&](auto*, auto* fields, auto* queue) {
            resources->writer.Execute(fields, queue, 921599, 0x3f000000u);
        });
        Drain(*context);
        {
            JobQueueGate gate(*context);
            Require(job->Advance(150, 7, true) == ResidentFrameJob::Progress::Pending, "lease admission gate");
            Require(!pool.Acquire(job, 150, 7, true) && job && pool.Occupied() == 0,
                "pending acquisition moved owner");
        }
        job->Cancel(); RetireFrameJob(*job); ++cases;
    }
    // Stale acquisition closes publication but leaves retirement with the caller.
    for (unsigned mode = 0; mode < 3; ++mode) {
        Pool pool; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        FrameJobCleanup jobCleanup{*job};
        Require(!pool.Acquire(job, mode == 0 ? 200 : 150, mode == 1 ? 8 : 7, mode != 2) &&
            job && pool.Occupied() == 0 && !weak.expired(), "stale admission released owner");
        Require(job->GetStage() == ResidentFrameJob::Stage::Rejected, "stale admission reopened");
        RetireFrameJob(*job); Require(weak.expired(), "stale admission leak"); ++cases;
    }
    // Repeated immutable pixels, first-draw completion is NOT last-draw retirement.
    {
        Pool pool; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(job, 150, 7, true);
        Require(token && !job && token->Id().pair == 41, "lease transfer identity");
        unsigned draws = 0;
        const auto draw = [&](auto* dc, auto* view) { ++draws; weak.lock()->draw.Execute(dc, view); };
        Require(pool.Present(token, 41, 150, 7, true, draw), "first lease draw");
        Require(ComparePixels(weak.lock()->draw.Read(immediate), expected) <= 1, "first lease parity");
        {
            PresentationGate gate(device, immediate, *context);
            Require(pool.Present(token, 41, 151, 7, true, draw), "second lease draw");
            Require(pool.Present(token, 41, 152, 7, true, draw), "third lease draw");
            pool.Revoke(token);
            Require(pool.Poll(152, 7, true) == Observation::Pending && !weak.expired(), "old marker retired latest draw");
            Require(!pool.Present(token, 41, 153, 7, true, draw), "revoked token drew");
        }
        auto retained = weak.lock();
        DrainPresentationPool(pool);
        Require(ComparePixels(retained->draw.Read(immediate), expected) <= 1 && draws == 3, "repeated draw parity/replay");
        retained.reset();
        Require(weak.expired() && pool.Occupied() == 0, "lease retirement leak");
        Require(!pool.Present(token, 41, 154, 7, true, draw), "retired token drew");
        ++cases;
    }
    // Timeline and presentation-guard copies keep the token alive; neither raw
    // views nor GPU resources escape the pool. Dropping copies performs no work.
    {
        Pool pool; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(job, 150, 7, true);
        FrameTimeline<Pool::Lease> timeline; PresentationGuard<Pool::Lease> guard;
        timeline.SetDelay(0); timeline.Add(41, 100, 200, {}, {});
        Require(timeline.Attach(41, token, 150), "lease timeline attach");
        auto selected = timeline.Select(150);
        Require(selected.generated && selected.frame == token, "lease timeline selection");
        guard.Commit(selected); token.reset(); selected = {}; timeline.Clear();
        Require(pool.Poll(150, 7, true) == Observation::Pending, "guard lease lost");
        auto held = guard.Choose({});
        Require(pool.Present(held.frame, held.pair, 150, 7, true,
            [&](auto* dc, auto* view) { weak.lock()->draw.Execute(dc, view); }), "guard repeat draw");
        held = {}; guard.Clear();
        Require(!weak.expired(), "token destruction freed GPU job");
        DrainPresentationPool(pool); Require(weak.expired(), "last-copy retirement leak");
        ++cases;
    }
    // Expiry, generation, disabled, and selected-pair mismatch close publication.
    for (unsigned mode = 0; mode < 4; ++mode) {
        Pool pool; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(job, 150, 7, true);
        unsigned draws = 0;
        Require(!pool.Present(token, mode == 3 ? 42 : 41, mode == 0 ? 200 : 150,
            mode == 1 ? 8 : 7, mode != 2, [&](auto*, auto*) { ++draws; }), "stale lease accepted");
        Require(!pool.Present(token, 41, 150, 7, true, [&](auto*, auto*) { ++draws; }), "stale lease reopened");
        DrainPresentationPool(pool);
        Require(weak.expired() && draws == 0, "stale lease retained/drew"); ++cases;
    }
    // No-draw invalidation must also work from the renderer tick.
    for (unsigned mode = 0; mode < 3; ++mode) {
        Pool pool; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(job, 150, 7, true);
        pool.Poll(mode == 0 ? 200 : 150, mode == 1 ? 8 : 7, mode != 2);
        DrainPresentationPool(pool); Require(weak.expired() && token, "idle lease invalidation"); ++cases;
    }
    // Draw exception, failed renderer wait/signal, and failed final return wait.
    for (unsigned mode = 0; mode < 4; ++mode) {
        Pool pool; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(job, 150, 7, true); cleanup.hooked = token;
        ResidentFrameJob::TestHooks hooks;
        if (mode == 1) hooks.consumerWait = JobFailConsumer;
        if (mode == 2) hooks.consumerSignal = JobFailConsumer;
        if (mode == 3) hooks.returnWait = ReviewFailWait;
        pool.SetHooksForTest(token, hooks);
        unsigned draws = 0;
        const auto draw = [&](auto* dc, auto* view) {
            ++draws; weak.lock()->draw.Execute(dc, view);
            if (mode == 0) throw std::runtime_error("lease draw failure");
        };
        if (mode == 3) { Require(pool.Present(token, 41, 150, 7, true, draw), "lease before return failure"); pool.Revoke(token); }
        else Reject([&] { pool.Present(token, 41, 150, 7, true, draw); });
        if (mode >= 2) {
            Reject([&] { pool.Poll(150, 7, true); });
            Reject([&] { pool.Poll(150, 7, true); });
        }
        Require(!weak.expired() && !pool.Present(token, 41, 150, 7, true, draw), "lease failure replay/release");
        pool.SetHooksForTest(token, {}); cleanup.hooked.reset();
        auto retained = weak.lock(); DrainPresentationPool(pool);
        if (mode != 1) Require(ComparePixels(retained->draw.Read(immediate), expected) <= 1, "failed lease draw parity");
        retained.reset();
        Require(weak.expired() && draws == (mode == 1 ? 0u : 1u), "lease failure leak/replay"); ++cases;
    }
    // Thread-affinity and callback reentrancy are rejected before GPU mutation.
    {
        Pool pool; Pool foreign; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(job, 150, 7, true);
        Require(!foreign.Present(token, 41, 150, 7, true, [](auto*, auto*) {}), "foreign pool accepted token");
        std::exception_ptr error;
        std::thread worker([&] { try { pool.Poll(150, 7, true); } catch (...) { error = std::current_exception(); } });
        worker.join(); Require(bool(error), "wrong thread pool access");
        Require(pool.Present(token, 41, 150, 7, true, [&](auto*, auto*) {
            Reject([&] { pool.RevokeAll(); }); Reject([&] { pool.Poll(150, 7, true); });
            Reject([&] { pool.Present(token, 41, 150, 7, true, [](auto*, auto*) {}); });
        }), "lease guarded draw");
        // Final external token drop on another thread cannot destroy the GPU job.
        std::thread drop([owned = std::move(token)]() mutable { owned.reset(); }); drop.join();
        Require(!weak.expired(), "worker token drop freed job");
        DrainPresentationPool(pool); Require(weak.expired(), "thread lease leak"); ++cases;
    }
    // Capacity is backpressure, not implicit eviction. A retained token from a
    // retired slot must not address the new job that reuses that slot.
    {
        Pool pool; PresentationCleanup cleanup{pool, {}};
        std::array<Pool::Lease, Pool::Capacity> tokens;
        std::array<std::weak_ptr<JobTestResources>, Pool::Capacity> weak;
        for (size_t i = 0; i < tokens.size(); ++i) {
            auto job = ReadyPresentationJob(device, immediate, context, pair, weak[i], 41 + static_cast<int64_t>(i));
            tokens[i] = pool.Acquire(job, 150, 7, true);
        }
        std::weak_ptr<JobTestResources> extraWeak;
        auto extra = ReadyPresentationJob(device, immediate, context, pair, extraWeak, 99);
        FrameJobCleanup extraCleanup{*extra};
        Require(!pool.Acquire(extra, 150, 7, true) && extra && pool.Occupied() == Pool::Capacity,
            "lease capacity lost job");
        extra->Cancel(); RetireFrameJob(*extra);
        pool.RevokeAll(); DrainPresentationPool(pool);
        for (const auto& item : weak) Require(item.expired(), "capacity retirement leak");
        auto replacement = ReadyPresentationJob(device, immediate, context, pair, extraWeak, 99);
        auto newToken = pool.Acquire(replacement, 150, 7, true);
        Require(!pool.Present(tokens[0], 41, 150, 7, true, [](auto*, auto*) {}), "old slot token accepted");
        pool.Revoke(newToken); DrainPresentationPool(pool); ++cases;
    }
    std::cout << "PASS resident_presentation_cases=" << cases << " model_runs=0\n" << std::flush;
}