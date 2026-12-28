#pragma once
// Synthetic integration of polled finite validation and split reconstruction /
// renderer consumption. Retain the complete job after the first output fence:
// that earlier fence cannot cover later renderer submissions.
static HRESULT SplitFailWait(ID3D11DeviceContext4*, ID3D11Fence*, UINT64) { return E_FAIL; }
static HRESULT SplitFailSignal(ID3D11DeviceContext4*, ID3D11Fence*, UINT64) { return E_FAIL; }
static HRESULT SplitFailJoin(ID3D12CommandQueue*, ID3D12Fence*, UINT64) { return E_FAIL; }

struct SplitHandoffWork {
    std::shared_ptr<GpuProducerBridge> bridge;
    InvalidWriter writer;
    FiniteFields finite;
    std::shared_ptr<ConsumerOracle> draw;
    std::shared_ptr<PlainTexture> reconstruction;
    TextureHandoff handoff;
    ComPtr<ID3D12Resource> fields;
    SplitHandoffWork(const std::shared_ptr<GpuProviderContext>& context,
        ID3D11Device* device, ID3D11DeviceContext* immediate, Pair& pair)
        : bridge(std::make_shared<GpuProducerBridge>(context, immediate, pair.Captures(), W, H)),
          writer(context->Device()), finite(context), draw(std::make_shared<ConsumerOracle>(device, SW, SH)),
          reconstruction(std::make_shared<PlainTexture>(context, bridge->Original(0), bridge->Original(1), true)),
          handoff(context, reconstruction, immediate) {
        // Synthetic job-owned fields, not an escaped GpuFlowOutput callback borrow.
        // A production continuation must keep the ORT output owner alive as well.
        fields = GpuInputPack::Buffer(context->Device(), GpuFlowOutput::Bytes,
            D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
};

static void SplitHandoffTests(ID3D11Device* device, ID3D11DeviceContext* immediate,
    const std::shared_ptr<GpuProviderContext>& context) {
    using Stage = TextureHandoff::Stage;
    using Observation = TextureHandoff::Observation;
    Pair pair(device, 1);
    const auto expected = ReconstructReference(device, immediate, pair, Fields(2));
    unsigned cases = 0;
    // 0 normal, 1 discard pending, 2 ready signal failure, 3 consumer wait failure,
    // 4 consumer signal failure, 5 return wait failure, 6 callback exception,
    // 7 real worker -> renderer ownership transfer, 8 nonfinite rejection.
    for (unsigned mode = 0; mode < 9; ++mode) {
        auto work = std::make_shared<SplitHandoffWork>(context, device, immediate, pair);
        GpuFlowOutput output(context);
        unsigned calls = 0;
        auto consume = [&](auto* dc, auto* view) {
            ++calls;
            work->draw->Execute(dc, view);
            if (mode == 6) throw std::runtime_error("split draw exception");
        };
        Reject([&] { work->handoff.PollReady(); });
        Reject([&] { work->handoff.Discard(); });
        Reject([&] { work->handoff.ConsumeReady(consume); });
        Reject([&] { work->handoff.RetryReadySignal(); });
        Reject([&] { work->handoff.RetryConsumerSignal(); });
        Reject([&] { work->handoff.JoinConsumer(); });
        work->bridge->SubmitProducer(); // renderer owns the immediate context
        auto submitScan = [&] {
            output.Submit(work, [&](auto*, auto*, auto* queue) {
                work->bridge->SubmitConsumer([&](const auto&, const auto&, auto*) {
                    work->writer.Execute(work->fields.Get(), queue, 921599, mode == 8 ? 0x7fc00000u : 0x3f000000u);
                    work->finite.Submit(work->fields.Get(), queue);
                });
            });
        };
        // A real thread boundary is covered without allowing simultaneous calls.
        // join() is the test mailbox synchronization, not a production wait policy.
        if (mode == 7) {
            std::exception_ptr error;
            std::thread worker([&] { try { submitScan(); } catch (...) { error = std::current_exception(); } });
            worker.join();
            if (error) { Drain(*context); output.Wait(30000); work->bridge->Retire(30000); std::rethrow_exception(error); }
        } else submitScan();
        Require(output.Wait(30000), "split scan retirement");
        const auto finite = work->finite.Poll();
        Require(finite == (mode == 8 ? FiniteFields::Result::Nonfinite : FiniteFields::Result::Finite),
            "split finite result");
        if (mode == 8) {
            Require(work->handoff.GetStage() == Stage::Ready && calls == 0, "nonfinite split publication");
            Require(work->bridge->Retire(30000) == GpuSubmissionOwner::Retirement::Complete, "rejected split input retirement");
            ++cases;
            continue;
        }
        // Block reconstruction deterministically after scan completion.
        ComPtr<ID3D12Fence> blocker;
        Check(context->Device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&blocker)), "split blocker");
        Check(context->Queue()->Wait(blocker.Get(), 1), "split block queue");
        bool pending = false, discardedPending = false;
        try {
            auto submitReconstruction = [&] {
                if (mode == 2) {
                    Reject([&] { work->handoff.SubmitReconstruction(work->fields.Get(), context->Queue(), FailSignal); });
                    Require(work->handoff.GetStage() == Stage::ReconstructionUnfenced, "split unfenced reconstruction");
                    Require(work->handoff.PollReady() == Observation::Pending, "split failed signal readiness");
                    Reject([&] { work->handoff.ConsumeReady(consume); });
                    work->handoff.RetryReadySignal();
                } else work->handoff.SubmitReconstruction(work->fields.Get(), context->Queue());
            };
            if (mode == 7) {
                std::exception_ptr error;
                std::thread worker([&] { try { submitReconstruction(); } catch (...) { error = std::current_exception(); } });
                worker.join();
                if (error) std::rethrow_exception(error);
            } else submitReconstruction();
            Reject([&] { work->handoff.SubmitReconstruction(work->fields.Get(), context->Queue()); });
            pending = work->handoff.PollReady() == Observation::Pending &&
                !work->handoff.ConsumeReady(consume) && calls == 0 &&
                work->handoff.PollRetirement() == Observation::Pending;
            if (mode == 1) {
                work->handoff.Discard();
                discardedPending = work->handoff.PollRetirement() == Observation::Pending;
                Reject([&] { work->handoff.ConsumeReady(consume); });
                Reject([&] { work->handoff.Discard(); });
            }
        } catch (...) {
            Check(blocker->Signal(1), "split unblock failure");
            if (work->handoff.GetStage() == Stage::ReconstructionUnfenced) work->handoff.RetryReadySignal();
            if (work->handoff.GetStage() == Stage::ReadySignaled) work->handoff.Discard();
            Drain(*context);
            work->bridge->Retire(30000);
            throw;
        }
        Check(blocker->Signal(1), "split unblock");
        Drain(*context);
        if (mode != 1) {
            Require(work->handoff.PollReady() == Observation::Complete, "split output not ready");
            if (mode == 3) {
                Reject([&] { work->handoff.ConsumeReady(consume, SplitFailWait); });
                Require(calls == 0 && work->handoff.GetStage() == Stage::ReadySignaled, "split failed wait invoked callback");
            }
            if (mode == 4) {
                Reject([&] { work->handoff.ConsumeReady(consume, TextureHandoff::WaitConsumer, SplitFailSignal); });
                Require(calls == 1 && work->handoff.GetStage() == Stage::ConsumerUnfenced, "split failed consumer signal");
                Require(work->handoff.PollRetirement() == Observation::Pending, "split unfenced draw retired");
                Reject([&] { work->handoff.ConsumeReady(consume); });
                work->handoff.RetryConsumerSignal();
                work->handoff.JoinConsumer();
            } else if (mode == 5) {
                Reject([&] { work->handoff.ConsumeReady(consume, TextureHandoff::WaitConsumer,
                    TextureHandoff::SignalConsumer, SplitFailJoin); });
                Require(calls == 1 && work->handoff.GetStage() == Stage::ConsumerSignaled, "split failed return wait");
                Require(work->handoff.PollRetirement() == Observation::Pending, "split unjoined draw retired");
                Reject([&] { work->handoff.ConsumeReady(consume); });
                work->handoff.JoinConsumer();
            } else if (mode == 6) {
                bool caught = false;
                try { work->handoff.ConsumeReady(consume); }
                catch (const std::runtime_error& error) { caught = std::string(error.what()) == "split draw exception"; }
                Require(caught && work->handoff.GetStage() == Stage::Joined, "split callback exception not joined");
            } else Require(work->handoff.ConsumeReady(consume), "split ready consume");
            Reject([&] { work->handoff.ConsumeReady(consume); });
            Reject([&] { work->handoff.Discard(); });
            Drain(*context); // final queue fence AFTER renderer work and return wait
            Require(ComparePixels(work->draw->Read(immediate), expected) <= 1, "split shared draw parity");
        }
        Require(work->handoff.PollRetirement() == Observation::Complete, "split handoff retirement");
        Require(work->bridge->Retire(30000) == GpuSubmissionOwner::Retirement::Complete, "split input retirement");
        Require(pending && calls == (mode == 1 ? 0u : 1u) && (mode != 1 || discardedPending), "split pending/discard/replay");
        ++cases;
    }
    std::cout << "PASS split_handoff_cases=" << cases << " model_runs=0\n" << std::flush;
}