#include "adapter_pin.h"
#include "paint_marker.h"
#include <array>
#include <iostream>

namespace {
using namespace ResidentProbe;
void Require(bool ok) {
    if (!ok) throw std::logic_error("diagnostic test failed");
}
template<class F> void Reject(F operation) {
    try { operation(); } catch (const std::runtime_error&) { return; }
    throw std::logic_error("accepted drift");
}
void Identity() {
    const AdapterPin pin{L"synthetic", 1, 2, 3, 4, 5, {0xffffffffu, -1}, 6, 7, 0};
    CheckDevices(pin, pin, pin.luid);
    Reject([&] { CheckDevices(pin, pin, {0xffffffffu, 0}); });
    Reject([&] { CheckDevices(pin, pin, {1, -1}); });
    auto other = pin;
    for (auto* field : {&other.vendor, &other.device, &other.subsystem, &other.revision,
                        &other.bus, &other.slot, &other.function, &other.luid.low}) {
        ++*field;
        Reject([&] { CheckDevices(pin, other, pin.luid); });
        other = pin;
    }
    other.luid.high = 0;
    Reject([&] { CheckDevices(pin, other, pin.luid); });
    other = pin; other.name.clear();
    Reject([&] { CheckDevices(pin, other, pin.luid); });
    other = pin; ++other.driver;
    Reject([&] { CheckDevices(pin, other, pin.luid); });
    other.luid = {};
    Reject([&] { CheckDevices(other, other, other.luid); });
    struct Settings {
        uint32_t vendorId = 1, deviceId = 2, adapterLuidLow = 0xffffffffu;
        int32_t adapterLuidHigh = -1;
        int64_t driverVersion = 5;
        bool allowSoftwareAdapter = false, allowJobAdmission = false;
    } owner;
    CheckOwner(pin, owner);
    owner.adapterLuidHigh = 0;
    Reject([&] { CheckOwner(pin, owner); });
    owner = {}; owner.allowSoftwareAdapter = true;
    Reject([&] { CheckOwner(pin, owner); });
    owner = {}; owner.allowJobAdmission = true;
    Reject([&] { CheckOwner(pin, owner); });
}
void Markers() {
    constexpr size_t pitch = 320;
    std::array<uint8_t, pitch * 2 * Cell> image{};
    auto decode = [&] { return Decode(image.data(), pitch, image.size()); };
    Require(decode() == -1);
    for (unsigned i = 0; i < 8; ++i) {
        for (unsigned y = 0; y < 2 * Cell; ++y)
            for (unsigned x = 0; x < Strip * 4; ++x)
                image[y * pitch + x] = Level(i, x / (4 * Cell), y >= Cell);
        Require(decode() == (i <= PaintCount ? static_cast<int>(i) : -1));
        for (unsigned row = 0; row < 2; ++row) {
            for (unsigned col = 0; col < 8; ++col) {
                auto& b = image[(row * Cell + 4) * pitch + (col * Cell + 4) * 4 + 1];
                b ^= 0xff;
                Require(decode() == -1);
                b ^= 0xff;
            }
        }
    }
    Require(Decode(nullptr, pitch, image.size()) == -1);
    Require(Decode(image.data(), 255, image.size()) == -1);
    Require(Decode(image.data(), pitch, image.size() - 1) == -1);
    Require(Decode(image.data(), SIZE_MAX, image.size()) == -1);
}
}
int main() {
    Identity();
    Markers();
    std::cout << "PASS adapter and marker controls\n";
}