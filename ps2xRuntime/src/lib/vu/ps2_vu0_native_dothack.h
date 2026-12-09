#pragma once
// LOCAL PATCH (.hack//INFECTION): the game's VU0 bounding-box micro programs in C++ (ps2_vu0_native_dothack.cpp).
#include "ps2_runtime.h"

#include <atomic>
#include <cstdint>

namespace ps2x::vu0n
{
    extern std::atomic<uint64_t> g_runs;
    extern std::atomic<uint64_t> g_declined;
    extern std::atomic<uint64_t> g_mismatches;

    bool enabled();  // PS2X_VU0_NATIVE (on unless 0)
    bool checking(); // PS2X_VU0_NATIVE_CHECK
    // Runs the micro program at startPC natively when it is one of the game's; false leaves ctx for the interpreter.
    bool run(R5900Context *ctx, const uint8_t *code, uint8_t *data, uint32_t startPC);
    // True when both left the same state; prints the first differences.
    bool compare(const R5900Context &native, const R5900Context &interpreter, const uint8_t *nativeData,
                 const uint8_t *interpreterData, uint32_t startPC);
}
