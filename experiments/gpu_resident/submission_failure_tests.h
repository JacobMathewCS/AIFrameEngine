#pragma once
// Maintained no-inference regressions, promoted from the scratch deep review.
// Included after combined_test.cpp helper definitions.
static HRESULT ReviewFailProducer(ID3D11DeviceContext4*, ID3D11Fence*, UINT64) { return E_FAIL; }
static HRESULT ReviewFailWait(ID3D12CommandQueue*, ID3D12Fence*, UINT64) { return E_FAIL; }

static void ReviewFailures(ID3D11Device* device, ID3D11DeviceContext* immediate,
    const std::shared_ptr<GpuProviderContext>& context) {
    using State = GpuOrtInputs::State;
    using Stage = GpuProducerBridge::Stage;
    using Retirement = GpuSubmissionOwner::Retirement;
    unsigned cases = 0;
    // Output callback exception must fence work and must not invoke the callback twice.
    {
        auto token = std::make_shared<int>(1);
        GpuFlowOutput output(context); unsigned calls = 0;
        Reject([&] { output.Submit(token, [&](auto*, auto*, auto*) { ++calls; throw std::runtime_error("probe"); }); });
        Require(output.Wait(30000), "review output callback retirement");
        Reject([&] { output.Submit(token, [&](auto*, auto*, auto*) { ++calls; }); });
        Require(calls == 1, "review callback replayed"); ++cases;
    }
    // Failed signal retains dependency ownership until explicit signal-only retry.
    {
        auto token = std::make_shared<int>(1); std::weak_ptr<int> weak = token;
        {
            GpuFlowOutput output(context);
            Reject([&] { output.Submit(token, [](auto*, auto*, auto*) {}, FailSignal); });
            token.reset();
            Require(output.GetState() == State::Unfenced && !weak.expired(), "review unfenced ownership");
            Require(!output.Wait(0), "review unfenced falsely completed");
            output.RetrySignal(); Require(output.Wait(30000), "review output signal retry");
        }
        Require(weak.expired(), "review output token leak"); ++cases;
    }
    // Deterministically pending queue: zero-timeout observation cannot release owners.
    {
        ComPtr<ID3D12Fence> blocker;
        Check(context->Device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&blocker)), "review blocker");
        auto token = std::make_shared<int>(1); std::weak_ptr<int> weak = token;
        GpuFlowOutput output(context);
        Check(context->Queue()->Wait(blocker.Get(), 1), "review blocked queue");
        output.Submit(token, [](auto*, auto*, auto*) {}); token.reset();
        const bool pending = !output.Wait(0), retained = !weak.expired();
        Check(blocker->Signal(1), "review unblock");
        Require(output.Wait(30000), "review unblocked retirement");
        Require(pending && retained, "review timeout released owner"); ++cases;
    }
    Pair pair(device, 1);
    // Producer signal failure, consumer wait failure, and input signal failure.
    for (unsigned mode = 0; mode < 3; ++mode) {
        GpuProducerBridge bridge(context, immediate, pair.Captures(), W, H);
        auto weak = bridge.ProducerLifetime(); unsigned calls = 0;
        if (mode == 0) {
            Reject([&] { bridge.SubmitProducer(ReviewFailProducer); });
            Require(bridge.GetStage() == Stage::ProducerUnfenced && !weak.expired(), "review producer retention");
            bridge.RetryProducerSignal();
        } else bridge.SubmitProducer();
        if (mode == 1) {
            Reject([&] { bridge.SubmitConsumer([&](const auto&, const auto&, auto*) { ++calls; },
                GpuOrtInputs::QueueSignal, ReviewFailWait); });
            Require(bridge.GetStage() == Stage::ProducerSignaled && calls == 0, "review failed wait ran callback");
        }
        if (mode == 2) {
            Reject([&] { bridge.SubmitConsumer([&](const auto&, const auto&, auto*) { ++calls; }, FailSignal); });
            Require(bridge.ConsumerState() == State::Unfenced, "review input signal state");
            bridge.RetryRetirement();
        } else bridge.SubmitConsumer([&](const auto&, const auto&, auto*) { ++calls; });
        Require(bridge.Retire(30000) == Retirement::Complete, "review bridge retirement");
        Require(calls == 1 && weak.expired(), "review bridge replay/leak"); ++cases;
    }
    // A draw callback throwing after enqueue must still join the D3D11 work.
    {
        auto work = std::make_shared<SyntheticWork>(context, device, immediate, pair);
        GpuFlowOutput output(context); unsigned calls = 0; bool caught = false;
        work->bridge->SubmitProducer();
        try {
            output.Submit(work, [&](auto*, auto* flow, auto* queue) {
                work->bridge->SubmitConsumer([&](const auto&, const auto&, auto*) {
                    work->writer.Execute(flow, queue, 921599, 0x3f000000u);
                    work->guarded.Consume(flow, queue, [&](auto* dc, auto* view) {
                        ++calls; work->draw->Execute(dc, view); throw std::runtime_error("review draw exception");
                    });
                });
            });
        } catch (const std::runtime_error& error) { caught = std::string(error.what()) == "review draw exception"; }
        Require(output.Wait(30000), "review draw output retirement");
        Require(work->bridge->Retire(30000) == Retirement::Complete, "review draw input retirement");
        Require(caught && calls == 1, "review draw exception/replay");
        const auto actual = work->draw->Read(immediate);
        const auto expected = ReconstructReference(device, immediate, pair, Fields(2));
        Require(ComparePixels(actual, expected) <= 1, "review exceptional draw parity"); ++cases;
    }
    std::cout << "PASS review_failure_cases=" << cases << " model_runs=0\n" << std::flush;
}