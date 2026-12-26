#include "snapshot_pair.h"
#include <iostream>
#include <memory>

namespace {
struct Frame {
    struct Info { uint64_t generation; int64_t captureTime; uint32_t width, height; };
    std::shared_ptr<Info> owner;
    explicit operator bool() const noexcept { return bool(owner); }
    Info Inspect() const { return *owner; }
};
Frame Make(int64_t time) {
    return {std::make_shared<Frame::Info>(Frame::Info{1, time, 640, 360})};
}
using Gate = ResidentProbe::SnapshotPair<Frame>;
using R = Gate::Result;
constexpr int64_t A = 10000000, B = A + 200000, End = A + 2000000;
void Check(bool ok) { if (!ok) throw std::runtime_error("snapshot test"); }
void Prime(Gate& g) {
    Check(g.Receive(Make(A), A, A, 1) == R::Anchor);
    Check(g.Receive(Make(B), B, B, 2) == R::Ready);
}
R Attempt(Gate& g, int64_t entry, int64_t fresh) {
    return g.Consume(entry, [](const auto& pair, int64_t deadline) {
        Check(pair[0].Inspect().captureTime == A && pair[1].Inspect().captureTime == B);
        Check(deadline == B + 2000000);
        return true;
    }, [] { return true; }, [fresh] { return fresh; });
}
void Timing() {
    for (int64_t gap : {199999, 200000, 1999999, 2000000}) {
        Gate g(1, 640, 360);
        Check(g.Receive(Make(A), A, A, 1) == R::Anchor);
        Check(g.Receive(Make(A + gap), A + gap, A + gap, 2) ==
              (gap >= 200000 && gap < 2000000 ? R::Ready : R::Gap));
    }
    for (auto fresh : {B - 1, B, End - 1, End, B + 2000000}) {
        Gate g(1, 640, 360);
        Prime(g);
        Check(Attempt(g, B, fresh) == (fresh < B ? R::Invalid : fresh < End ? R::Verified : R::Expired));
        Check(Attempt(g, End + 2000000, End + 2000000) == (fresh < B ? R::Lost : R::Missing));
    }
    Gate late(1, 640, 360);
    Prime(late);
    Check(Attempt(late, End, End) == R::Expired);
    Gate invalid(1, 640, 360);
    Check(invalid.Receive(Make(INT64_MAX), INT64_MAX, A, 1) == R::Invalid);
    Gate stale(1, 640, 360);
    Check(stale.Receive(Make(A), A, End, 1) == R::Stale);
    Gate future(1, 640, 360);
    Check(future.Receive(Make(A), A, A - 1, 1) == R::Future);
    Check(future.Receive(Make(A), A, A, 1) == R::Sequence);
    Check(future.Receive(Make(B), B, B, 1) == R::Content);
    Check(future.Receive(Make(End), End, End, 2) == R::Anchor);
}
void ContentAndLoss() {
    Gate g(1, 640, 360);
    Check(g.Receive(Make(A), A, A, 0) == R::Content);
    Check(g.Receive(Make(B), B, B, 3) == R::Anchor);
    Check(g.Receive(Make(End), End, End, 3) == R::Content);
    Check(g.Receive(Make(End + 1), End + 1, End + 1, 2) == R::Content);
    for (int i = 0; i < 5; ++i) {
        Gate gate(1, 640, 360);
        Prime(gate);
        auto bad = Make(End);
        if (i == 0) bad = {};
        if (i == 1) ++bad.owner->generation;
        if (i == 2) ++bad.owner->width;
        if (i == 3) ++bad.owner->height;
        if (i == 4) ++bad.owner->captureTime;
        Check(gate.Receive(bad, End, End, 4) == (i == 0 ? R::Lost : R::Invalid));
        Check(Attempt(gate, End, End) == R::Lost);
    }
}
void Lifetime() {
    for (int i = 0; i < 6; ++i) {
        Gate gate(1, 640, 360);
        auto x = Make(A), y = Make(B);
        std::weak_ptr<Frame::Info> left = x.owner, right = y.owner;
        Check(gate.Receive(std::move(x), A, A, 1) == R::Anchor);
        Check(gate.Receive(std::move(y), B, B, 2) == R::Ready);
        int calls = 0;
        try {
            auto result = gate.Consume(B, [&](const auto&, int64_t) {
                ++calls;
                if (i == 1) gate.Stop();
                if (i == 2) throw 2;
                if (i == 3) Check(Attempt(gate, B, B) == R::Invalid);
                Check(!left.expired() && !right.expired());
                return i != 4;
            }, [i] { return i != 5; }, [] { return B; });
            Check(i != 2 && result == (i == 0 ? R::Verified : R::Lost));
        } catch (int value) { Check(value == 2 && i == 2); }
        Check(calls == 1 && left.expired() && right.expired() == (i != 0));
        Check(Attempt(gate, B, B) == (i == 0 ? R::Missing : R::Lost));
        if (!i) Check(gate.Receive(Make(End), End, End, 3) == R::Ready);
        gate.Stop();
        Check(right.expired());
    }
}
}
int main() {
    Timing(); ContentAndLoss(); Lifetime();
    std::cout << "PASS snapshot timing, content, ownership and cancellation\n";
}