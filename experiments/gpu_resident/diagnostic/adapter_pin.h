#pragma once
#include <cstdint>
#include <stdexcept>
#include <string>

namespace ResidentProbe {
struct Luid {
    uint32_t low;
    int32_t high;
    bool operator==(Luid other) const noexcept { return low == other.low && high == other.high; }
};

struct AdapterPin {
    std::wstring name;
    uint32_t vendor, device, subsystem, revision;
    int64_t driver;
    Luid luid;
    uint32_t bus, slot, function;

    bool valid() const noexcept {
        return !name.empty() && vendor && device && subsystem && driver > 0 && (luid.low || luid.high)
            && bus < 256 && slot < 32 && function < 8;
    }
    bool operator==(const AdapterPin& b) const noexcept {
        return valid() && name == b.name && vendor == b.vendor && device == b.device &&
            subsystem == b.subsystem && revision == b.revision && driver == b.driver &&
            luid == b.luid && bus == b.bus && slot == b.slot && function == b.function;
    }
};

// Require the same immutable pin at every boundary. Never learn the expected
// identity from a renderer, session or device that is being checked.
template<class Config>
void CheckOwner(const AdapterPin& pin, const Config& config) {
    if (!pin.valid() || config.allowSoftwareAdapter || config.allowJobAdmission ||
        config.vendorId != pin.vendor || config.deviceId != pin.device || config.driverVersion != pin.driver ||
        !(pin.luid == Luid{config.adapterLuidLow, config.adapterLuidHigh}))
        throw std::runtime_error("owner configuration drift");
}

inline void CheckDevices(const AdapterPin& pin, const AdapterPin& renderer, Luid compute) {
    if (!(pin == renderer) || !(pin.luid == compute)) throw std::runtime_error("device drift");
}
}