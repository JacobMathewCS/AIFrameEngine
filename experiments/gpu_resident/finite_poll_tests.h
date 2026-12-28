#pragma once
// Included after combined_test.cpp helper definitions. No model sessions.
static void FinitePollingTests(const std::shared_ptr<GpuProviderContext>& context) {
    using Result = FiniteFields::Result;
    unsigned cases = 0;
    for (unsigned mode = 0; mode < 4; ++mode) {
        const bool bad = (mode & 1) != 0, failSignal = (mode & 2) != 0;
        auto work = std::make_shared<std::pair<InvalidWriter, FiniteFields>>(std::piecewise_construct,
            std::forward_as_tuple(context->Device()), std::forward_as_tuple(context));
        std::weak_ptr<std::pair<InvalidWriter, FiniteFields>> weak = work;
        Reject([&] { work->second.Poll(); });
        Reject([&] { work->second.RetrySignal(); });
        ComPtr<ID3D12Fence> blocker;
        Check(context->Device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&blocker)), "finite blocker");
        GpuFlowOutput output(context);
        Check(context->Queue()->Wait(blocker.Get(), 1), "finite block queue");
        bool pending = false, retained = false;
        unsigned calls = 0;
        try {
            output.Submit(work, [&](auto*, auto* flow, auto* queue) {
                ++calls;
                work->first.Execute(flow, queue, 921599, bad ? 0x7fc00000u : 0x3f000000u);
                Reject([&] { work->second.Submit(flow, queue, nullptr); });
                if (failSignal) {
                    Reject([&] { work->second.Submit(flow, queue, FailSignal); });
                    Require(work->second.Poll() == Result::Pending, "unfenced finite scan completed");
                    work->second.RetrySignal();
                } else work->second.Submit(flow, queue);
                Reject([&] { work->second.Submit(flow, queue); });
                Reject([&] { work->second.RetrySignal(); });
            });
            pending = work->second.Poll() == Result::Pending && !output.Wait(0);
            work.reset();
            retained = !weak.expired();
        } catch (...) {
            Check(blocker->Signal(1), "finite unblock after exception");
            if (!output.Wait(30000)) std::terminate();
            throw;
        }
        // Release the gate before assertions: failures must not strand the queue.
        Check(blocker->Signal(1), "finite unblock");
        Require(output.Wait(30000), "finite polling retirement");
        const auto completed = weak.lock();
        Require(pending && retained && completed && calls == 1, "finite pending ownership/replay");
        const auto expected = bad ? Result::Nonfinite : Result::Finite;
        Require(completed->second.Poll() == expected, "finite polled decision");
        Require(completed->second.Poll() == expected, "finite repeat observation");
        ++cases;
    }
    // A compatibility-wrapper timeout must leave the asynchronous result usable.
    {
        auto work = std::make_shared<std::pair<InvalidWriter, FiniteFields>>(std::piecewise_construct,
            std::forward_as_tuple(context->Device()), std::forward_as_tuple(context));
        ComPtr<ID3D12Fence> blocker;
        Check(context->Device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&blocker)), "timeout blocker");
        GpuFlowOutput output(context);
        Check(context->Queue()->Wait(blocker.Get(), 1), "timeout block queue");
        bool timedOut = false;
        try {
            output.Submit(work, [&](auto*, auto* flow, auto* queue) {
                Reject([&] { work->second.CheckFinite(flow, queue, INFINITE); });
                work->first.Execute(flow, queue, 921599, 0x3f000000u);
                try { work->second.CheckFinite(flow, queue, 0); }
                catch (const std::runtime_error& error) {
                    timedOut = std::string(error.what()) == "finite status timeout; retain until outer retirement";
                }
            });
        } catch (...) {
            Check(blocker->Signal(1), "timeout unblock after exception");
            if (!output.Wait(30000)) std::terminate();
            throw;
        }
        Check(blocker->Signal(1), "timeout unblock");
        Require(output.Wait(30000), "timeout retirement");
        Require(timedOut && work->second.Poll() == Result::Finite, "timeout lost finite result");
        ++cases;
    }
    std::cout << "PASS finite_poll_cases=" << cases << " model_runs=0\n" << std::flush;
}