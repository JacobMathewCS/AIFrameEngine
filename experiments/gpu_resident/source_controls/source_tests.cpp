#include "source_channel.h"
#include <iostream>

namespace {
void Check(bool ok) { if (!ok) throw std::runtime_error("source control failed"); }
struct Image {
    inline static int live = 0;
    const int marker;
    explicit Image(int id) : marker(id) { ++live; }
    Image(const Image&) = delete;
    ~Image() { --live; }
};
using Source = ResidentProbe::SourceChannel<Image>;
using R = Source::Result;
constexpr int64_t A = 10000000, B = A + 500000;
auto At(int64_t t) { return [t] { return t; }; }
int Decode(const Image& image) { return image.marker; }
Source::Ticket Publish(Source& s, int id, int64_t stamp) {
    auto t = s.Publish(std::make_unique<Image>(id), At(stamp));
    Check(bool(t));
    return t;
}
void RetireOnly(Source& s, const Source::Ticket& ticket) {
    auto forbiddenClock = [] { Check(false); return A; };
    auto forbiddenRead = [](const Image&) { Check(false); return 0; };
    Check(s.Complete(ticket, forbiddenClock, forbiddenRead) == R::Lost);
    Check(!ticket && s.Drained());
}
void Isolation() {
    for (uint64_t generation : {7u, 8u}) {
        Source a(7), b(generation);
        // Same publication ordinal, timestamp and content, even same generation.
        auto first = Publish(a, 1, A), foreign = Publish(b, 1, A);
        Check(a.Complete(foreign, At(A), Decode) == R::Lost);
        Check(!a.Drained() && first && foreign && Image::live == 2);
        RetireOnly(a, first);
        Check(b.Complete(foreign, At(A), Decode) == R::Anchor);
        b.Cancel();
        Check(b.Drained() && !foreign && !Image::live);
    }
    Source s(7);
    auto first = Publish(s, 1, A);
    auto copy = first;
    Check(s.Complete(first, At(A), Decode) == R::Anchor);
    auto second = Publish(s, 2, B);
    Check(copy && s.Complete(copy, At(B), Decode) == R::Lost);
    Check(!s.Drained() && second && !copy && Image::live == 1);
    RetireOnly(s, second);
    Source restarted(7);
    auto fresh = Publish(restarted, 1, A);
    Check(restarted.Complete(first, At(A), Decode) == R::Lost);
    RetireOnly(restarted, fresh);
}
void Timing() {
    Source s(1);
    Check(s.Complete(Publish(s, 1, A), At(A - 1), Decode) == R::Future);
    Check(s.Complete(Publish(s, 1, B), At(B), Decode) == R::Content);
    Check(s.Complete(Publish(s, 2, B + 1), At(B + 2000001), Decode) == R::Stale);
    Check(s.Complete(Publish(s, -1, B + 3000000), At(B + 3000000), Decode) == R::Lost);
    Check(s.Drained());
    for (int64_t post : {A + 1999999, A + 2000000}) {
        Source pair(7);
        Check(pair.Complete(Publish(pair, 1, A), At(A), Decode) == R::Anchor);
        Check(pair.Complete(Publish(pair, 2, B), At(B), Decode) == R::Ready);
        int calls = 0;
        auto prepare = [&](const auto& frames, int64_t deadline) {
            ++calls;
            Check(frames[0].Pixels().marker == 1 && frames[1].Pixels().marker == 2);
            Check(deadline == B + 2000000);
            return true;
        };
        Check(pair.Consume(B, prepare, At(post)) == (post - A == 2000000 ? R::Expired : R::Verified));
        Check(pair.Consume(post, prepare, At(post)) == R::Missing && calls == 1);
        pair.Cancel();
        Check(pair.Drained());
    }
}
void Cancellation() {
    Source s(7);
    auto ticket = Publish(s, 1, A);
    s.Cancel();
    Check(!s.Drained() && Image::live == 1);
    RetireOnly(s, ticket);
    for (int mode = 0; mode < 3; ++mode) {
        Source pair(7);
        Source::Frame alias;
        Check(pair.Complete(Publish(pair, 1, A), At(A), Decode) == R::Anchor);
        Check(pair.Complete(Publish(pair, 2, B), At(B), Decode) == R::Ready);
        auto prepare = [&](const auto& frames, int64_t) {
            alias = frames[0];
            if (mode == 0) pair.Cancel();
            if (mode == 1) throw std::logic_error("injected");
            if (mode == 2) Check(!pair.Publish(std::make_unique<Image>(3), At(B + 1)));
            Check(!pair.Drained());
            return true;
        };
        try { Check(pair.Consume(B, prepare, At(B)) == R::Lost && mode != 1); }
        catch (const std::logic_error&) { Check(mode == 1); }
        Check(!pair.Drained() && Image::live == 1 && alias.Pixels().marker == 1);
        alias = {};
        Check(pair.Drained());
    }
}
}
int main() {
    Isolation(); Timing(); Cancellation(); Check(!Image::live);
    std::cout << "PASS publication identity, timing and cancellation\n";
}