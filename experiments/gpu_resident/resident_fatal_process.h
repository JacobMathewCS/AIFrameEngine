#pragma once
#include <windows.h>
#include <intrin.h>

// Process termination is NOT successful retirement. Never unwind retained GPU
// owners or run DLL detach/atexit handlers on this terminal path. Relaunch is an
// explicit external/user action, never an automatic loop in the failed process.
namespace ResidentFatalProcess {
enum class Reason : unsigned { DeviceLost = 0xA1F00001u, DrainTimeout = 0xA1F00002u };
[[noreturn]] inline void Exit(Reason reason) noexcept {
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(reason));
    // Self-termination normally never returns. Do not unwind even if it fails.
    __fastfail(7);
}
}