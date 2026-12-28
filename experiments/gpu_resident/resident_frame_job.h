#pragma once
#include "resident_texture_run.h"
#include "resident_admission_budget.h"
#include "submission_timing.h"
#include <cstdint>

// One-shot owner connecting renderer producer -> worker inference/scan -> worker
// reconstruction -> renderer consumption. Transfer exclusively through a mailbox;
// this object is NOT concurrently callable. One worker per provider/session.
// No CPU pixel/field data and no escaping OrtValue/resource/view accessors.
// Destruction of submitted, unretired work remains fail-fast (not device recovery).
class ResidentFrameJob {
    friend class ResidentAdmission;
    friend class ResidentCaptureAdmission;
    struct Hooks {
        GpuProducerBridge::ProducerSignal producerSignal = GpuProducerBridge::SignalProducer;
        GpuProducerBridge::QueueWait producerWait = GpuProducerBridge::WaitProducer;
        GpuOrtInputs::Signal inputSignal = GpuOrtInputs::QueueSignal;
        GpuOrtInputs::Signal outputSignal = GpuOrtInputs::QueueSignal;
        GpuOrtInputs::Signal finiteSignal = GpuOrtInputs::QueueSignal;
        GpuOrtInputs::Signal readySignal = GpuOrtInputs::QueueSignal;
        TextureHandoff::ConsumerWait consumerWait = TextureHandoff::WaitConsumer;
        TextureHandoff::ConsumerSignal consumerSignal = TextureHandoff::SignalConsumer;
        TextureHandoff::ReturnWait returnWait = TextureHandoff::WaitReturn;
    };
public:
    struct Identity {
        int64_t pair = 0, captureTime = 0, deadline = 0; // QPC-derived 100ns
        uint64_t generation = 0; // caller increments on resize/disable/reinitialize
        UINT width = 0, height = 0;
        int64_t sourceStart = 0; // WGC only; admission freshness, NOT job or display expiry
    };
    enum class Stage { Ready, ProducerSubmitted, ScanPending, ReconstructionPending,
        Published, Rejected, Failed, Retired, Leased };
    enum class Progress { Pending, Ready, Rejected };
    using Observation = GpuOrtInputs::Observation;
    using Consumer = ResidentTextureRun::Consumer;

    ResidentFrameJob(std::shared_ptr<GpuProviderContext> context, std::shared_ptr<GpuBoundSession> session,
        ID3D11DeviceContext* immediate, std::array<GpuProducerBridge::Capture, 2> captures,
        Identity identity, std::shared_ptr<void> consumerOwner, ResidentAdmissionBudget::Ticket reservation = {})
        : ResidentFrameJob(std::move(context), std::move(session), immediate, std::move(captures),
            identity, std::move(consumerOwner), false, std::move(reservation)) {}
    ResidentFrameJob(const ResidentFrameJob&) = delete;
    ResidentFrameJob& operator=(const ResidentFrameJob&) = delete;
    ResidentFrameJob(ResidentFrameJob&&) = delete;
    ResidentFrameJob& operator=(ResidentFrameJob&&) = delete;
    ~ResidentFrameJob() {
        if (stage_ != Stage::Ready && stage_ != Stage::Retired) std::terminate();
    }
    const Identity& Id() const noexcept { return identity_; }
    Stage GetStage() const noexcept { return stage_; }

    // Renderer only. Source captures are retained, and snapshotted by the bridge.
    void SubmitProducer() {
        if (stage_ != Stage::Ready) throw std::logic_error("frame producer unavailable");
        stage_ = Stage::Failed; // retain on any partially submitted failure
        ResidentSubmissionTiming::Mark(ResidentSubmissionTiming::Point::ProducerBegin);
        work_->bridge->SubmitProducer(hooks_.producerSignal);
        ResidentSubmissionTiming::Mark(ResidentSubmissionTiming::Point::ProducerEnd);
        stage_ = Stage::ProducerSubmitted;
    }
    // Worker only; real model invocation is never replayed by recovery.
    void SubmitInference() {
        if (!work_ || !work_->session) throw std::logic_error("frame session unavailable");
        SubmitFields([&](const auto& inputs, OrtValue* value, auto*, auto*) {
            work_->session->RunResident(inputs, value);
        });
    }
    // Worker only. No bounded/infinite CPU wait; pending status retains everything.
    Progress Advance(int64_t now, uint64_t generation, bool enabled) {
        if (stage_ == Stage::Rejected) return Progress::Rejected;
        if (stage_ != Stage::ScanPending && stage_ != Stage::ReconstructionPending)
            throw std::logic_error("frame advance unavailable");
        if (!Eligible(now, generation, enabled)) { Cancel(); return Progress::Rejected; }
        try {
            if (stage_ == Stage::ScanPending) {
                const auto output = output_->Poll();
                if (output == Observation::DeviceLost) throw std::runtime_error("frame output device lost");
                if (output == Observation::Pending) return Progress::Pending;
                const auto finite = work_->finite->Poll();
                if (finite == FiniteFields::Result::DeviceLost) throw std::runtime_error("frame scan device lost");
                if (finite == FiniteFields::Result::Pending) return Progress::Pending;
                if (finite == FiniteFields::Result::Nonfinite) { Cancel(); return Progress::Rejected; }
                output_->Continue([&](auto* fields, auto* queue) {
                    work_->handoff->SubmitReconstruction(fields, queue, hooks_.readySignal);
                }, hooks_.outputSignal);
                stage_ = Stage::ReconstructionPending;
            }
            const auto ready = work_->handoff->PollReady();
            if (ready == Observation::DeviceLost) throw std::runtime_error("frame reconstruction device lost");
            return ready == Observation::Complete ? Progress::Ready : Progress::Pending;
        } catch (...) { stage_ = Stage::Failed; throw; }
    }
    // Renderer only. Recheck expiry/generation at the actual publication boundary.
    // Consumer may draw once, but must not retain the view for timeline reuse.
    bool TryPublish(int64_t now, uint64_t generation, bool enabled, const Consumer& consume) {
        if (!consume) throw std::invalid_argument("frame consumer missing");
        if (stage_ == Stage::Rejected) return false;
        if (stage_ != Stage::ReconstructionPending) throw std::logic_error("frame publication unavailable");
        if (!Eligible(now, generation, enabled)) { Cancel(); return false; }
        try {
            if (!work_->handoff->ConsumeReady(consume, hooks_.consumerWait,
                hooks_.consumerSignal, hooks_.returnWait)) return false;
            stage_ = Stage::Published;
            return true;
        } catch (...) { stage_ = Stage::Failed; throw; }
    }
    // Either owner thread, only when it exclusively owns the job. Rejection is
    // permanent; it closes publication but does not cancel or release GPU work.
    void Cancel() {
        if (stage_ == Stage::Published || stage_ == Stage::Retired)
            throw std::logic_error("frame cancellation unavailable");
        if (stage_ != Stage::Failed) stage_ = Stage::Rejected;
    }
    // Renderer only: signal recovery may touch its immediate context. Nonblocking
    // GPU observation, with signal-only retries and no-op input drain, never Run.
    // On device loss or recovery failure retain this owner; no safe teardown claim.
    Observation TryRetire() {
        if (stage_ == Stage::Retired) return Observation::Complete;
        if (stage_ != Stage::Rejected && stage_ != Stage::Failed && stage_ != Stage::Published)
            throw std::logic_error("close publication before retirement");
        using B = GpuProducerBridge::Stage;
        using H = TextureHandoff::Stage;
        using S = GpuOrtInputs::State;
        if (FAILED(context_->Device()->GetDeviceRemovedReason())) return Observation::DeviceLost;
        auto& bridge = *work_->bridge;
        if (bridge.GetStage() == B::ProducerUnfenced) bridge.RetryProducerSignal(hooks_.producerSignal);
        if (bridge.GetStage() == B::ProducerSignaled)
            bridge.SubmitConsumer([](const auto&, const auto&, auto*) {}, hooks_.inputSignal, hooks_.producerWait);
        if (bridge.GetStage() == B::ConsumerSubmitted && bridge.ConsumerState() == S::Unfenced)
            bridge.RetryRetirement(hooks_.inputSignal);
        if (output_->GetState() == S::Unfenced) output_->RetrySignal(hooks_.outputSignal);
        auto& handoff = *work_->handoff;
        if (handoff.GetStage() == H::ReconstructionUnfenced) handoff.RetryReadySignal(hooks_.readySignal);
        if (handoff.GetStage() == H::ReadySignaled) handoff.Discard();
        if (handoff.GetStage() == H::LeaseOpen) handoff.CloseLease();
        if (handoff.GetStage() == H::ConsumerUnfenced) handoff.RetryConsumerSignal(hooks_.consumerSignal);
        if (handoff.GetStage() == H::ConsumerSignaled) handoff.JoinConsumer(hooks_.returnWait);
        if (handoff.GetStage() != H::Ready) {
            const auto retirement = handoff.PollRetirement();
            if (retirement != Observation::Complete) return retirement;
        }
        if (output_->GetState() != S::Ready) {
            const auto retirement = output_->Poll();
            if (retirement != Observation::Complete) return retirement;
        }
        if (bridge.GetStage() != B::Ready && bridge.GetStage() != B::Retired) {
            const auto retirement = bridge.Retire(0);
            if (retirement == GpuSubmissionOwner::Retirement::DeviceLost) return Observation::DeviceLost;
            if (retirement != GpuSubmissionOwner::Retirement::Complete) return Observation::Pending;
        }
        // Only after BOTH the later renderer fence and the output fence complete.
        output_.reset(); work_.reset(); context_.reset(); stage_ = Stage::Retired;
        reservation_.reset(); // all charged GPU owners have now been released
        return Observation::Complete;
    }
#ifdef AIFRAME_COMBINED_TEST_ORACLES
    using TestHooks = Hooks;
    Observation OutputObservationForTest() { return output_->Poll(); }
    void SetHooksForTest(const TestHooks& hooks) {
        if (!testOnly_ || !hooks.producerSignal || !hooks.producerWait || !hooks.inputSignal ||
            !hooks.outputSignal || !hooks.finiteSignal || !hooks.readySignal ||
            !hooks.consumerWait || !hooks.consumerSignal || !hooks.returnWait)
            throw std::invalid_argument("invalid synthetic frame hooks");
        hooks_ = hooks;
    }
    static std::unique_ptr<ResidentFrameJob> CreateForTest(std::shared_ptr<GpuProviderContext> context,
        ID3D11DeviceContext* immediate, std::array<GpuProducerBridge::Capture, 2> captures,
        Identity identity, std::shared_ptr<void> resources, ResidentAdmissionBudget::Ticket reservation = {}) {
        return std::unique_ptr<ResidentFrameJob>(new ResidentFrameJob(std::move(context), {}, immediate,
            std::move(captures), identity, std::move(resources), true, std::move(reservation)));
    }
    template<class Writer> void SubmitForTest(Writer&& writer) {
        if (!testOnly_) throw std::logic_error("synthetic writer on model job");
        SubmitFields([&](const auto&, OrtValue* value, auto* fields, auto* queue) {
            writer(value, fields, queue); // callback borrow only, tests use the actual ORT-owned output
        });
    }
#endif
private:
    friend class ResidentPresentationPool;
    bool OpenPresentation(int64_t now, uint64_t generation, bool enabled) {
        if (stage_ != Stage::ReconstructionPending) throw std::logic_error("frame lease unavailable");
        if (!Eligible(now, generation, enabled)) { Cancel(); return false; }
        try {
            if (!work_->handoff->OpenLease()) return false;
            stage_ = Stage::Leased;
            return true;
        } catch (...) { stage_ = Stage::Failed; throw; }
    }
    bool Present(int64_t pair, int64_t now, uint64_t generation, bool enabled, const Consumer& consume) {
        if (!consume) throw std::invalid_argument("frame lease consumer missing");
        if (stage_ != Stage::Leased) return false;
        if (pair != identity_.pair || !Eligible(now, generation, enabled)) { Cancel(); return false; }
        try {
            work_->handoff->DrawLease(consume, hooks_.consumerWait, hooks_.consumerSignal);
            return true;
        } catch (...) { stage_ = Stage::Failed; throw; }
    }
    struct Work {
        std::shared_ptr<GpuBoundSession> session;
        std::shared_ptr<void> consumerOwner;
        std::unique_ptr<GpuProducerBridge> bridge;
        std::unique_ptr<FiniteFields> finite;
        std::shared_ptr<PlainTexture> reconstruction;
        std::unique_ptr<TextureHandoff> handoff;
    };
    ResidentFrameJob(std::shared_ptr<GpuProviderContext> context, std::shared_ptr<GpuBoundSession> session,
        ID3D11DeviceContext* immediate, std::array<GpuProducerBridge::Capture, 2> captures,
        Identity identity, std::shared_ptr<void> consumerOwner, bool testOnly, ResidentAdmissionBudget::Ticket reservation)
        : ResidentFrameJob(context, session, immediate, identity, std::move(consumerOwner), testOnly,
            std::move(reservation), [&](bool admitted) {
                // Check BOTH actual source extents before the bridge allocates snapshots.
                // Identity alone is not an allocation bound. Descriptor reads allocate no GPU work.
                if (admitted) for (const auto& capture : captures) {
                    if (!capture.view || !capture.owner) throw std::invalid_argument("missing admitted capture");
                    Microsoft::WRL::ComPtr<ID3D11Resource> resource;
                    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
                    capture.view->GetResource(&resource);
                    GpuOrtInputs::Check(resource.As(&texture), "admitted capture texture");
                    D3D11_TEXTURE2D_DESC desc{}; texture->GetDesc(&desc);
                    if (desc.Width != identity.width || desc.Height != identity.height ||
                        desc.ArraySize != 1 || desc.MipLevels != 1 || desc.SampleDesc.Count != 1)
                        throw std::invalid_argument("admitted capture extent/layout mismatch");
                }
                return std::make_unique<GpuProducerBridge>(context, immediate, std::move(captures), 576, 320, session);
            }) {}

    // Private synchronous factory, invoked only after reservation and common
    // validation. Never accepts a preallocated or externally aliased bridge.
    template<class CreateBridge>
    ResidentFrameJob(std::shared_ptr<GpuProviderContext> context, std::shared_ptr<GpuBoundSession> session,
        ID3D11DeviceContext* immediate, Identity identity, std::shared_ptr<void> consumerOwner,
        bool testOnly, ResidentAdmissionBudget::Ticket reservation, CreateBridge&& createBridge)
        : reservation_(std::move(reservation)), context_(std::move(context)), identity_(identity), testOnly_(testOnly) {
        if (reservation_ && (reservation_->Width() != identity.width || reservation_->Height() != identity.height))
            throw std::invalid_argument("reservation extent mismatch");
        if (!context_ || !consumerOwner || identity.pair <= 0 || identity.captureTime <= 0 ||
            identity.deadline <= identity.captureTime || !identity.generation || !identity.width || !identity.height)
            throw std::invalid_argument("invalid frame identity/context/owner");
        if (!testOnly && (!session || !session->BelongsTo(context_.get())))
            throw std::invalid_argument("frame session context mismatch");
        if (session) session->ValidateFlowContract();
        auto work = std::make_shared<Work>();
        work->session = std::move(session); work->consumerOwner = std::move(consumerOwner);
        ResidentSubmissionTiming::Mark(ResidentSubmissionTiming::Point::BridgeBegin);
        work->bridge = createBridge(bool(reservation_));
        ResidentSubmissionTiming::Mark(ResidentSubmissionTiming::Point::BridgeEnd);
        if (!work->bridge || work->bridge->GetStage() != GpuProducerBridge::Stage::Ready ||
            !work->bridge->BelongsTo(context_.get()) || !work->bridge->UsesSession(work->session.get()) ||
            !work->bridge->HasFlowShape())
            throw std::invalid_argument("frame bridge provenance/state mismatch");
        for (size_t n = 0; n < 2; ++n) {
            const auto desc = work->bridge->Original(n)->GetDesc();
            if (desc.Width != identity.width || desc.Height != identity.height)
                throw std::invalid_argument("frame identity extent mismatch");
        }
        work->finite = std::make_unique<FiniteFields>(context_);
        ResidentSubmissionTiming::Mark(ResidentSubmissionTiming::Point::FiniteEnd);
        work->reconstruction = std::make_shared<PlainTexture>(context_, work->bridge->Original(0), work->bridge->Original(1), true);
        ResidentSubmissionTiming::Mark(ResidentSubmissionTiming::Point::ReconstructionEnd);
        work->handoff = std::make_unique<TextureHandoff>(context_, work->reconstruction, immediate);
        ResidentSubmissionTiming::Mark(ResidentSubmissionTiming::Point::HandoffEnd);
        output_ = std::make_unique<GpuFlowOutput>(context_);
        ResidentSubmissionTiming::Mark(ResidentSubmissionTiming::Point::OutputEnd);
        work_ = std::move(work);
    }
    bool Eligible(int64_t now, uint64_t generation, bool enabled) const noexcept {
        return enabled && generation == identity_.generation && now >= identity_.captureTime && now < identity_.deadline;
    }
    template<class Execute> void SubmitFields(Execute&& execute) {
        if (stage_ != Stage::ProducerSubmitted) throw std::logic_error("frame inference unavailable");
        stage_ = Stage::Failed;
        output_->Submit(work_, [&](OrtValue* value, auto* fields, auto* queue) {
            work_->bridge->SubmitConsumer([&](const auto&, const auto& inputs, auto* inputQueue) {
                if (!GpuOrtInputs::SameObject(queue, inputQueue)) throw std::logic_error("frame queue mismatch");
                execute(inputs, value, fields, queue);
                work_->finite->Submit(fields, queue, hooks_.finiteSignal);
            }, hooks_.inputSignal, hooks_.producerWait);
        }, hooks_.outputSignal);
        stage_ = Stage::ScanPending;
    }
    // Declared first: destroyed LAST on construction failure or never-submitted
    // destruction. Pending/failed/leased work cannot release its ticket early.
    ResidentAdmissionBudget::Ticket reservation_;
    std::shared_ptr<GpuProviderContext> context_;
    const Identity identity_;
    const bool testOnly_;
    Hooks hooks_;
    std::shared_ptr<Work> work_;
    std::unique_ptr<GpuFlowOutput> output_; // tensor and wrappers die before Work/provider
    Stage stage_ = Stage::Ready;
};