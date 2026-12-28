#include "submission_timing.h"
#include <thread>
#include <iostream>

int main() {
    using namespace ResidentSubmissionTiming;
    Record first;
    bool isolated = false, nestedRejected = false;
    {
        Scope scope(first);
        try { Record nested; Scope invalid(nested); }
        catch (const std::logic_error&) { nestedRejected = true; }
        std::thread thread([&] {
            isolated = active == nullptr;
            Mark(Point::BridgeBegin); // must not touch the renderer record
            Record other;
            { Scope separate(other); Mark(Point::BridgeEnd); }
            isolated = isolated && other.times[static_cast<size_t>(Point::BridgeEnd)] > 0 && active == nullptr;
        });
        thread.join();
        if (first.times[static_cast<size_t>(Point::BridgeBegin)] != 0) return 1;
        Mark(Point::BridgeBegin);
        Mark(Point::BridgeBegin);
    }
    if (!isolated || !nestedRejected || !first.duplicate || active != nullptr ||
        first.times[0] <= 0 || first.times[9] < first.times[1]) return 1;
    try { Scope scope(first); throw std::runtime_error("unwind"); }
    catch (const std::runtime_error&) {}
    if (active != nullptr || first.duplicate || first.times[1] != 0 || first.times[9] < first.times[0]) return 1;
#ifdef AIFRAME_BRIDGE_TIMING
    {
        Scope scope(first);
        std::thread thread([&] { MarkBridge(BridgePoint::Begin); });
        thread.join();
        if (first.bridge[0] != 0) return 1;
        for (size_t i = 0; i < first.bridge.size(); ++i) MarkBridge(static_cast<BridgePoint>(i));
        for (size_t i = 0; i < first.bridge.size(); ++i)
            if (first.bridge[i] <= 0 || (i && first.bridge[i] < first.bridge[i-1])) return 1;
        MarkBridge(BridgePoint::Begin);
        if (!first.duplicate) return 1;
    }
    try { Scope scope(first); MarkBridge(BridgePoint::Begin); throw std::runtime_error("bridge unwind"); }
    catch (const std::runtime_error&) {}
    if (active != nullptr || first.duplicate || first.bridge[0] <= 0 || first.bridge[1] != 0) return 1;
    { Scope scope(first); }
    for (const auto time : first.bridge) if (time != 0) return 1;
    std::cout << "PASS bridge_timing isolation=1 duplicate=1 reset=1 unwind=1 model_runs=0\n";
#endif
#ifdef AIFRAME_RECONSTRUCTION_TIMING
    MarkReconstruction(ReconstructionPoint::Begin);
    {
        Scope scope(first);
        std::thread thread([&] { MarkReconstruction(ReconstructionPoint::Begin); });
        thread.join();
        if (first.reconstruction[0]) return 1;
        for (size_t i = 0; i < first.reconstruction.size(); ++i)
            MarkReconstruction(static_cast<ReconstructionPoint>(i));
        for (size_t i = 0; i < first.reconstruction.size(); ++i)
            if (first.reconstruction[i] <= 0 || (i && first.reconstruction[i] < first.reconstruction[i-1])) return 1;
        MarkReconstruction(ReconstructionPoint::Begin);
        if (!first.duplicate) return 1;
    }
    try { Scope scope(first); MarkReconstruction(ReconstructionPoint::Begin); throw std::runtime_error("reconstruction unwind"); }
    catch (const std::runtime_error&) {}
    if (active || first.duplicate || first.reconstruction[0] <= 0 || first.reconstruction[1]) return 1;
    { Scope scope(first); }
    for (const auto time : first.reconstruction) if (time) return 1;
    std::cout << "PASS reconstruction_timing isolation=1 duplicate=1 reset=1 unwind=1 model_runs=0\n";
#endif
    std::cout << "PASS submission_timing isolation=1 nested_rejected=1 duplicate=1 unwind=1 model_runs=0\n";
#ifdef AIFRAME_PACKING_TIMING
    if (BeginPack() != 2) return 1;
    MarkPack(2, PackPoint::Begin);
    {
        Scope scope(first);
        std::thread thread([&] { MarkJoined(JoinedPoint::Begin); (void)BeginPack(); });
        thread.join();
        if (first.packCount || first.joined[0]) return 1;
        for (size_t i = 0; i < first.joined.size(); ++i) MarkJoined(static_cast<JoinedPoint>(i));
        for (size_t slot = 0; slot < 2; ++slot) {
            if (BeginPack() != slot) return 1;
            for (size_t i = 1; i < first.packs[slot].size(); ++i) MarkPack(slot, static_cast<PackPoint>(i));
            for (size_t i = 0; i < first.packs[slot].size(); ++i)
                if (first.packs[slot][i] <= 0 || (i && first.packs[slot][i] < first.packs[slot][i-1])) return 1;
        }
        if (first.duplicate || BeginPack() != 2 || !first.duplicate || first.packCount != 2) return 1;
    }
    { Scope scope(first); MarkJoined(JoinedPoint::Begin); MarkJoined(JoinedPoint::Begin); }
    if (!first.duplicate) return 1;
    { Scope scope(first); const auto slot = BeginPack(); MarkPack(slot, PackPoint::Begin); }
    if (!first.duplicate) return 1;
    try { Scope scope(first); (void)BeginPack(); throw std::runtime_error("packing unwind"); }
    catch (const std::runtime_error&) {}
    if (active || first.duplicate || first.packCount != 1) return 1;
    { Scope scope(first); }
    if (first.packCount || first.duplicate) return 1;
    for (const auto time : first.joined) if (time) return 1;
    for (const auto& pack : first.packs) for (const auto time : pack) if (time) return 1;
    std::cout << "PASS packing_timing isolation=1 duplicate=1 overflow=1 reset=1 unwind=1 model_runs=0\n";
#endif
}