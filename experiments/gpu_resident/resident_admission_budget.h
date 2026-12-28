#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

// Accounting policy, NOT a VRAM measurement. Host must supply a conservative job
// charge including native resources and overhead, after reserving separate capacity
// for model/provider, capture history and display resources. No production defaults.
class ResidentAdmissionBudget {
    struct State {
        std::mutex mutex;
        uint64_t bytes = 0;
        uint32_t jobs = 0;
    };
public:
    struct Limits {
        uint64_t totalBytes, perJobBytes;
        uint32_t maxJobs, maxWidth, maxHeight;
    };
    struct Usage { uint64_t bytes; uint32_t jobs; };
    // capacityBytes is a fresh pressure ceiling, not a refund of retained credit.
    struct Quote { uint64_t bytes = 0, capacityBytes = 0; };
    // Called under the accounting mutex. Must not reenter this budget. The domain
    // is an identity only; the policy itself must retain its allocation device.
    using Policy = std::function<Quote(uint32_t, uint32_t, const void*)>;
    class Reservation final {
    public:
        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;
        ~Reservation() {
            if (!charged_) return;
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->bytes -= bytes_; --state_->jobs;
        }
        uint32_t Width() const noexcept { return width_; }
        uint32_t Height() const noexcept { return height_; }
        uint64_t Bytes() const noexcept { return bytes_; }
    private:
        friend class ResidentAdmissionBudget;
        Reservation(std::shared_ptr<State> state, uint64_t bytes, uint32_t width, uint32_t height)
            : state_(std::move(state)), bytes_(bytes), width_(width), height_(height) {}
        std::shared_ptr<State> state_;
        const uint64_t bytes_;
        const uint32_t width_, height_;
        bool charged_ = false;
    };
    using Ticket = std::unique_ptr<Reservation>;
    bool Owns(const Ticket& ticket) const noexcept {
        return ticket && ticket->charged_ && ticket->state_ == state_;
    }
    explicit ResidentAdmissionBudget(Limits limits, Policy policy = {}) : limits_(limits), policy_(std::move(policy)) {
        if (!limits.totalBytes || !limits.perJobBytes || limits.perJobBytes > limits.totalBytes ||
            !limits.maxJobs || !limits.maxWidth || !limits.maxHeight ||
            limits.maxWidth > 16384 || limits.maxHeight > 16384)
            throw std::invalid_argument("invalid resident admission limits");
    }
    ResidentAdmissionBudget(const ResidentAdmissionBudget&) = delete;
    ResidentAdmissionBudget& operator=(const ResidentAdmissionBudget&) = delete;
    Ticket TryReserve(uint32_t width, uint32_t height, const void* allocationDomain = nullptr) {
        if (!width || !height || width > limits_.maxWidth || height > limits_.maxHeight) return {};
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->jobs >= limits_.maxJobs) return {};
        const auto quote = policy_ ? policy_(width, height, allocationDomain) : Quote{limits_.perJobBytes, limits_.totalBytes};
        if (!quote.bytes || quote.bytes > limits_.perJobBytes || state_->bytes > quote.capacityBytes ||
            quote.bytes > quote.capacityBytes - state_->bytes) return {};
        // Subtraction avoids overflow, including at UINT64_MAX.
        if (quote.bytes > limits_.totalBytes - state_->bytes) return {};
        Ticket ticket(new Reservation(state_, quote.bytes, width, height));
        state_->bytes += quote.bytes; ++state_->jobs; ticket->charged_ = true;
        return ticket;
    }
    Usage Inspect() const {
        std::lock_guard<std::mutex> lock(state_->mutex); return {state_->bytes, state_->jobs};
    }
private:
    const Limits limits_;
    const Policy policy_;
    std::shared_ptr<State> state_ = std::make_shared<State>();
};