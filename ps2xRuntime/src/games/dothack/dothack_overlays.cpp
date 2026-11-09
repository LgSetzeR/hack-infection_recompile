// .hack//INFECTION (SLUS-20267): Metrowerks "MWo3" overlays.
//
// The game loads one of GCMN/DEMO/DESKTOP/TOPPAGE.PRG at 0x400800 through mwLoadOverlay -> mwBload. Every overlay
// is recompiled separately (tools/dothack/mkovl.py + ovlpost.py) with an ovl_<name>_ prefix, since they all share the
// same addresses. After mwBload has read a file we look at its MWo3 header and swap the functions registered in the
// overlay range, before mwLoadOverlay runs the overlay's static constructors.

#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include <ps2_recompiled_functions.h>

#include <cstdio>
#include <cstring>

extern uint32_t g_ps2GuestHeapEndOverride;

void ps2xRegisterOverlay_gcmn(PS2Runtime &runtime);
void ps2xRegisterOverlay_demo(PS2Runtime &runtime);
void ps2xRegisterOverlay_desktop(PS2Runtime &runtime);
void ps2xRegisterOverlay_toppage(PS2Runtime &runtime);

namespace
{
    constexpr uint32_t kOverlayBase = 0x00400800u;
    constexpr uint32_t kOverlayEnd = 0x00730600u; // start of the heap section
    constexpr uint32_t kMwBload = 0x001001C0u;

    int g_current = 0;

    void selectOverlay(PS2Runtime &runtime, int kind, const char *name)
    {
        if (kind == g_current)
            return;
        runtime.unregisterFunctionRange(kOverlayBase, kOverlayEnd);
        switch (kind)
        {
        case 1: ps2xRegisterOverlay_gcmn(runtime); break;
        case 2: ps2xRegisterOverlay_demo(runtime); break;
        case 3: ps2xRegisterOverlay_desktop(runtime); break;
        case 4: ps2xRegisterOverlay_toppage(runtime); break;
        default:
            std::fprintf(stderr, "[dothack] unknown overlay kind %d (%s)\n", kind, name);
            g_current = 0;
            return;
        }
        g_current = kind;
        std::fprintf(stderr, "[dothack] overlay %s (kind %d) active\n", name, kind);
    }

    void hookMwBload(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t buffer = GPR_U32(ctx, 5);
        mwBload_0x1001c0(rdram, ctx, runtime);
        const uint32_t phys = buffer & 0x01FFFFFFu;
        if (phys + 0x40u > PS2_RAM_SIZE)
            return;
        const uint8_t *hdr = rdram + phys;
        if (std::memcmp(hdr, "MWo3", 4) != 0)
            return;
        uint32_t kind = 0, load = 0;
        std::memcpy(&kind, hdr + 4, 4);
        std::memcpy(&load, hdr + 8, 4);
        char name[33] = {};
        std::memcpy(name, hdr + 0x20, 32);
        if (load != kOverlayBase)
        {
            std::fprintf(stderr, "[dothack] overlay %s loads at 0x%x, expected 0x%x\n", name, load, kOverlayBase);
            return;
        }
        selectOverlay(*runtime, static_cast<int>(kind), name);
    }

    void applyDothackInfection(PS2Runtime &runtime)
    {
        runtime.replaceFunction(kMwBload, &hookMwBload);
        // ccHeap::InitFirst mallocs one ~25 MB pool from the end of the program; the runtime heap must reach the
        // bottom of the main thread's stack (32 KB at the top of RAM) like the kernel's.
        g_ps2GuestHeapEndOverride = 0x01FF8000u;
    }
}

PS2_REGISTER_GAME_OVERRIDE(".hack//INFECTION overlays", "SLUS_202.67", 0x00100008u, 0u, applyDothackInfection);
