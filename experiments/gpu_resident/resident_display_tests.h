#pragma once
#include "resident_display_frame.h"

static void ResidentDisplayTests(ID3D11Device* device, ID3D11DeviceContext* immediate,
    const std::shared_ptr<GpuProviderContext>& context) {
    using Frame = ResidentDisplayFrame;
    Pair pair(device, 1);
    unsigned cases = 0;
    {
        ResidentPresentationPool pool;
        Frame empty;
        unsigned draws = 0;
        Require(!empty && !empty.IsGenerated() &&
            !empty.Draw(pool, immediate, 41, 150, 7, true, [&](auto*, auto*) { ++draws; }), "empty display frame");
        Reject([&] { Frame::Real(nullptr); });
        Reject([&] { Frame::Generated({}); });
        auto real = Frame::Real(pair.images[0]->view.Get());
        Reject([&] { real.Draw(pool, nullptr, 41, 150, 7, true, [](auto*, auto*) {}); });
        Reject([&] { real.Draw(pool, immediate, 41, 150, 7, true, {}); });
        Require(real.Draw(pool, immediate, 41, 250, 8, false, [&](auto* dc, auto* view) {
            Require(dc == immediate && view == pair.images[0]->view.Get(), "real display identity"); ++draws;
        }) && draws == 1 && !real.IsGenerated(), "real fallback disabled by generated policy");
        ++cases;
    }
    // Use the actual production timeline/guard with BOTH real and generated frames.
    {
        ResidentPresentationPool pool; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(job, 150, 7, true);
        FrameTimeline<Frame> timeline; PresentationGuard<Frame> guard;
        timeline.SetDelay(0);
        timeline.Add(41, 100, 200, Frame::Real(pair.images[0]->view.Get()), Frame::Real(pair.images[1]->view.Get()));
        Require(timeline.Attach(41, Frame::Generated(token), 140), "mixed timeline attach");
        token.reset();
        auto selected = timeline.Select(140);
        Require(!selected.generated && !selected.frame.IsGenerated(), "real before midpoint");
        selected = timeline.Select(150);
        Require(selected.generated && selected.frame.IsGenerated(), "generated midpoint missing");
        unsigned draws = 0;
        const auto draw = [&](auto* dc, auto* view) { ++draws; weak.lock()->draw.Execute(dc, view); };
        Require(selected.frame.Draw(pool, immediate, selected.pair, 150, 7, true, draw), "mixed generated draw");
        // A submitted draw is not a successful swapchain Present: no auto-commit.
        Require(!guard.Choose({}).frame, "draw implicitly committed presentation");
        guard.Commit(selected); selected = {}; timeline.Clear();
        auto held = guard.Choose({});
        Require(held.frame.Draw(pool, immediate, held.pair, 151, 7, true, draw), "mixed guard repeated draw");
        const auto expected = ReconstructReference(device, immediate, pair, Fields(2));
        Require(ComparePixels(weak.lock()->draw.Read(immediate), expected) <= 1 && draws == 2, "mixed pixel parity");
        // Expired guard-held tokens must not draw or be relabeled as real frames.
        Require(!held.frame.Draw(pool, immediate, held.pair, 200, 7, true, draw) && draws == 2,
            "expired guard token drew");
        FrameTimeline<Frame>::Selection fallback{Frame::Real(pair.images[1]->view.Get()), 41, false, 200};
        auto chosen = guard.Choose(fallback);
        Require(!chosen.generated && chosen.contentTime >= held.contentTime &&
            chosen.frame.Draw(pool, immediate, chosen.pair, 200, 7, true, [](auto*, auto*) {}), "real fallback regression");
        guard.Commit(chosen); held = {}; chosen = {}; guard.Clear();
        DrainPresentationPool(pool);
        Require(weak.expired(), "mixed timeline retained job after retirement"); ++cases;
    }
    // Current metadata, foreign pools, revocation, and failed callbacks must all
    // pass through pool enforcement; no stored generated view can bypass it.
    for (unsigned mode = 0; mode < 6; ++mode) {
        ResidentPresentationPool pool, foreign; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(job, 150, 7, true);
        auto frame = Frame::Generated(token);
        unsigned draws = 0;
        const auto draw = [&](auto*, auto*) { ++draws; if (mode == 5) throw std::runtime_error("display callback"); };
        if (mode == 4) pool.Revoke(token);
        auto present = [&] { return frame.Draw(mode == 3 ? foreign : pool, immediate,
            mode == 0 ? 42 : 41, 150, mode == 1 ? 8 : 7, mode != 2, draw); };
        if (mode == 5) {
            Reject(present);
            Require(!present() && draws == 1, "failed display callback replay");
        } else Require(!present() && draws == 0, "invalid generated display drew");
        Require(!weak.expired(), "display rejection freed pending ownership");
        pool.RevokeAll(); DrainPresentationPool(pool);
        Require(weak.expired() && frame.IsGenerated(), "stale token owns GPU resources"); ++cases;
    }
    // A different context on the same device must fail before the user callback.
    {
        ResidentPresentationPool pool; PresentationCleanup cleanup{pool, {}};
        std::weak_ptr<JobTestResources> weak;
        auto job = ReadyPresentationJob(device, immediate, context, pair, weak);
        auto token = pool.Acquire(job, 150, 7, true);
        auto frame = Frame::Generated(token);
        ComPtr<ID3D11DeviceContext> foreign;
        Check(device->CreateDeferredContext(0, &foreign), "foreign display context");
        unsigned draws = 0;
        Reject([&] { frame.Draw(pool, foreign.Get(), 41, 150, 7, true, [&](auto*, auto*) { ++draws; }); });
        Require(!frame.Draw(pool, immediate, 41, 150, 7, true, [&](auto*, auto*) { ++draws; }) && draws == 0,
            "context mismatch callback/replay");
        DrainPresentationPool(pool); Require(weak.expired(), "context mismatch owner leak"); ++cases;
    }
    std::cout << "PASS resident_display_cases=" << cases << " model_runs=0\n" << std::flush;
}