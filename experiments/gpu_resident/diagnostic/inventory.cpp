#include "dxgi_probe.h"
#include <iostream>

// Inventory only. No graphics device creation, capture, or automatic pin updates.
int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || wcscmp(argv[1], L"--inventory-10de-2520")) return 2;
    try {
        const auto a = ResidentProbe::UniqueAdapter(0x10de, 0x2520);
        const auto d = ResidentProbe::Describe(a.Get());
        std::wcout << d.name << L'\n' << d.vendor << L' ' << d.device << L' ' << d.subsystem << L' '
            << d.revision << L' ' << d.driver << L' ' << d.luid.low << L' ' << d.luid.high << L' '
            << d.bus << L' ' << d.slot << L' ' << d.function << L'\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}