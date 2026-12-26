#pragma once
#include "../diagnostic/snapshot_pair.h"
#include <memory>
#include <utility>

namespace ResidentProbe {
// Single-thread CPU fixture. A completion is a simulated event, NOT a GPU fence.
// The publisher creates a new immutable image, never a re-timestamped WGC frame.
template<class Image> class SourceChannel final {
    struct Domain {};
    struct Info { uint64_t generation; int64_t captureTime; uint32_t width, height; };
    struct Record {
        std::shared_ptr<const Domain> domain;
        Info info;
        std::unique_ptr<const Image> image;
    };
public:
    class Ticket {
        friend class SourceChannel;
        std::weak_ptr<const Record> target_;
    public:
        // Existence is not readiness: only Complete may match a pending record.
        explicit operator bool() const noexcept { return !target_.expired(); }
    };
    class Frame {
        friend class SourceChannel;
        std::shared_ptr<const Record> owner_;
    public:
        explicit operator bool() const noexcept { return bool(owner_); }
        Info Inspect() const noexcept { return owner_ ? owner_->info : Info{}; }
        const Image& Pixels() const {
            if (!owner_) throw std::logic_error("empty diagnostic frame");
            return *owner_->image;
        }
    };
    using Gate = SnapshotPair<Frame>;
    using Result = typename Gate::Result;

    explicit SourceChannel(uint64_t generation) : generation_(generation), gate_(generation, 640, 360) {}
    SourceChannel(const SourceChannel&) = delete;
    SourceChannel& operator=(const SourceChannel&) = delete;

    template<class Clock> Ticket Publish(std::unique_ptr<const Image> image, Clock now) {
        if (busy_ || stopped_ || !image || pending_) { Cancel(); return {}; }
        Scope active(busy_);
        try {
            const int64_t stamp = now();
            if (stopped_ || stamp <= last_ || stamp > INT64_MAX - Gate::Lifetime) {
                Cancel(); return {};
            }
            pending_.owner_ = std::make_shared<Record>(Record{
                domain_, {generation_, stamp, 640, 360}, std::move(image)});
            last_ = stamp;
            Ticket ticket;
            ticket.target_ = pending_.owner_;
            return ticket;
        } catch (...) { Cancel(); throw; }
    }

    // Numeric generation and sequence can coincide in different channels.
    // A stale, foreign or replayed ticket must never release the pending owner.
    template<class Clock, class Decode>
    Result Complete(const Ticket& ticket, Clock now, Decode decode) {
        if (busy_ || !pending_ || ticket.target_.lock() != pending_.owner_) {
            Cancel(); return Result::Lost;
        }
        Scope active(busy_);
        Frame owned = std::move(pending_);
        if (stopped_) return Result::Lost; // retirement only, no clock or decode
        try {
            const auto stamp = owned.Inspect().captureTime;
            const int64_t firstRead = now();
            if (stopped_) return Result::Lost;
            const int id = decode(owned.Pixels());
            if (id < 0 || id > 36) { Cancel(); return Result::Lost; }
            return Check(gate_.Receive(std::move(owned), stamp, firstRead, static_cast<uint32_t>(id)));
        } catch (...) { Cancel(); throw; }
    }

    template<class Prepare, class Clock>
    Result Consume(int64_t entry, Prepare prepare, Clock clock) {
        if (busy_ || pending_) { Cancel(); return Result::Lost; }
        Scope active(busy_);
        try {
            return Check(gate_.Consume(entry, std::move(prepare), [this] { return !stopped_; }, std::move(clock)));
        } catch (...) { Cancel(); throw; }
    }

    void Cancel() noexcept { stopped_ = true; gate_.Stop(); }
    bool Drained() const noexcept {
        return stopped_ && !busy_ && !pending_ && domain_.use_count() == 1;
    }
private:
    struct Scope {
        bool& busy;
        explicit Scope(bool& b) : busy(b) { busy = true; }
        ~Scope() { busy = false; }
    };
    Result Check(Result result) noexcept {
        if (result == Result::Invalid || result == Result::Lost) Cancel();
        return result;
    }
    const std::shared_ptr<const Domain> domain_ = std::make_shared<Domain>();
    const uint64_t generation_;
    Gate gate_;
    Frame pending_;
    int64_t last_ = 0;
    bool stopped_ = false, busy_ = false;
};
}