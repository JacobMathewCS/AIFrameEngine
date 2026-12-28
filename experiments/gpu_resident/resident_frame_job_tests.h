#pragma once
#include "resident_frame_job.h"

struct JobTestResources {
    InvalidWriter writer;
    ConsumerOracle draw;
    JobTestResources(ID3D12Device* device, ID3D11Device* renderer)
        : writer(device), draw(renderer, SW, SH) {}
};
// Test-only draining. Production must poll via its retirement queue, not Sleep.
static void RetireFrameJob(ResidentFrameJob& job) {
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        const auto done = job.TryRetire();
        if (done == GpuOrtInputs::Observation::Complete) return;
        if (done == GpuOrtInputs::Observation::DeviceLost ||
            std::chrono::steady_clock::now() - start > std::chrono::seconds(30)) std::terminate();
        Sleep(1);
    }
}
struct FrameJobCleanup {
    ResidentFrameJob& job;
    ~FrameJobCleanup() {
        if (job.GetStage() == ResidentFrameJob::Stage::Retired) return;
        try {
            job.SetHooksForTest({});
            if (job.GetStage() != ResidentFrameJob::Stage::Published) job.Cancel();
            RetireFrameJob(job);
        } catch (...) { std::terminate(); }
    }
};
struct JobQueueGate {
    ComPtr<ID3D12Fence> fence;
    explicit JobQueueGate(GpuProviderContext& context) {
        Check(context.Device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "job gate");
        Check(context.Queue()->Wait(fence.Get(), 1), "job gate wait");
    }
    void Open() { Check(fence->Signal(1), "job gate open"); }
    ~JobQueueGate() { if (FAILED(fence->Signal(1))) std::terminate(); }
};

static HRESULT JobFailConsumer(ID3D11DeviceContext4*, ID3D11Fence*, UINT64) { return E_FAIL; }

static void ResidentFrameJobFailureTests(ID3D11Device* device, ID3D11DeviceContext* immediate,
    const std::shared_ptr<GpuProviderContext>& context) {
    using Job = ResidentFrameJob;
    Pair pair(device, 1);
    const auto expected = ReconstructReference(device, immediate, pair, Fields(2));
    const Job::Identity identity{42, 100, 200, 7, SW, SH};
    // Producer signal/wait, input/output/finite signals, reconstruction ready and
    // second output signals, renderer wait/signal, and renderer return wait.
    for (unsigned mode = 0; mode < 10; ++mode) {
        auto resources = std::make_shared<JobTestResources>(context->Device(), device);
        std::weak_ptr<JobTestResources> weak = resources;
        auto job = Job::CreateForTest(context, immediate, pair.Captures(), identity, resources);
        FrameJobCleanup cleanup{*job};
        unsigned runs = 0, draws = 0;
        const auto write = [&](auto*, auto* fields, auto* queue) {
            ++runs; weak.lock()->writer.Execute(fields, queue, 921599, 0x3f000000u);
        };
        const auto draw = [&](auto* dc, auto* view) { ++draws; weak.lock()->draw.Execute(dc, view); };
        resources.reset();
        Job::TestHooks hooks;
        if (mode == 0) hooks.producerSignal = ReviewFailProducer;
        if (mode == 1) hooks.producerWait = ReviewFailWait;
        if (mode == 2) hooks.inputSignal = FailSignal;
        if (mode == 3 || mode == 6) hooks.outputSignal = FailSignal;
        if (mode == 4) hooks.finiteSignal = FailSignal;
        if (mode == 5) hooks.readySignal = FailSignal;
        if (mode == 7) hooks.consumerWait = JobFailConsumer;
        if (mode == 8) hooks.consumerSignal = JobFailConsumer;
        if (mode == 9) hooks.returnWait = ReviewFailWait;
        if (mode == 0) {
            job->SetHooksForTest(hooks);
            Reject([&] { job->SubmitProducer(); });
        } else {
            job->SubmitProducer();
            if (mode <= 4) {
                job->SetHooksForTest(hooks);
                Reject([&] { job->SubmitForTest(write); });
            } else {
                job->SubmitForTest(write); Drain(*context);
                if (mode <= 6) {
                    job->SetHooksForTest(hooks);
                    Reject([&] { job->Advance(150, 7, true); });
                } else {
                    job->Advance(150, 7, true); Drain(*context);
                    job->SetHooksForTest(hooks);
                    Reject([&] { job->TryPublish(150, 7, true, draw); });
                }
            }
        }
        Require(job->GetStage() == Job::Stage::Failed && !weak.expired(), "failed job released ownership");
        Reject([&] { job->SubmitForTest(write); });
        Reject([&] { job->Advance(150, 7, true); });
        Reject([&] { job->TryPublish(150, 7, true, draw); });
        if (mode != 4 && mode != 7) {
            // Repeat a failed retirement hook; failure must not reopen publication
            // or replay the model, reconstruction, or consumer callback.
            Reject([&] { job->TryRetire(); });
            Reject([&] { job->TryRetire(); });
            Require(!weak.expired(), "failed retirement released owner");
        }
        job->SetHooksForTest({});
        if (mode >= 8) {
            // Finish the renderer signal/join before checking exceptional draw parity.
            // Keep a test-only external owner because TryRetire may finish immediately.
            auto retained = weak.lock();
            RetireFrameJob(*job);
            Require(ComparePixels(retained->draw.Read(immediate), expected) <= 1, "failed job draw parity");
        } else RetireFrameJob(*job);
        Require(weak.expired() && runs == (mode <= 1 ? 0u : 1u) && draws == (mode >= 8 ? 1u : 0u),
            "failed job replay/resource leak");
    }
    std::cout << "PASS resident_frame_job_failure_cases=10 model_runs=0\n" << std::flush;
}

static void ResidentFrameJobTests(ID3D11Device* device, ID3D11DeviceContext* immediate,
    const std::shared_ptr<GpuProviderContext>& context) {
    using Job = ResidentFrameJob;
    using Stage = Job::Stage;
    using Progress = Job::Progress;
    using Observation = Job::Observation;
    Pair pair(device, 1);
    const auto expected = ReconstructReference(device, immediate, pair, Fields(2));
    const Job::Identity identity{41, 100, 200, 7, SW, SH};
    unsigned cases = 0;
    // Validate metadata/model requirements without creating a model session.
    {
        auto resources = std::make_shared<JobTestResources>(context->Device(), device);
        auto bad = identity; bad.deadline = bad.captureTime;
        Reject([&] { Job::CreateForTest(context, immediate, pair.Captures(), bad, resources); });
        bad = identity; bad.width = SW - 1;
        Reject([&] { Job::CreateForTest(context, immediate, pair.Captures(), bad, resources); });
        Reject([&] { Job job(context, {}, immediate, pair.Captures(), identity, resources); });
        ++cases;
    }
    // 0 normal, 1 nonfinite, 2 scan expired, 3 generation changed, 4 cancel ready,
    // 5 cancel producer, 6 writer throws, 7 cancel reconstruction, 8 publication
    // expired, 9 publication disabled, 10 draw throws, 11 actual worker thread,
    // 12 pending renderer GPU work after output fence has already completed.
    for (unsigned mode = 0; mode < 13; ++mode) {
        auto resources = std::make_shared<JobTestResources>(context->Device(), device);
        std::weak_ptr<JobTestResources> weak = resources;
        auto job = Job::CreateForTest(context, immediate, pair.Captures(), identity, resources);
        FrameJobCleanup cleanup{*job};
        unsigned runs = 0, draws = 0;
        const auto draw = [&](auto* dc, auto* view) {
            ++draws;
            weak.lock()->draw.Execute(dc, view);
            if (mode == 10) throw std::runtime_error("job draw failure");
        };
        const auto write = [&](OrtValue* value, auto* fields, auto* queue) {
            ++runs;
            Ort::ConstValue tensor(value);
            Require(tensor.GetTensorTypeAndShapeInfo().GetShape() == std::vector<int64_t>({1, 5, 320, 576}),
                "job ORT output shape");
            const OrtMemoryInfo* info = nullptr; const char* name = nullptr;
            Ort::ThrowOnError(Ort::GetApi().GetTensorMemoryInfo(value, &info));
            Ort::ThrowOnError(Ort::GetApi().MemoryInfoGetName(info, &name));
            Require(name && std::string(name) == "DML", "job output must be DML-owned");
            weak.lock()->writer.Execute(fields, queue, 921599, mode == 1 ? 0x7fc00000u : 0x3f000000u);
            if (mode == 6) throw std::runtime_error("job writer failure");
        };
        resources.reset(); // job is now the only durable resource owner
        Require(!weak.expired() && job->Id().pair == 41, "job identity/ownership");
        Reject([&] { job->Advance(150, 7, true); });
        Reject([&] { job->TryPublish(150, 7, true, draw); });
        Reject([&] { job->TryRetire(); });
        if (mode == 4) {
            job->Cancel(); RetireFrameJob(*job);
            Require(weak.expired() && runs == 0, "unsubmitted job retirement"); ++cases; continue;
        }
        job->SubmitProducer();
        Reject([&] { job->SubmitProducer(); });
        if (mode == 5) {
            job->Cancel(); RetireFrameJob(*job);
            Require(weak.expired() && runs == 0, "producer-only job retirement"); ++cases; continue;
        }
        // Gate scope ends before cleanup, so an assertion cannot strand the queue.
        {
            JobQueueGate gate(*context);
            if (mode == 11) {
                std::exception_ptr error;
                std::thread worker([&] { try { job->SubmitForTest(write); } catch (...) { error = std::current_exception(); } });
                worker.join(); if (error) std::rethrow_exception(error);
            } else if (mode == 6) {
                bool caught = false;
                try { job->SubmitForTest(write); }
                catch (const std::runtime_error& error) { caught = std::string(error.what()) == "job writer failure"; }
                Require(caught && job->GetStage() == Stage::Failed, "job writer exception state");
            } else job->SubmitForTest(write);
            Reject([&] { job->SubmitForTest(write); });
            if (mode == 2 || mode == 3) {
                Require(job->Advance(mode == 2 ? 200 : 150, mode == 3 ? 8 : 7, true) == Progress::Rejected,
                    "job stale scan accepted");
            } else if (mode != 6) {
                Require(job->Advance(150, 7, true) == Progress::Pending, "job blocked scan ready");
            }
            if (mode == 2 || mode == 3 || mode == 6) {
                Require(job->TryRetire() == Observation::Pending && !weak.expired(), "job prematurely released scan");
                gate.Open(); RetireFrameJob(*job);
                Require(weak.expired() && runs == 1 && draws == 0, "job scan rejection/replay");
                ++cases; continue;
            }
            gate.Open();
        }
        Drain(*context); // scan complete; there must still be an owned continuation
        Require(!weak.expired(), "job dropped owner at first fence");
        if (mode == 1) {
            Require(job->Advance(150, 7, true) == Progress::Rejected, "job nonfinite accepted");
            RetireFrameJob(*job);
            Require(weak.expired() && draws == 0, "nonfinite job publication"); ++cases; continue;
        }
        {
            JobQueueGate gate(*context);
            Progress progress = Progress::Ready;
            if (mode == 11) {
                std::exception_ptr error;
                std::thread worker([&] { try { progress = job->Advance(150, 7, true); } catch (...) { error = std::current_exception(); } });
                worker.join(); if (error) std::rethrow_exception(error);
            } else progress = job->Advance(150, 7, true);
            Require(progress == Progress::Pending && job->GetStage() == Stage::ReconstructionPending,
                "job continuation not pending");
            Require(job->OutputObservationForTest() == Observation::Pending,
                "first output marker retired pending continuation");
            Require(!job->TryPublish(150, 7, true, draw) && draws == 0, "job published pending reconstruction");
            if (mode == 7) {
                job->Cancel();
                Require(job->TryRetire() == Observation::Pending && !weak.expired(), "job first fence retired continuation");
                gate.Open(); RetireFrameJob(*job);
                Require(weak.expired() && draws == 0, "cancelled reconstruction published"); ++cases; continue;
            }
            gate.Open();
        }
        Drain(*context);
        Require(job->Advance(150, 7, true) == Progress::Ready, "job reconstruction ready");
        if (mode == 8 || mode == 9) {
            Require(!job->TryPublish(mode == 8 ? 200 : 150, 7, mode != 9, draw), "stale/disabled publication accepted");
            RetireFrameJob(*job);
            Require(weak.expired() && draws == 0, "rejected publication leaked/drew"); ++cases; continue;
        }
        if (mode == 12) {
            // Independent fence blocks renderer work even though inference and
            // reconstruction are done. Unblock before cleanup on all exits.
            ComPtr<ID3D11Device5> d5; ComPtr<ID3D11DeviceContext4> c4; ComPtr<ID3D11Fence> fence;
            Check(device->QueryInterface(IID_PPV_ARGS(&d5)), "job renderer device5");
            Check(immediate->QueryInterface(IID_PPV_ARGS(&c4)), "job renderer context4");
            Check(d5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence)), "job renderer gate");
            HANDLE handle = nullptr;
            Check(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle), "job renderer gate handle");
            ComPtr<ID3D12Fence> gate;
            const auto opened = context->Device()->OpenSharedHandle(handle, IID_PPV_ARGS(&gate));
            CloseHandle(handle); Check(opened, "job renderer gate open");
            Check(c4->Wait(fence.Get(), 1), "job renderer blocked");
            bool retained = false;
            try {
                Require(job->TryPublish(150, 7, true, draw), "job publish behind renderer gate");
                retained = job->TryRetire() == Observation::Pending && !weak.expired();
            } catch (...) { Check(gate->Signal(1), "job renderer unblock failure"); throw; }
            Check(gate->Signal(1), "job renderer unblock");
            Require(retained, "job output fence retired pending renderer");
        } else if (mode == 10) {
            bool caught = false;
            try { job->TryPublish(150, 7, true, draw); }
            catch (const std::runtime_error& error) { caught = std::string(error.what()) == "job draw failure"; }
            Require(caught && job->GetStage() == Stage::Failed, "job draw exception state");
        } else Require(job->TryPublish(150, 7, true, draw), "job ready publication");
        Reject([&] { job->TryPublish(150, 7, true, draw); });
        Drain(*context);
        Require(ComparePixels(weak.lock()->draw.Read(immediate), expected) <= 1, "job actual output continuation parity");
        RetireFrameJob(*job);
        Require(weak.expired() && runs == 1 && draws == 1, "job replay/resource leak");
        Require(job->TryRetire() == Observation::Complete, "job repeated retirement");
        ++cases;
    }
    std::cout << "PASS resident_frame_job_cases=" << cases << " model_runs=0 actual_ort_output=1\n" << std::flush;
    ResidentFrameJobFailureTests(device, immediate, context);
}