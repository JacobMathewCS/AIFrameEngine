#pragma once
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

// Diagnostic CPU wall-clock boundaries only; never GPU execution durations.
// No resource references, callbacks, output, allocation or cross-thread sharing.
namespace ResidentSubmissionTiming {
enum class Point : size_t { Begin, BridgeBegin, BridgeEnd, FiniteEnd,
    ReconstructionEnd, HandoffEnd, OutputEnd, ProducerBegin, ProducerEnd, End, Count };
enum class BridgePoint : size_t { Begin, ValidationEnd, ContextFenceEnd,
    Resize0End, Shared0End, Snapshot0End, Recording0End,
    Resize1End, Shared1End, Snapshot1End, Recording1End, ProducerEnd, JoinedEnd, Count };
#if defined(AIFRAME_BRIDGE_TIMING) && !defined(AIFRAME_SUBMISSION_TIMING)
#error Bridge timing requires submission timing
#endif
enum class JoinedPoint : size_t { Begin, ValidationEnd, Pack0End, Pack1End,
    RecordingEnd, InputsEnd, End, Count };
enum class PackPoint : size_t { Begin, ValidationEnd, BuffersEnd, CompileEnd,
    RootEnd, PipelineEnd, DescriptorsEnd, Count };
enum class ReconstructionPoint : size_t { Begin, ValidationEnd, ResourcesEnd,
    RootSerializeEnd, RootEnd, VertexCompileEnd, PixelCompileEnd, PipelineEnd,
    AllocatorEnd, ListEnd, Count };
#if defined(AIFRAME_RECONSTRUCTION_TIMING) && !defined(AIFRAME_SUBMISSION_TIMING)
#error Reconstruction timing requires submission timing
#endif
#if defined(AIFRAME_PACKING_TIMING) && !defined(AIFRAME_BRIDGE_TIMING)
#error Packing timing requires bridge timing
#endif
#ifdef AIFRAME_SUBMISSION_TIMING
struct Record {
    std::array<int64_t, static_cast<size_t>(Point::Count)> times{};
    bool duplicate = false;
#ifdef AIFRAME_RECONSTRUCTION_TIMING
    std::array<int64_t, static_cast<size_t>(ReconstructionPoint::Count)> reconstruction{};
#endif
#ifdef AIFRAME_BRIDGE_TIMING
    std::array<int64_t, static_cast<size_t>(BridgePoint::Count)> bridge{};
#endif
#ifdef AIFRAME_PACKING_TIMING
    std::array<int64_t, static_cast<size_t>(JoinedPoint::Count)> joined{};
    std::array<std::array<int64_t, static_cast<size_t>(PackPoint::Count)>, 2> packs{};
    size_t packCount = 0;
#endif
};
inline thread_local Record* active = nullptr;
inline void Mark(Point point) noexcept {
    if (!active) return;
    auto& value = active->times[static_cast<size_t>(point)];
    if (value) active->duplicate = true;
    value = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() / 100;
}
class Scope final {
public:
    explicit Scope(Record& record) {
        if (active) throw std::logic_error("nested submission timing");
        record = {};
        active = &record;
        Mark(Point::Begin);
    }
    ~Scope() { Mark(Point::End); active = nullptr; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};
#else
inline void Mark(Point) noexcept {}
#endif
#ifdef AIFRAME_BRIDGE_TIMING
inline void MarkBridge(BridgePoint point) noexcept {
    if (!active) return;
    auto& value = active->bridge[static_cast<size_t>(point)];
    if (value) active->duplicate = true;
    value = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() / 100;
}
#else
inline void MarkBridge(BridgePoint) noexcept {}
#endif
#ifdef AIFRAME_PACKING_TIMING
inline void Stamp(int64_t& value) noexcept {
    if (value) active->duplicate = true;
    value = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() / 100;
}
inline void MarkJoined(JoinedPoint point) noexcept {
    if (active) Stamp(active->joined[static_cast<size_t>(point)]);
}
inline size_t BeginPack() noexcept {
    if (!active) return 2;
    if (active->packCount >= active->packs.size()) { active->duplicate = true; return 2; }
    const auto slot = active->packCount++;
    Stamp(active->packs[slot][0]);
    return slot;
}
inline void MarkPack(size_t slot, PackPoint point) noexcept {
    if (active && slot < active->packs.size()) Stamp(active->packs[slot][static_cast<size_t>(point)]);
}
#else
inline void MarkJoined(JoinedPoint) noexcept {}
inline size_t BeginPack() noexcept { return 2; }
inline void MarkPack(size_t, PackPoint) noexcept {}
#endif
#ifdef AIFRAME_RECONSTRUCTION_TIMING
inline void MarkReconstruction(ReconstructionPoint point) noexcept {
    if (!active) return;
    auto& value = active->reconstruction[static_cast<size_t>(point)];
    if (value) active->duplicate = true;
    value = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() / 100;
}
#else
inline void MarkReconstruction(ReconstructionPoint) noexcept {}
#endif
}