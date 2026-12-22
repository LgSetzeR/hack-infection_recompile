// .hack//INFECTION (SLUS-20267): Metrowerks "MWo3" overlays.
//
// The game loads one of GCMN/DEMO/DESKTOP/TOPPAGE.PRG at 0x400800 through mwLoadOverlay -> mwBload. Every overlay
// is recompiled separately (tools/dothack/mkovl.py + ovlpost.py) with an ovl_<name>_ prefix, since they all share the
// same addresses. After mwBload has read a file we look at its MWo3 header and swap the functions registered in the
// overlay range, before mwLoadOverlay runs the overlay's static constructors.

#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include <ps2_recompiled_functions.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <algorithm>
#include <unordered_set>
#include <unordered_map>
#include <cmath>

extern uint32_t g_ps2GuestHeapEndOverride;
extern bool g_ps2EeSuspendNoNest;
extern bool g_ps2EeNoTimeSlice;

void ps2xRegisterOverlay_gcmn(PS2Runtime &runtime);
void ps2xRegisterOverlay_demo(PS2Runtime &runtime);
void ps2xRegisterOverlay_desktop(PS2Runtime &runtime);
void ps2xRegisterOverlay_toppage(PS2Runtime &runtime);

#include <atomic>
extern std::atomic<bool> g_ps2Vu1RecordArmed; // ps2_vu1_core.cpp (LOCAL DEBUG)
void ps2xDothackVu0SelfTest(uint8_t *rdram, PS2Runtime *runtime); // dothack_vu0test.cpp (LOCAL DEBUG)
void ps2xDothackVu0LiveCompare(PS2Runtime &runtime);
void ps2xDothackVu0StubSelect(PS2Runtime &runtime);
void ps2xDothackTextInstall(PS2Runtime &runtime); // dothack_text.cpp (LOCAL PATCH: HD text)
void ps2xDothackSubtitlesInstall(PS2Runtime &runtime, uint8_t *rdram); // dothack_subtitles.cpp (LOCAL PATCH)
#include "runtime/gs/gs_hud_layout.h"

float ps2xWidescreenFactor(); // ps2_runtime.cpp

extern std::atomic<int64_t> g_ps2GuestIdleAt;
extern std::atomic<uint64_t> g_ps2GuestIdleNs; // ps2_runtime.cpp: the game's idle loop

void dothackSubtitlesOverlay(PS2Runtime &runtime); // dothack_subtitles.cpp
namespace
{
    constexpr uint32_t kOverlayBase = 0x00400800u;
    constexpr uint32_t kOverlayEnd = 0x00730600u; // start of the heap section
    constexpr uint32_t kMwBload = 0x001001C0u;

    int g_current = 0;

    // PS2X_DOTHACK_AUTONEWGAME=<n> (test aid): after the title menu (ccOpening_Control::Main, DEMO.PRG) has run n
    // frames, make it report "New Game" (2) so automated runs can reach the game without a working menu.
    constexpr uint32_t kOpeningMain = 0x004043B0u;
    PS2Runtime::RecompiledFunction g_origOpeningMain = nullptr;
    void hookOpeningMain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const long s_after = []() { const char *e = std::getenv("PS2X_DOTHACK_AUTONEWGAME"); return e ? std::atol(e) : -1; }();
        static long s_calls = 0;
        const uint32_t ra = GPR_U32(ctx, 31);
        static const bool s_trace = std::getenv("PS2X_DOTHACK_MENUTRACE") != nullptr;
        if (s_trace)
        {
            auto rd = [&](uint32_t a) { uint32_t v = 0; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
            const uint32_t self = GPR_U32(ctx, 4);
            const uint32_t pad = rd(0x0037faf0u - 0x7210u);
            uint32_t cur[7] = {rd(self + 0x1e8u), rd(self + 0x1f0u), rd(self + 0x210u), rd(pad + 0x2d0u), rd(pad + 0x2d4u), rd(pad + 0x2d8u), rd(self + 4u)};
            static uint32_t s_last[7] = {~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
            if (std::memcmp(cur, s_last, sizeof(cur)) != 0)
            {
                std::memcpy(s_last, cur, sizeof(cur));
                std::fprintf(stderr, "[menu] t=%llu self=%x state=%x sub=%x cur=%x pad=%x/%x/%x flags=%x\n",
                             static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()), self, cur[0], cur[1], cur[2], cur[3], cur[4], cur[5], cur[6]);
            }
        }
        g_origOpeningMain(rdram, ctx, runtime);
        if (s_after >= 0 && ctx->pc == ra && ++s_calls > s_after && GPR_U32(ctx, 2) == 0u)
        {
            // PS2X_DOTHACK_TITLE_CHOICE=<v>: the value reported instead of New Game's 2 (test aid).
            static const uint32_t s_choice = []() { const char *e = std::getenv("PS2X_DOTHACK_TITLE_CHOICE"); return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 0)) : 2u; }();
            std::fprintf(stderr, "[dothack] title menu: forcing choice %u\n", s_choice);
            SET_GPR_U32(ctx, 2, s_choice);
            s_calls = -1000000;
        }
    }

    // PS2X_DOTHACK_CALLTRACE=hex,hex,... (debug): count calls to overlay functions, printed every 120 calls of the first.
    struct CallCount { uint32_t addr = 0; PS2Runtime::RecompiledFunction orig = nullptr; unsigned count = 0; unsigned zero = 0; };
    CallCount g_callCounts[12];
    template <int I>
    void countCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++g_callCounts[I].count;
        if (I == 0 && (g_callCounts[0].count % 120u) == 0u)
        {
            std::fprintf(stderr, "[dothack] calls t=%llu:", static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()));
            for (const CallCount &c : g_callCounts)
                if (c.addr)
                    std::fprintf(stderr, " %x=%u/%u", c.addr, c.count, c.zero);
            std::fprintf(stderr, "\n");
        }
        const uint32_t ra = GPR_U32(ctx, 31);
        g_callCounts[I].orig(rdram, ctx, runtime);
        // Second number: calls that returned 0 in v0 (e.g. a packet allocation that failed).
        if (ctx->pc == ra && GPR_U32(ctx, 2) == 0u)
            ++g_callCounts[I].zero;
    }
    template <int I>
    void installCount(PS2Runtime &runtime, uint32_t addr)
    {
        g_callCounts[I].addr = addr;
        g_callCounts[I].orig = runtime.lookupFunction(addr);
        runtime.replaceFunction(addr, &countCall<I>);
    }

    PS2Runtime::RecompiledFunction g_origSetAnmByName = nullptr;
    void traceSetAnmByName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t self = GPR_U32(ctx, 4), stream = GPR_U32(ctx, 5), name = GPR_U32(ctx, 6), ra = GPR_U32(ctx, 31);
        char text[40] = {};
        for (int i = 0; i < 39 && name; ++i)
            if (!(text[i] = static_cast<char>(rdram[(name + i) & 0x01FFFFFFu])))
                break;
        uint32_t indexCount = 0;
        std::memcpy(&indexCount, rdram + ((stream + 0x38u) & 0x01FFFFFFu), 4);
        std::fprintf(stderr, "[dothack]   stream %x has %u index entries now (t=%llu)\n", stream, indexCount,
                     static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()));
        g_origSetAnmByName(rdram, ctx, runtime);
        uint32_t data = 0;
        std::memcpy(&data, rdram + ((self + 0xFCu) & 0x01FFFFFFu), 4);
        std::fprintf(stderr, "[dothack] ccAnm::SetAnm(self=%x stream=%x, \"%s\") from %x -> v0=%x data=%x pcOk=%d\n", self, stream, text, ra,
                     GPR_U32(ctx, 2), data, ctx->pc == ra ? 1 : 0);
    }

    PS2Runtime::RecompiledFunction g_origGetChunk = nullptr;
    void traceGetChunk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t ra = GPR_U32(ctx, 31), name = GPR_U32(ctx, 5);
        char text[40] = {};
        for (int i = 0; i < 39 && name; ++i)
            if (!(text[i] = static_cast<char>(rdram[(name + i) & 0x01FFFFFFu])))
                break;
        g_origGetChunk(rdram, ctx, runtime);
        if (ra == 0x151c88u && ctx->pc == ra)
            std::fprintf(stderr, "[dothack]   GetChunkAdrsF(\"%s\") -> %x\n", text, GPR_U32(ctx, 2));
    }

    // PS2X_DOTHACK_OBJTRACE=1 (debug): ccObj::Draw inputs (anm alpha, obj transparency, model state).
    PS2Runtime::RecompiledFunction g_origObjDraw = nullptr;
    void traceObjDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static unsigned s_n = 0;
        const uint32_t obj = GPR_U32(ctx, 4);
        if ((s_n++ % 600u) < 24u)
        {
            auto rd = [&](uint32_t a) { uint32_t v = 0; std::memcpy(&v, rdram + (a & 0x01FFFFFFu), 4); return v; };
            float tr = 0.f;
            std::memcpy(&tr, rdram + ((obj + 0x84u) & 0x01FFFFFFu), 4);
            std::fprintf(stderr, "[obj] t=%llu obj=%x alpha=%f tr=%f flags8c=%x model=%x a2=%u a0=%x 9c=%x 80=%x\n",
                         static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()), obj, ctx->f[12], tr,
                         rdram[(obj + 0x8cu) & 0x01FFFFFFu], rd(obj + 0x94u), rdram[(obj + 0xa2u) & 0x01FFFFFFu],
                         rdram[(obj + 0xa0u) & 0x01FFFFFFu], rd(obj + 0x9cu), rd(obj + 0x80u));
        }
        g_origObjDraw(rdram, ctx, runtime);
    }

    PS2Runtime::RecompiledFunction g_origBBox = nullptr;
    void traceBBox(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static unsigned s_hist[4] = {};
        static unsigned s_n = 0;
        const uint32_t ra = GPR_U32(ctx, 31);
        const uint32_t view = GPR_U32(ctx, 5), mtx = GPR_U32(ctx, 6);
        g_origBBox(rdram, ctx, runtime);
        if (ctx->pc != ra)
            return;
        ++s_hist[GPR_U32(ctx, 2) & 3u];
        if ((++s_n % 2000u) == 0u)
        {
            float m[16], v[16];
            std::memcpy(m, rdram + (mtx & 0x01FFFFFFu), 64);
            std::memcpy(v, rdram + ((view + 0xd0u) & 0x01FFFFFFu), 64);
            std::fprintf(stderr, "[bbox] t=%llu ra=%x ret0=%u ret1=%u ret2=%u ret3=%u m=[%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g] view@%x\n",
                         static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()), ra, s_hist[0], s_hist[1], s_hist[2], s_hist[3],
                         m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15], view);
            uint32_t objm = 0;
            std::memcpy(&objm, rdram + ((mtx + 0x90u) & 0x01FFFFFFu), 4);
            float o[16];
            std::memcpy(o, rdram + (objm & 0x01FFFFFFu), 64);
            std::fprintf(stderr, "[bbox]   view=[%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g] obj@%x=[%g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g]\n",
                         v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15], objm,
                         o[0], o[1], o[2], o[3], o[4], o[5], o[6], o[7], o[8], o[9], o[10], o[11], o[12], o[13], o[14], o[15]);
        }
    }

    // PS2X_DOTHACK_PCMDUMP=<file> (debug): saves the PCM blocks the movie player sends to the IOP (sewordCmd2 0x220).
    PS2Runtime::RecompiledFunction g_origSewordCmd2 = nullptr;
    void traceSewordCmd2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static FILE *s_out = []() -> FILE * { const char *p = std::getenv("PS2X_DOTHACK_PCMDUMP"); return p ? std::fopen(p, "wb") : nullptr; }();
        if (s_out)
        {
            const uint32_t src = GPR_U32(ctx, 4), size = GPR_U32(ctx, 6);
            std::fprintf(stderr, "[pcm] t=%llu TransToIOP ee=%x iop=%x size=%x wait=%u\n", static_cast<unsigned long long>(runtime->eeScheduler().currentVSyncTick()), src, GPR_U32(ctx, 5), size, GPR_U32(ctx, 7));
            if (size <= 0x10000u)
            {
                std::fwrite(rdram + (src & 0x01FFFFFFu), 1, size, s_out);
                std::fflush(s_out);
            }
        }
        g_origSewordCmd2(rdram, ctx, runtime);
    }

    void installDemoHooks(PS2Runtime &runtime)
    {
        if (std::getenv("PS2X_DOTHACK_PCMDUMP") && !g_origSewordCmd2)
        {
            g_origSewordCmd2 = runtime.lookupFunction(0x00183E00u);
            runtime.replaceFunction(0x00183E00u, &traceSewordCmd2);
        }
        if (std::getenv("PS2X_DOTHACK_OBJTRACE") && !g_origBBox)
        {
            g_origBBox = runtime.lookupFunction(0x0013E9E0u);
            runtime.replaceFunction(0x0013E9E0u, &traceBBox);
        }
        if (std::getenv("PS2X_DOTHACK_OBJTRACE") && !g_origObjDraw)
        {
            g_origObjDraw = runtime.lookupFunction(0x0013F220u);
            runtime.replaceFunction(0x0013F220u, &traceObjDraw);
        }
        static bool s_anmTraceInstalled = false;
        if (!s_anmTraceInstalled && std::getenv("PS2X_DOTHACK_ANMTRACE") && (s_anmTraceInstalled = true))
        {
            g_origGetChunk = runtime.lookupFunction(0x00144580u);
            runtime.replaceFunction(0x00144580u, &traceGetChunk);
            g_origSetAnmByName = runtime.lookupFunction(0x00151C60u);
            runtime.replaceFunction(0x00151C60u, &traceSetAnmByName);
        }
        // Installed once: DEMO.PRG loads more than once, and a second install would wrap the wrappers (endless recursion).
        static bool s_callTraceInstalled = false;
        const char *spec = s_callTraceInstalled ? nullptr : std::getenv("PS2X_DOTHACK_CALLTRACE");
        if (spec)
            s_callTraceInstalled = true;
        if (spec)
        {
            uint32_t addrs[12] = {};
            int n = 0;
            for (const char *p = spec; *p && n < 12;)
            {
                char *end = nullptr;
                addrs[n++] = static_cast<uint32_t>(std::strtoul(p, &end, 16));
                p = (end && *end == ',') ? end + 1 : (end ? end : p + 1);
                if (!end || !*end) break;
            }
            void (*inst[12])(PS2Runtime &, uint32_t) = {installCount<0>, installCount<1>, installCount<2>, installCount<3>,
                                                        installCount<4>, installCount<5>, installCount<6>, installCount<7>,
                                                        installCount<8>, installCount<9>, installCount<10>, installCount<11>};
            for (int i = 0; i < n; ++i)
                inst[i](runtime, addrs[i]);
        }
        if (!std::getenv("PS2X_DOTHACK_AUTONEWGAME") && !std::getenv("PS2X_DOTHACK_MENUTRACE"))
            return;
        // DEMO.PRG loads again after the title: hook the fresh copy, never the hook itself.
        PS2Runtime::RecompiledFunction current = runtime.lookupFunction(kOpeningMain);
        if (current != &hookOpeningMain)
            g_origOpeningMain = current;
        runtime.replaceFunction(kOpeningMain, &hookOpeningMain);
    }

    void installLogic30Hooks(PS2Runtime &runtime); // 60 fps hybrid, see below
    bool logic30Enabled();

    PS2Runtime::RecompiledFunction g_origNameEntryMain = nullptr;
    void hookNameEntryMain(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2x::hud::noteCentredScreen(runtime->eeScheduler().currentVSyncTick());
        g_origNameEntryMain(rdram, ctx, runtime);
    }

    void selectOverlay(PS2Runtime &runtime, int kind, const char *name)
    {
        if (kind == g_current)
            return;
        runtime.unregisterFunctionRange(kOverlayBase, kOverlayEnd);
        switch (kind)
        {
        case 1:
            ps2xRegisterOverlay_gcmn(runtime);
            g_ps2Vu1RecordArmed.store(true); // LOCAL DEBUG arm
            if (logic30Enabled())
                installLogic30Hooks(runtime);
            dothackSubtitlesOverlay(runtime); // the party's speech
            break;
        case 2:
            ps2xRegisterOverlay_demo(runtime);
            installDemoHooks(runtime);
            break;
        case 3:
            ps2xRegisterOverlay_desktop(runtime);
            // NameEntry_Control::Main (desktop.prg): the user / character name screen is one 4:3 block (ps2x::hud).
            g_origNameEntryMain = runtime.lookupFunction(0x00414310u);
            if (g_origNameEntryMain)
                runtime.replaceFunction(0x00414310u, &hookNameEntryMain);
            break;
        case 4: ps2xRegisterOverlay_toppage(runtime); break;
        default:
            std::fprintf(stderr, "[dothack] unknown overlay kind %d (%s)\n", kind, name);
            g_current = 0;
            return;
        }
        g_current = kind;
        ps2x::hud::forceNarrow(kind == 2 || kind == 3 || kind == 4);
        ps2x::hud::flatScreen(kind == 3 || kind == 4); // the desktop and the login: all interface, no post effects on it // widescreen: the title menus, the desktop and The World login are 2D screens (ps2x::hud)
        ps2x::hud::desktopLayout(kind == 3);
        ps2x::hud::loginLayout(kind == 4);
        std::fprintf(stderr, "[dothack] overlay %s (kind %d) active\n", name, kind);
    }

    // LOCAL PATCH: widescreen. sceMpegGetPicture decodes a movie frame: while movies play the picture stays 4:3 between
    // bars (the 2D screens around them are shown wide, background stretched).
    PS2Runtime::RecompiledFunction g_origMpegGetPicture = nullptr;
    void hookMpegGetPicture(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ps2x::hud::noteMovieFrame(runtime->eeScheduler().currentVSyncTick());
        g_origMpegGetPicture(rdram, ctx, runtime);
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

    // The overlay loader runs the new overlay's static constructors through __initialize_cpp_rts right after loading it.
    // hookMwBload selects the overlay after mwBload returns, but mwBload blocks on the disc: when its thread is
    // switched out in there, the call returns to the hook early (nothing loaded yet) and the thread later resumes inside
    // mwBload without passing through the hook again. The overlay then stayed unregistered and its first constructor was
    // a jump to nowhere (black screen after New Game or after the name entry, depending on timing). Checking again here,
    // before any overlay code runs, does not depend on how mwBload returned.
    constexpr uint32_t kInitializeCppRts = 0x0010BD50u;
    PS2Runtime::RecompiledFunction g_origInitializeCppRts = nullptr;

    void hookInitializeCppRts(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint8_t *hdr = rdram + kOverlayBase;
        const uint32_t table = GPR_U32(ctx, 4);
        if (table >= kOverlayBase && table < kOverlayEnd && std::memcmp(hdr, "MWo3", 4) == 0)
        {
            uint32_t kind = 0, load = 0;
            std::memcpy(&kind, hdr + 4, 4);
            std::memcpy(&load, hdr + 8, 4);
            char name[33] = {};
            std::memcpy(name, hdr + 0x20, 32);
            if (load == kOverlayBase)
                selectOverlay(*runtime, static_cast<int>(kind), name);
        }
        g_origInitializeCppRts(rdram, ctx, runtime);
    }

    // sceDevctl goes to the IOP's FILEIO through SIF RPC and waits on a semaphore that _sceFs_Rcv_Intr signals; the
    // runtime handles the rest of the EE file API on the host (sceOpen/sceRead/...), so that interrupt never comes.
    // mwBload only uses it to set the drive's read mode: report success and clear the output buffer.
    constexpr uint32_t kSceDevctl = 0x00120218u;

    void hookSceDevctl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t sp = GPR_U32(ctx, 29);
        const uint32_t buf = GPR_U32(ctx, 8);  // $t0 (EABI 5th argument)
        const uint32_t buflen = GPR_U32(ctx, 9); // $t1
        (void)sp;
        if (buf != 0u && buflen != 0u && buflen <= 0x1000u)
            std::memset(rdram + (buf & 0x01FFFFFFu), 0, buflen);
        SET_GPR_U32(ctx, 2, 0u);
        ctx->pc = GPR_U32(ctx, 31);
    }

    // On hardware sceGsSyncV busy-polls the GS, so while the main thread (priority 0) waits for VSync no lower
    // priority thread runs. The runtime blocks it instead, and the game's idle thread (ccThEndProcess, priority 127)
    // then calls WakeupThread(main) in a tight loop: the wakeup count reached hundreds of thousands, main's
    // SleepThread stopped sleeping, and the movie reader thread (priority 20) never ran again. Drop wakeups that a
    // lower priority thread aims at a thread waiting for VSync: on hardware that waker could not have been running.
    constexpr uint32_t kWakeupThread = 0x001197D0u;
    PS2Runtime::RecompiledFunction g_originalWakeupThread = nullptr;

    // LOCAL PATCH (60 fps, hybrid): with PS2X_DOTHACK_FPS=60 the game draws every vsync, but where it asked for 30 fps
    // (SetFrameRate 2) its logic still steps once per frame. ccThControl (0x15A5C0) wakes each ccTscb task once per
    // frame; on every other frame wake only the display tasks, so logic keeps its original 30 steps per second.
    // On by default (it only acts with PS2X_DOTHACK_FPS=60 where the game asked for 30); PS2X_DOTHACK_LOGIC30=0 turns it off.
    bool logic30Enabled()
    {
        static const bool s_on = []() { const char *v = std::getenv("PS2X_DOTHACK_LOGIC30"); return !v || v[0] != '0'; }();
        return s_on;
    }
    bool g_logicFrameSkipped = false; // this frame's logic tasks stay asleep
    bool g_logic30Active = false;     // the game asked for 30 fps and logic30 halves its logic
    bool g_menuOpen = false; // ccMenuCtrl mode != -1 (set by ccSystem::Ctrl each round)
    // With a menu open (ccMenuCtrl mode != -1) the logic draws the menu through many functions and changes the scene each
    // frame, which a replay cannot reproduce. Then a skipped frame wakes no task at all and ccSystem::Ctrl presents
    // nothing new (no swap, no DMA): the last logic frame stays on screen, as on the PS2 at 30 fps.
    bool g_roundDuplicate = false;   // the tasks of the round about to run all stay asleep
    bool g_presentDuplicate = false; // this ccSystem::Ctrl keeps the previous picture
    template <uint32_t Func>
    struct SkipOnDuplicate
    {
        static inline PS2Runtime::RecompiledFunction orig = nullptr;
        static void hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_presentDuplicate)
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            orig(rdram, ctx, runtime);
        }
    };

    // The logic tasks also draw: ccPlayer::Main ends in ccChar::Draw, the HUD comes from ccMenuCtrl::Disp. On a logic
    // frame their draw calls are recorded with their arguments; on the next (skipped) frame they are replayed after the
    // field is drawn, so characters and HUD are drawn again from the same state instead of vanishing.
    struct RecordedDraw
    {
        uint32_t func;
        __m128i gpr[8]; // a0-a3, t0-t3 (EABI arguments)
        float fpr[8];   // f12-f19
        uint32_t scene[2]; // ccStreamDrawLayerList::Draw: the scene globals gp-0x722C / gp-0x7218 it ran with
    };
    // ccStream::PlaySceneMain (event scenes played from a stream) points the globals at gp-0x722C and gp-0x7218 to the
    // scene's own (camera, view) around ccStreamDrawLayerList::Draw, then puts the field's back: the replay does the same.
    constexpr uint32_t kStreamLayerDraw = 0x00148400u, kSceneGlobalA = 0x003788C4u, kSceneGlobalB = 0x003788D8u;
    unsigned g_roundCounter = 0;     // bumped by ccSystem::Ctrl for each round
    unsigned g_roundPrepared = ~0u;  // round whose start was handled
    uint32_t g_streamViewLogic = 0u; // the scene's ccView drawn on the last logic frame (extrapolated like the field's)
    bool g_streamDrawnOnLogic = false; // the last logic frame drew a stream scene
    // LOCAL PATCH: event scenes decode their next state after drawing. ccStream::PlaySceneMain draws state k, then decodes
    // k+1 into the objects' coords (DecodeF_Obj), so on the in-between frame memory already holds the next pose: the coords
    // set after the logic frame's ccStreamDrawLayerList::Draw are drawn midway between k and k+1 (exact, no guess).
    // Extrapolated from k+1 they were drawn at k+1.5 and then stepped back to k+1: the characters' ghost.
    std::unordered_set<uint32_t> g_coordSetAfterStreamDraw;
    int g_sceneMidCount = 0; // for the motion log
    int g_sceneShearCount = 0; // scene locals that are not a rotation times per-axis scale (lerped instead)
    float g_sceneMaxTurn = 0.0f; // largest midway turn (degrees) since the last motion log
    // Event scenes pause ccThFieldDisp, so no task runs on their in-between frames: there the replay runs in ccThControl,
    // when it goes back to SleepThread after its round of wakeups (kCtrlSleepReturn).
    constexpr uint32_t kSleepThread = 0x001197C0u, kCtrlSleepReturn = 0x0015A5D8u;
    PS2Runtime::RecompiledFunction g_origSleepThread = nullptr;
    bool g_sceneHostPending = false; // this in-between round replays from ccThControl
    std::vector<RecordedDraw> g_recordedDraws;
    // ccMessage::Disp is not only a draw: it steps the box (text reveal +0x2C, its phase counter +0x2E, open/close fades,
    // the ccMenuWindow inside at +0x1B0). Replayed as is it stepped it a second time, the text ran twice as fast and the
    // event box glitched by a virus (green on even phases) showed green on logic frames, blue on the in-between ones.
    // The replay runs it on the bytes it had on the logic frame and puts the current ones back after.
    constexpr uint32_t kMessageDisp = 0x001A4730u, kMessageStateSize = 0x300u;
    struct DrawState { size_t draw; uint32_t addr; uint8_t bytes[kMessageStateSize]; };
    std::vector<DrawState> g_drawStates;
    struct { bool pending = false; uint32_t addr = 0; uint8_t bytes[kMessageStateSize]; } g_drawStateRestore;
    void saveDrawState(uint8_t *rdram, size_t draw, uint32_t addr)
    {
        if (addr == 0u || addr >= 0x02000000u - kMessageStateSize || g_drawStates.size() >= 64u)
            return;
        DrawState &state = g_drawStates.emplace_back();
        state.draw = draw;
        state.addr = addr;
        std::memcpy(state.bytes, rdram + addr, kMessageStateSize);
    }
    void restoreDrawState(uint8_t *rdram)
    {
        if (!g_drawStateRestore.pending)
            return;
        std::memcpy(rdram + g_drawStateRestore.addr, g_drawStateRestore.bytes, kMessageStateSize);
        g_drawStateRestore.pending = false;
    }
    void swapInDrawState(uint8_t *rdram, size_t draw)
    {
        for (const DrawState &state : g_drawStates)
            if (state.draw == draw)
            {
                g_drawStateRestore.pending = true;
                g_drawStateRestore.addr = state.addr;
                std::memcpy(g_drawStateRestore.bytes, rdram + state.addr, kMessageStateSize);
                std::memcpy(rdram + state.addr, state.bytes, kMessageStateSize);
                return;
            }
    }
    bool g_replayingDraws = false;
    int g_logicWork = 0, g_replayWork = 0;
    bool g_replayRan = false;
    bool g_fieldDispOnLogic = false; // ccThFieldDisp ran on the last logic frame (the replay has somewhere to run)
    int g_holdRepeat = 0; // logic frames whose in-between frames still repeat the picture after something was missing
    bool g_skippedTaskThread[256] = {}; // threads of the ccTscb tasks that sleep through skipped frames: only their draws are recorded
    bool g_taskThread[256] = {};        // every thread ccThControl wakes (ccTscb tasks)
    uint32_t g_threadTaskFunc[256] = {}; // the ccTscb function each task thread last ran (for the logic30 log)
    bool g_foreignDraw = false;         // a logic frame drew from a thread outside the tasks (ccLoadDispTh...): no redraw next
    int g_ctrlThread = -1;              // the main loop thread (runs ccSystem::Ctrl every frame, skipped or not)
    void noteDrawThread(PS2Runtime *runtime)
    {
        if (g_logic30Active && !g_logicFrameSkipped && !g_taskThread[runtime->eeScheduler().currentThreadId() & 0xFF] &&
            runtime->eeScheduler().currentThreadId() != g_ctrlThread)
            g_foreignDraw = true;
    }
    thread_local int t_recordDepth = 0;   // only the outermost recorded draw is kept (ccChar::Draw calls ccAnm::Draw)
    // The scheduler preempts a guest thread by returning out of the host call chain (ctx->pc = the resume point) and
    // resumes it by pc, so after a preemption a recorded draw carries on without its hook (t_recordDepth back to 0). The guest stack pointer survives:
    // while it is below the value at the outermost recorded call, the thread is still inside that draw.
    uint32_t g_recordedDrawSp[256] = {};
    bool insideRecordedDraw(int thread, uint32_t sp)
    {
        uint32_t &entry = g_recordedDrawSp[thread & 0xFF];
        if (entry != 0u && sp < entry)
            return true;
        entry = 0u; // that draw returned
        return false;
    }

    template <uint32_t Func, int Slot>
    struct DrawRecorder
    {
        static inline PS2Runtime::RecompiledFunction orig = nullptr;
        static void hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            struct DepthGuard { DepthGuard() { ++t_recordDepth; } ~DepthGuard() { --t_recordDepth; } };
            noteDrawThread(runtime);
            const int thread = runtime->eeScheduler().currentThreadId();
            const uint32_t sp = GPR_U32(ctx, 29);
            const bool nested = t_recordDepth > 0 || insideRecordedDraw(thread, sp);
            if (!nested)
                g_recordedDrawSp[thread & 0xFF] = sp;
            if (!nested && g_logic30Active && !g_logicFrameSkipped && !g_replayingDraws && g_recordedDraws.size() < 1024u &&
                g_skippedTaskThread[thread & 0xFF] &&
                g_threadTaskFunc[thread & 0xFF] != 0x0019C290u) // ccLoadDispTh: replaying its ccAnm::Draw blacked the screen
            {
                RecordedDraw draw{};
                draw.func = Func;
                for (int i = 0; i < 8; ++i)
                {
                    draw.gpr[i] = ctx->r[4 + i];
                    draw.fpr[i] = ctx->f[12 + i];
                }
                if (Func == kStreamLayerDraw)
                {
                    std::memcpy(&draw.scene[0], rdram + kSceneGlobalA, 4);
                    std::memcpy(&draw.scene[1], rdram + kSceneGlobalB, 4);
                    uint32_t view = 0u;
                    if (draw.scene[1] != 0u && draw.scene[1] < 0x02000000u - 0x30u)
                        std::memcpy(&view, rdram + draw.scene[1] + 0x2Cu, 4); // PlaySceneMain: SetView(*(gp-0x7218)+0x2C)
                    g_streamViewLogic = (view != 0u && view < 0x02000000u - 0x220u) ? view : 0u;
                    g_streamDrawnOnLogic = true;
                }
                if (Func == kMessageDisp)
                    saveDrawState(rdram, g_recordedDraws.size(), GPR_U32(ctx, 4));
                g_recordedDraws.push_back(draw);
            }
            const uint32_t returnPc = GPR_U32(ctx, 31);
            DepthGuard guard;
            orig(rdram, ctx, runtime);
            // A preempted draw also returns to here (ctx->pc = where it resumes): keep its entry until it really returns.
            if (!nested && ctx->pc == returnPc)
                g_recordedDrawSp[thread & 0xFF] = 0u;
        }
    };
    using RecordCharDraw = DrawRecorder<0x0056B1C0u, 0>; // ccChar::Draw
    using RecordMenuDisp = DrawRecorder<0x0051CFB0u, 1>; // ccMenuCtrl::Disp
    using RecordMessageDisp = DrawRecorder<0x001A4730u, 2>; // ccMessage::Disp (dialog box)
    using RecordEffDraw = DrawRecorder<0x0013BCB0u, 3>;   // ccEff::Draw (particles, effects)
    using RecordClumpDraw = DrawRecorder<0x0013F470u, 4>; // ccClump::Draw
    using RecordScFade = DrawRecorder<0x0015FB80u, 7>;    // ccScFade::SendPacket (screen fades of events)
    using RecordAnmDraw = DrawRecorder<0x001524D0u, 5>;   // ccAnm::Draw (objects drawn directly: the Chaos Gate, ccChgate)
    using RecordEnemyWeapon = DrawRecorder<0x0043E110u, 8>; // ccEnemyWeapon::dispCell (gcmn: enemy weapon trails, dungeons)
    using RecordPrimRadiate = DrawRecorder<0x00439DF0u, 9>; // ccPrimRadiate::disp (gcmn: the glow of enemy weapons)
    using RecordStreamDraw = DrawRecorder<kStreamLayerDraw, 10>; // ccStreamDrawLayerList::Draw (event scenes, ccStream)
    // ccRasterNoize::MakePacket: the scanline noise of data-bug scenes (the virus-green dialog box), sent by the scenes' own
    // script tasks (Func_strNNNN) and ccNoiz::Draw. Unrecorded, the in-between frames showed the box without it (blue).
    using RecordRasterNoize = DrawRecorder<0x001063D0u, 11>;
    // ccBufferSampling / ccBufferReverce::MakePacket: screen effects of the same scenes that draw the previous frame back
    // over the new one (shaded). They are replayed like the rest (the green dialog box once blamed on them came from the
    // box texture upload, see RecordSpriteTrans).
    using RecordBufferSampling = DrawRecorder<0x00106DD0u, 12>;
    using RecordBufferReverce = DrawRecorder<0x00106890u, 13>;
    // LOCAL PATCH: ccSprite::Trans queues a sprite's texture upload. The event scripts (ccEventStream, ccEvent) call it
    // before ccMessage::Disp draws the dialog box, so the in-between frames drew the box with whatever the texture slot
    // held by then: in data-bug scenes the green texture of the monster, streamed into the same VRAM after the box (the
    // "green garbage" box). Replayed, the upload comes again before the box.
    using RecordSpriteTrans = DrawRecorder<0x0015C210u, 14>;

    PS2Runtime::RecompiledFunction recordedDrawFunction(uint32_t func)
    {
        switch (func)
        {
        case 0x0056B1C0u: return RecordCharDraw::orig;
        case 0x0051CFB0u: return RecordMenuDisp::orig;
        case 0x001A4730u: return RecordMessageDisp::orig;
        case 0x0013BCB0u: return RecordEffDraw::orig;
        case 0x0013F470u: return RecordClumpDraw::orig;
        case 0x0015FB80u: return RecordScFade::orig;
        case 0x001524D0u: return RecordAnmDraw::orig;
        case 0x0043E110u: return RecordEnemyWeapon::orig;
        case 0x00439DF0u: return RecordPrimRadiate::orig;
        case kStreamLayerDraw: return RecordStreamDraw::orig;
        case 0x001063D0u: return RecordRasterNoize::orig;
        case 0x00106DD0u: return RecordBufferSampling::orig;
        case 0x00106890u: return RecordBufferReverce::orig;
        case 0x0015C210u: return RecordSpriteTrans::orig;
        default: return nullptr;
        }
    }


    // ccTscb::Breath(this, frames) ends each task's frame. When ccThFieldDisp reaches it on a skipped frame it has just
    // drawn the field: replay there, in a game task like the ones that recorded the draws (replaying them from
    // ccThControl hung the game). The scheduler can preempt the thread inside a replayed draw (a C++ throw, then the
    // thread resumes by pc), so each draw returns to a trampoline at kReplayReturn that carries on with the next one
    // and finally runs the real Breath: the replay survives a preemption at any point.
    constexpr uint32_t kBreath = 0x00159E10u, kCcThFieldDisp = 0x001A4430u;
    constexpr uint32_t kReplayReturn = 0x000FFF00u; // below the game's code; registered as a dynamic function
    PS2Runtime::RecompiledFunction g_origBreath = nullptr;
    unsigned g_recordGeneration = 0; // bumped whenever the records are cleared
    struct ReplayState
    {
        bool active = false;
        size_t next = 0;
        unsigned generation = 0;
        uint32_t breathRa = 0;
        uint32_t finishPc = 0; // the call the replay was inserted before (Breath, or ccThControl's SleepThread)
        PS2Runtime::RecompiledFunction finish = nullptr;
        __m128i args[8];
        bool sceneSwapped = false; // a replayed scene draw runs with the scene globals: the field's are kept here
        uint32_t fieldScene[2] = {};
    } g_replay;

    void replayRestoreScene(uint8_t *rdram)
    {
        if (!g_replay.sceneSwapped)
            return;
        std::memcpy(rdram + kSceneGlobalA, &g_replay.fieldScene[0], 4);
        std::memcpy(rdram + kSceneGlobalB, &g_replay.fieldScene[1], 4);
        g_replay.sceneSwapped = false;
    }

    void replayContinue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        replayRestoreScene(rdram); // a scene draw returned here (also after a preemption inside it)
        restoreDrawState(rdram);
        while (g_replay.active && g_replay.generation == g_recordGeneration && g_replay.next < g_recordedDraws.size())
        {
            const RecordedDraw draw = g_recordedDraws[g_replay.next++];
            PS2Runtime::RecompiledFunction function = recordedDrawFunction(draw.func);
            if (!function)
                continue;
            for (int i = 0; i < 8; ++i)
            {
                ctx->r[4 + i] = draw.gpr[i];
                ctx->f[12 + i] = draw.fpr[i];
            }
            if (draw.func == kStreamLayerDraw)
            {
                std::memcpy(&g_replay.fieldScene[0], rdram + kSceneGlobalA, 4);
                std::memcpy(&g_replay.fieldScene[1], rdram + kSceneGlobalB, 4);
                std::memcpy(rdram + kSceneGlobalA, &draw.scene[0], 4);
                std::memcpy(rdram + kSceneGlobalB, &draw.scene[1], 4);
                g_replay.sceneSwapped = true;
            }
            if (draw.func == kMessageDisp)
                swapInDrawState(rdram, g_replay.next - 1);
            SET_GPR_U32(ctx, 31, kReplayReturn);
            ctx->pc = draw.func;
            function(rdram, ctx, runtime);
            if (ctx->pc != kReplayReturn)
                return; // the draw jumped elsewhere: the dispatcher follows ctx->pc
            replayRestoreScene(rdram);
            restoreDrawState(rdram);
        }
        // Done (or the records changed under a preempted replay): run the call the replay was inserted before.
        for (int i = 0; i < 8; ++i)
            ctx->r[4 + i] = g_replay.args[i];
        SET_GPR_U32(ctx, 31, g_replay.breathRa);
        g_replay.active = false;
        g_replayingDraws = false;
        ctx->pc = g_replay.finishPc;
        g_replay.finish(rdram, ctx, runtime);
    }

    void startReplay(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t finishPc, PS2Runtime::RecompiledFunction finish)
    {
        g_replay.active = true;
        g_replayRan = true;
        g_replay.next = 0;
        g_replay.generation = g_recordGeneration;
        g_replay.breathRa = GPR_U32(ctx, 31);
        g_replay.finishPc = finishPc;
        g_replay.finish = finish;
        for (int i = 0; i < 8; ++i)
            g_replay.args[i] = ctx->r[4 + i];
        g_replayingDraws = true;
        replayContinue(rdram, ctx, runtime);
    }

    void hookSleepThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_sceneHostPending && GPR_U32(ctx, 31) == kCtrlSleepReturn)
        {
            g_sceneHostPending = false;
            if (g_logicFrameSkipped && !g_roundDuplicate && !g_recordedDraws.empty() && !g_replay.active)
            {
                startReplay(rdram, ctx, runtime, kSleepThread, g_origSleepThread);
                return;
            }
        }
        g_origSleepThread(rdram, ctx, runtime);
    }

    void hookBreath(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_recordedDrawSp[runtime->eeScheduler().currentThreadId() & 0xFF] = 0u; // the task finished its frame
        uint32_t taskFunc = 0u;
        std::memcpy(&taskFunc, rdram + (GPR_U32(ctx, 4) & 0x01FFFFFFu), 4);
        if (!g_logicFrameSkipped && taskFunc == kCcThFieldDisp)
            g_fieldDispOnLogic = true;
        if (g_logicFrameSkipped && !g_roundDuplicate && taskFunc == kCcThFieldDisp && !g_recordedDraws.empty() && !g_replay.active &&
            !g_replayRan)
        {
            startReplay(rdram, ctx, runtime, kBreath, g_origBreath);
            return;
        }
        g_origBreath(rdram, ctx, runtime);
    }

    // ccPad::Read (in ccSystem::Ctrl, every vsync) turns the pad state into "pressed this frame" edges. A press read on a
    // skipped frame was consumed there and the logic never saw it, so on skipped frames the pad is not read: the logic
    // samples it 30 times a second as on the PS2.
    PS2Runtime::RecompiledFunction g_origPadRead = nullptr;
    void hookPadRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (g_logicFrameSkipped)
        {
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        g_origPadRead(rdram, ctx, runtime);
    }

    // ccLoadDisp::allDisp (area/server banners while loading) draws from its own thread, outside the recorded tasks:
    // a redrawn frame would lose it, so the in-between frames repeat the last picture while it is up.
    PS2Runtime::RecompiledFunction g_origLoadDispAll = nullptr;
    void hookLoadDispAll(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_foreignDraw = true;
        g_origLoadDispAll(rdram, ctx, runtime);
    }

    // Any draw reserves packet memory through ccDrawPacketCtrl::GetWork or queues a chain with AddPacketBack. On a logic
    // frame, one made by a task that sleeps through the in-between frame and outside every recorded draw would be missing
    // there (intro texts, event scenes): then the in-between frame repeats the picture instead of losing it.
    // PS2X_DOTHACK_LOGIC30_LOG=1 prints each new caller that did so.
    // Packet work counted on a logic frame (tasks that sleep through the in-between frame) and during its replay: a replay
    // that made clearly less work than the frame it repeats left something out (a draw path that reached the GS without
    // passing the probe below), so the in-between frames repeat the picture for a while.
    // (g_logicWork, g_replayWork, g_replayRan, g_holdRepeat: declared with the replay state above)

    // Tasks whose packets the probe ignores. ccLoadDispTh (0x19C290) reserves packets on every frame, banner or not; its
    // visible banner is caught by the ccLoadDisp::allDisp hook. ccThMenu (0x5280D0, overlay gcmn) builds the HUD texts
    // once into packets that the recorded ccMenuCtrl::Disp sends again; open menus have their own rule (menu mode).
    bool probeCountsTask(uint32_t task) { return task != 0x0019C290u && (task != 0x005280D0u || g_menuOpen); }

    template <uint32_t Func>
    struct UnrecordedDrawProbe
    {
        static inline PS2Runtime::RecompiledFunction orig = nullptr;
        static void hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const int thread = runtime->eeScheduler().currentThreadId();
            // A guest thread that is neither a ccTscb task nor the main loop does not run again on the in-between frame.
            const bool outsideTasks = !g_taskThread[thread & 0xFF] && thread != g_ctrlThread;
            const bool sleepsInBetween = outsideTasks ||
                                         (g_skippedTaskThread[thread & 0xFF] && probeCountsTask(g_threadTaskFunc[thread & 0xFF]));
            if (g_replayingDraws)
                ++g_replayWork;
            else if (g_logic30Active && !g_logicFrameSkipped && sleepsInBetween)
                ++g_logicWork;
            if (g_logic30Active && !g_logicFrameSkipped && !g_replayingDraws && sleepsInBetween &&
                (outsideTasks || (t_recordDepth == 0 && !insideRecordedDraw(thread, GPR_U32(ctx, 29)))))
            {
                static const bool s_probe = []() { const char *v = std::getenv("PS2X_DOTHACK_LOGIC30_PROBE"); return !v || v[0] != '0'; }();
                if (s_probe)
                    g_foreignDraw = true;
                static const bool s_log = std::getenv("PS2X_DOTHACK_LOGIC30_LOG") != nullptr;
                if (s_log)
                {
                    static std::unordered_set<uint32_t> s_seen;
                    const uint32_t ra = GPR_U32(ctx, 31);
                    if (s_seen.insert(ra).second)
                    {
                        std::fprintf(stderr, "[logic30] unrecorded draw: %s from %08x (thread %d, task %08x, sp %08x entry %08x depth %d), stack:",
                                     Func == 0x00103EB0u ? "GetWork" : "AddPacketBack", ra, thread, g_threadTaskFunc[thread & 0xFF], GPR_U32(ctx, 29), g_recordedDrawSp[thread & 0xFF], t_recordDepth);
                        const uint32_t sp = GPR_U32(ctx, 29) & 0x01FFFFFFu;
                        for (uint32_t off = 0; off < 0x400u && sp + off + 4u < 0x02000000u; off += 4u)
                        {
                            uint32_t w = 0u;
                            std::memcpy(&w, rdram + sp + off, 4);
                            if (w >= 0x00100000u && w < 0x00600000u && (w & 3u) == 0u)
                                std::fprintf(stderr, " %08x", w);
                        }
                        std::fprintf(stderr, "\n");
                    }
                }
            }
            orig(rdram, ctx, runtime);
        }
    };

    PS2Runtime::RecompiledFunction g_origTagPosChar = nullptr;
    void hookTagPosChar(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

    void installLogic30Hooks(PS2Runtime &runtime)
    {
        if (!g_origBreath)
        {
            g_origBreath = runtime.lookupFunction(kBreath);
            runtime.replaceFunction(kBreath, &hookBreath);
            runtime.registerFunction(kReplayReturn, &replayContinue);
            g_origSleepThread = runtime.lookupFunction(kSleepThread);
            if (g_origSleepThread)
                runtime.replaceFunction(kSleepThread, &hookSleepThread);
            g_origLoadDispAll = runtime.lookupFunction(0x0019BA50u);
            runtime.replaceFunction(0x0019BA50u, &hookLoadDispAll);
            g_origPadRead = runtime.lookupFunction(0x00102D40u);
            runtime.replaceFunction(0x00102D40u, &hookPadRead);
        }
        auto hookOnce = [&](uint32_t addr, PS2Runtime::RecompiledFunction &orig, PS2Runtime::RecompiledFunction hook)
        {
            PS2Runtime::RecompiledFunction current = runtime.lookupFunction(addr);
            if (!current || current == hook)
                return;
            orig = current;
            runtime.replaceFunction(addr, hook);
        };
        hookOnce(0x0056B1C0u, RecordCharDraw::orig, &RecordCharDraw::hook);
        hookOnce(0x001A4730u, RecordMessageDisp::orig, &RecordMessageDisp::hook);
        hookOnce(0x0051CFB0u, RecordMenuDisp::orig, &RecordMenuDisp::hook);
        hookOnce(0x0051A500u, g_origTagPosChar, &hookTagPosChar);
        hookOnce(0x0015FB80u, RecordScFade::orig, &RecordScFade::hook);
        hookOnce(0x001524D0u, RecordAnmDraw::orig, &RecordAnmDraw::hook);
        hookOnce(0x0043E110u, RecordEnemyWeapon::orig, &RecordEnemyWeapon::hook);
        hookOnce(0x00439DF0u, RecordPrimRadiate::orig, &RecordPrimRadiate::hook);
        hookOnce(kStreamLayerDraw, RecordStreamDraw::orig, &RecordStreamDraw::hook);
        hookOnce(0x001063D0u, RecordRasterNoize::orig, &RecordRasterNoize::hook);
        hookOnce(0x00106DD0u, RecordBufferSampling::orig, &RecordBufferSampling::hook);
        hookOnce(0x00106890u, RecordBufferReverce::orig, &RecordBufferReverce::hook);
        hookOnce(0x0015C210u, RecordSpriteTrans::orig, &RecordSpriteTrans::hook);
        hookOnce(0x0013BCB0u, RecordEffDraw::orig, &RecordEffDraw::hook);
        hookOnce(0x0013F470u, RecordClumpDraw::orig, &RecordClumpDraw::hook);
        hookOnce(0x00103EB0u, UnrecordedDrawProbe<0x00103EB0u>::orig, &UnrecordedDrawProbe<0x00103EB0u>::hook);
        hookOnce(0x00108160u, UnrecordedDrawProbe<0x00108160u>::orig, &UnrecordedDrawProbe<0x00108160u>::hook);
        // ccAnm::Draw inside ccChar::Draw is nested (not recorded twice); ccLoadDispTh is never recorded (see DrawRecorder).
    }
    constexpr uint32_t kCcThControlWakeReturn = 0x0015A754u;
    bool isDisplayTask(uint32_t func)
    {
        switch (func)
        {
        case 0x001A4430u: // ccThFieldDisp
            return true;
        default:
            return false;
        }
    }

    // LOCAL PATCH (60 fps, motion): PS2X_DOTHACK_LOGIC30_INTERP=1 (implies the redraw + replay path). The logic still
    // steps 30 times a second; the in-between frame is drawn half a step ahead (extrapolated from the last two logic
    // frames) for the camera (the field's ccView) and for every ccCoord the logic positioned, then everything is put
    // back before the next logic frame. Jumps (camera cuts, warps) are not extrapolated.
    bool g_interpMode = false;
    constexpr uint32_t kFieldViewPtr = 0x00379B3Cu;    // ccView* used by cameraSet (field camera)
    constexpr uint32_t kViewBlock = 0x10u, kViewBlockSize = 0x210u; // the matrices ccView::SetView writes
    struct ViewSnap { uint32_t view = 0; float m[kViewBlockSize / 4]; bool valid = false; };
    // The field camera (*kFieldViewPtr) and the camera of an event scene played from a stream (g_streamViewLogic).
    struct ViewTrack { ViewSnap prev2, prev, cur; bool applied = false; };
    ViewTrack g_fieldView, g_streamView;
    // The camera matrix itself (ccCam +0x10, set by ccCam::SetMatrix_PosTarget): ccAnm::Draw rebuilds its view from it.
    struct CamSnap { uint32_t addr = 0; float m[16]; bool valid = false; };
    CamSnap g_camPrev2, g_camPrev, g_camCur;
    // Motion over the last three logic frames can be drawn half a step ahead: not reversing, and no sudden jump (a cut).
    // Speeding up, slowing down and turning are fine: half a step of the current motion is at worst a little off, while
    // holding back one thing (the camera) and not the rest (the character it follows) made that character jump back and
    // forth on screen - the "ghost" of a 30 fps copy. This rule is shared by the camera, the views and the coords so they
    // agree. Only starting from rest with a big step (a teleport) and reversals are held.
    bool steadyStep(const float *a, const float *b, const float *c)
    {
        float p[3], d[3], plen2 = 0.0f, len2 = 0.0f, dot = 0.0f;
        for (int i = 0; i < 3; ++i)
        {
            p[i] = b[i] - a[i];
            d[i] = c[i] - b[i];
            plen2 += p[i] * p[i];
            len2 += d[i] * d[i];
            dot += p[i] * d[i];
        }
        if (len2 == 0.0f)
            return true; // not moving: nothing to overshoot
        if (plen2 == 0.0f)
            return false; // just started: no history to tell a start from a teleport
        return dot >= 0.0f && len2 < 16.0f * plen2;
    }
    bool g_camApplied = false;
    uint32_t mainCameraMatrix(uint8_t *rdram)
    {
        uint32_t base = 0u, cam = 0u;
        std::memcpy(&base, rdram + 0x0037896Cu, 4); // gp-0x7184
        if (base == 0u || base >= 0x02000000u) return 0u;
        std::memcpy(&cam, rdram + base + 0x50u, 4);
        return (cam != 0u && cam < 0x02000000u) ? cam + 0x10u : 0u;
    }
    // ccCoord: +0x00 world matrix, +0x40 local matrix (row vectors: rows 0-2 = axes, row 3 = translation at +0x70),
    // +0x80 parent, +0x8D "world matrix out of date" (ccCoord::SetLWMatrix recomputes from the topmost such ancestor).
    // Coords set by a logic round: characters and objects placed with ccCoord::SetMatrix_Pos*, and every bone / object
    // ccAnm::SetAnmCtrlWork poses (body animation). Their whole local matrix is read when the logic round has ended.
    struct CoordMat { float m[16]; };
    std::unordered_set<uint32_t> g_coordTouched;
    std::unordered_map<uint32_t, CoordMat> g_coordPrev2Logic, g_coordPrevLogic, g_coordCurLogic;
    std::vector<std::pair<uint32_t, CoordMat>> g_coordApplied; // coords moved for the in-between frame (true values)
    void noteCoordSet(uint32_t coord)
    {
        if (g_interpMode && g_logic30Active && !g_logicFrameSkipped && coord != 0u && coord < 0x02000000u - 0x90u &&
            g_coordTouched.size() < 16384u)
        {
            g_coordTouched.insert(coord);
            if (g_streamDrawnOnLogic)
                g_coordSetAfterStreamDraw.insert(coord);
        }
    }

    // Body animation at the in-between frame: the game's own sampler run half a step further, instead of extrapolating the
    // bone matrices (which overshot at every turn of a stride: walk cycles looked clipped at their ends).
    // ccAnm::AnimateForward(anm, step) (step in 1/256 frame) advances each ccAnmCtrlWork of the list at +0x104 with
    // SetAnmCtrlWork(anm, ctrl, step): the key tracks accumulate (value += delta per key), so a pose can only be reached by
    // stepping from the current state. On an in-between round each ctrl that drives a coord (target type 0x100) is stepped
    // by half the last step; the bytes it changed (ctrl work, coord, ccAnm, the scratch pool) are journaled and put back
    // before the next logic frame. Coords whose final matrix is not the animation's (overridden after it: a head looking
    // at something) and animations near their end keep the extrapolation. PS2X_DOTHACK_ANIMSAMPLE=0 turns it off.
    constexpr uint32_t kAnimateForward = 0x00152270u, kSetAnmCtrlWork = 0x00150670u, kAnimSampleReturn = 0x000FFF10u;
    constexpr uint32_t kGp = 0x0037FAF0u;
    struct AnimStep { uint32_t anm, step; };
    std::vector<AnimStep> g_animSteps;                       // AnimateForward calls of the last logic frame
    std::unordered_map<uint32_t, CoordMat> g_animPoseLogic;  // pose the animation wrote to each coord on that frame
    std::vector<std::pair<uint32_t, uint8_t>> g_animJournal; // bytes changed by the in-between sampling (address, old)
    std::vector<uint32_t> g_animSampledCoords;
    int g_animSampledCount = 0;                              // for the motion log
    bool animSampleOn() { static const bool on = []() { const char *v = std::getenv("PS2X_DOTHACK_ANIMSAMPLE"); return !v || v[0] != '0'; }(); return on; }
    void noteAnimPose(uint8_t *rdram, uint32_t coord)
    {
        if (!g_interpMode || !g_logic30Active || g_logicFrameSkipped || coord == 0u || coord >= 0x02000000u - 0x90u ||
            g_animPoseLogic.size() >= 16384u)
            return;
        CoordMat m;
        std::memcpy(m.m, rdram + coord + 0x40u, 64);
        g_animPoseLogic[coord] = m;
    }
    PS2Runtime::RecompiledFunction g_origAnimateForward = nullptr;
    void hookAnimateForward(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t anm = GPR_U32(ctx, 4), step = GPR_U32(ctx, 5);
        g_origAnimateForward(rdram, ctx, runtime);
        // v0 = 0: still inside the animation (1: stopped at its end, its time clamped).
        if (g_interpMode && g_logic30Active && !g_logicFrameSkipped && GPR_U32(ctx, 2) == 0u && step > 1u && step < 0x10000u &&
            anm != 0u && anm < 0x02000000u - 0x110u && g_animSteps.size() < 2048u)
            g_animSteps.push_back({anm, step});
    }
    void restoreAnimSample(uint8_t *rdram)
    {
        for (auto it = g_animJournal.rbegin(); it != g_animJournal.rend(); ++it)
            rdram[it->first] = it->second;
        g_animJournal.clear();
        for (const uint32_t coord : g_animSampledCoords)
            rdram[coord + 0x8Du] = 1; // recompute the world matrix from the restored local one
        g_animSampledCoords.clear();
    }
    uint32_t readU32(const uint8_t *rdram, uint32_t addr) { uint32_t v; std::memcpy(&v, rdram + addr, 4); return v; }
    bool okAddr(uint32_t addr, uint32_t size) { return addr >= 0x100000u && addr < 0x02000000u - size; }
    // Steps the coord-driving ctrls of the last logic frame's animations by half a step (see above). Returns the coords
    // it posed: the extrapolation leaves them alone.
    std::unordered_set<uint32_t> sampleAnimHalfStep(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        std::unordered_set<uint32_t> posed;
        if (!animSampleOn() || g_animSteps.empty())
            return posed;
        static PS2Runtime::RecompiledFunction s_setWork = runtime->lookupFunction(kSetAnmCtrlWork);
        if (!s_setWork)
            return posed;
        std::unordered_map<uint32_t, int> calls;
        for (const AnimStep &e : g_animSteps)
            ++calls[e.anm];
        const uint32_t savedSp = GPR_U32(ctx, 29);
        static R5900Context s_saved;
        std::memcpy(static_cast<void *>(&s_saved), ctx, sizeof(R5900Context));
        const uint32_t pool = readU32(rdram, kGp - 0x7210u); // scratch pool of SetAnmCtrlWork: +0x25C = next free block
        const bool poolOk = okAddr(pool, 0x260u);
        const uint32_t poolNext = poolOk ? readU32(rdram, pool + 0x25Cu) : 0u;
        static std::vector<uint8_t> s_before;
        bool aborted = false;
        for (const AnimStep &e : g_animSteps)
        {
            if (aborted || !poolOk)
                break;
            if (calls[e.anm] != 1)
                continue; // stepped twice on the logic frame (blended): left to the extrapolation
            const uint32_t anm = e.anm, half = e.step / 2u;
            const uint32_t data = readU32(rdram, anm + 0x94u);
            if (!okAddr(data, 0x20u))
                continue;
            const uint32_t length = readU32(rdram, data + 0x10u);
            const uint32_t time = readU32(rdram, anm + 0x98u) * 256u + (readU32(rdram, anm + 0x9Cu) >> 16);
            if (length < 2u || length > 0x100000u || time + half > (length - 1u) * 256u)
                continue; // near the end: the tracks would read past their last key
            uint32_t ctrl = readU32(rdram, anm + 0x104u);
            for (int guard = 0; ctrl != 0u && guard < 512 && !aborted; ++guard, ctrl = okAddr(ctrl, 0x200u) ? readU32(rdram, ctrl) : 0u)
            {
                if (!okAddr(ctrl, 0x200u))
                    break;
                const uint32_t header = readU32(rdram, ctrl + 4u), target = readU32(rdram, ctrl + 8u);
                if (!okAddr(header, 0x10u) || !okAddr(target, 0x10u))
                    continue;
                uint16_t headerType, targetType;
                std::memcpy(&headerType, rdram + header, 2);
                std::memcpy(&targetType, rdram + target + 8u, 2);
                if (targetType != 0x100u)
                    continue;
                switch (headerType)
                {
                case 0x102u: case 0x202u: case 0x603u: case 0x605u: case 0x607u: case 0x609u: break;
                default: continue;
                }
                const uint32_t coord = readU32(rdram, target + 4u);
                if (!okAddr(coord, 0x90u) || posed.count(coord))
                    continue;
                auto logicPose = g_animPoseLogic.find(coord);
                auto finalPose = g_coordCurLogic.find(coord);
                if (logicPose == g_animPoseLogic.end() || finalPose == g_coordCurLogic.end())
                    continue;
                if (std::memcmp(logicPose->second.m, finalPose->second.m, 64) != 0)
                    continue; // changed after the animation on the logic frame (a head turned to look at something)
                // Snapshot what the call may write: the ctrl work, the coord, the ccAnm, the pool pointer
                // (PS2X_DOTHACK_ANIMSAMPLE_CHECK=1 reports writes outside them: none seen in Mac Anu and the Orca scene).
                const uint32_t regions[3][2] = {{ctrl, 0x200u}, {coord, 0x90u}, {anm, 0x110u}};
                s_before.clear();
                for (const auto &r : regions)
                    s_before.insert(s_before.end(), rdram + r[0], rdram + r[0] + r[1]);
                // PS2X_DOTHACK_ANIMSAMPLE_CHECK=1: wider snapshots, to report writes the journal above would miss.
                static const bool s_checkOn = std::getenv("PS2X_DOTHACK_ANIMSAMPLE_CHECK") != nullptr;
                const bool s_check = s_checkOn && okAddr(ctrl - 0x800u, 0x2000u) && okAddr(coord - 0x200u, 0x800u) &&
                                     okAddr(anm - 0x200u, 0x800u);
                static std::vector<uint8_t> s_wide[3];
                const uint32_t wide[3][2] = {{ctrl - 0x800u, 0x2000u}, {coord - 0x200u, 0x800u}, {anm - 0x200u, 0x800u}};
                if (s_check)
                    for (int w = 0; w < 3; ++w)
                        s_wide[w].assign(rdram + wide[w][0], rdram + wide[w][0] + wide[w][1]);
                SET_GPR_U32(ctx, 4, anm);
                SET_GPR_U32(ctx, 5, ctrl);
                SET_GPR_U32(ctx, 6, half);
                SET_GPR_U32(ctx, 29, (savedSp - 0x800u) & ~0xFu);
                SET_GPR_U32(ctx, 31, kAnimSampleReturn);
                ctx->pc = kSetAnmCtrlWork;
                runtime->eeScheduler().holdCheckpoints(true); // run it to its return: no thread switch inside
                s_setWork(rdram, ctx, runtime);
                runtime->eeScheduler().holdCheckpoints(false);
                if (ctx->pc != kAnimSampleReturn)
                    aborted = true; // it went somewhere else: undo all of it below
                if (s_check)
                {
                    static int s_missed = 0, s_calls = 0;
                    ++s_calls;
                    for (int w = 0; w < 3; ++w)
                        for (uint32_t i = 0; i < wide[w][1]; ++i)
                        {
                            const uint32_t at = wide[w][0] + i;
                            bool inside = false;
                            for (const auto &rg : regions)
                                inside = inside || (at >= rg[0] && at < rg[0] + rg[1]);
                            if (!inside && rdram[at] != s_wide[w][i] && s_missed++ < 40)
                                std::fprintf(stderr, "[animcheck] write outside the journal: %06x (ctrl %06x coord %06x anm %06x)\n",
                                             at, ctrl, coord, anm);
                        }
                    if (s_calls % 3000 == 0)
                        std::fprintf(stderr, "[animcheck] %d calls, %d bytes outside\n", s_calls, s_missed);
                }
                size_t k = 0;
                for (const auto &r : regions)
                    for (uint32_t i = 0; i < r[1]; ++i, ++k)
                        if (rdram[r[0] + i] != s_before[k])
                            g_animJournal.push_back({r[0] + i, s_before[k]});
                rdram[coord + 0x8Du] = 1;
                g_animSampledCoords.push_back(coord);
                posed.insert(coord);
            }
        }
        if (poolOk)
            std::memcpy(rdram + pool + 0x25Cu, &poolNext, 4);
        std::memcpy(ctx, static_cast<const void *>(&s_saved), sizeof(R5900Context));
        if (aborted)
        {
            restoreAnimSample(rdram);
            posed.clear();
        }
        g_animSampledCount += static_cast<int>(posed.size());
        return posed;
    }

    template <uint32_t Func>
    struct CoordRecorder
    {
        static inline PS2Runtime::RecompiledFunction orig = nullptr;
        static void hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t coord = GPR_U32(ctx, 4);
            orig(rdram, ctx, runtime);
            noteCoordSet(coord);
        }
    };
    // ccAnm::SetAnmCtrlWork (0x150670) writes each animated coord's local matrix with sceVu0CopyMatrix(coord+0x40, ...)
    // (or sceVu0TransMatrix in place) right before raising its +0x8D flag: these return addresses are those calls.
    bool isAnimPoseReturn(uint32_t ra)
    {
        switch (ra)
        {
        case 0x001507C8u: case 0x001508B8u: case 0x0015090Cu: case 0x00150A90u: case 0x00150BE4u: case 0x00150D60u:
        case 0x00150EECu:
            return true;
        default:
            return false;
        }
    }
    template <uint32_t Func>
    struct AnimPoseRecorder
    {
        static inline PS2Runtime::RecompiledFunction orig = nullptr;
        static void hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t dst = GPR_U32(ctx, 4), ra = GPR_U32(ctx, 31);
            orig(rdram, ctx, runtime);
            if (isAnimPoseReturn(ra) && dst >= 0x40u)
            {
                noteCoordSet(dst - 0x40u);
                noteAnimPose(rdram, dst - 0x40u);
            }
        }
    };

    constexpr float kExtrapolate = 0.5f; // the in-between frame shows the motion half a logic step ahead
    float *viewWords(uint8_t *rdram, uint32_t view) { return reinterpret_cast<float *>(rdram + view + kViewBlock); }

    void viewSnapshot(uint8_t *rdram, ViewTrack &t, uint32_t view)
    {
        t.prev2 = t.prev;
        t.prev = t.cur;
        t.cur.valid = false;
        if (view != 0u && view < 0x02000000u - kViewBlock - kViewBlockSize)
        {
            t.cur.view = view;
            std::memcpy(t.cur.m, viewWords(rdram, view), kViewBlockSize);
            t.cur.valid = true;
        }
    }

    void viewExtrapolate(uint8_t *rdram, ViewTrack &t)
    {
        if (!t.cur.valid || !t.prev.valid || t.prev.view != t.cur.view)
            return;
        // world->view matrix (+0x10): reject cuts (big turn or big jump of the camera).
        const float *a = t.prev.m, *b = t.cur.m;
        float rot = 0.0f, move = 0.0f;
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                rot = std::max(rot, std::fabs(b[r * 4 + c] - a[r * 4 + c]));
        // Camera translation: the last row of world->screen (+0xD0), relative to its size (a cut jumps far).
        for (int c = 0; c < 3; ++c)
            move = std::max(move, std::fabs(b[60 + c] - a[60 + c]) / (std::fabs(b[60 + c]) + 1.0f));
        const bool changed = std::memcmp(a, b, kViewBlockSize) != 0;
        // Steady over three logic frames (the camera's own translation, world->screen +0xD0): a camera pushed by a wall
        // or reversing would be drawn past where it goes next.
        const bool steady = t.prev2.valid && t.prev2.view == t.cur.view && steadyStep(t.prev2.m + 60, a + 60, b + 60);
        if (changed && steady && rot < 0.25f && move < 0.3f)
        {
            float *out = viewWords(rdram, t.cur.view);
            for (uint32_t i = 0; i < kViewBlockSize / 4; ++i)
                out[i] = b[i] + kExtrapolate * (b[i] - a[i]);
            t.applied = true;
        }
    }

    void restoreMotion(uint8_t *rdram)
    {
        for (ViewTrack *t : {&g_streamView, &g_fieldView})
        {
            if (t->applied && t->cur.valid)
                std::memcpy(viewWords(rdram, t->cur.view), t->cur.m, kViewBlockSize);
            t->applied = false;
        }
        if (g_camApplied && g_camCur.valid)
            std::memcpy(rdram + g_camCur.addr, g_camCur.m, 64);
        g_camApplied = false;
        for (const auto &[coord, p] : g_coordApplied)
        {
            std::memcpy(rdram + coord + 0x40u, p.m, 64);
            rdram[coord + 0x8Du] = 1; // recompute the world matrix from the restored local one
        }
        g_coordApplied.clear();
        restoreAnimSample(rdram);
    }

    // ccCalcTagPosChar (gcmn 0x51A500): screen position of a tag over a character (chat balloons, names, target marks),
    // projected from the character's own position (ccChar +0x40) with the field view. ccMenuCtrl::Disp runs before the
    // characters move, so on a logic frame the tag uses the position of the frame before (one step behind, as on the
    // PS2), while on the in-between frame the character has moved and the tag was only half a step behind: the balloon
    // went back and forth every 1/60 s. The in-between frame now projects the midpoint between the position the logic
    // frame used and the current one, keeping the same lag on every frame.
    int g_motionSkip[8] = {}; // PS2X_DOTHACK_MOTION_LOG counters (see prepareRoundMotion)
    struct TagSeen { float p[3]; unsigned gen = ~0u; };
    std::unordered_map<uint32_t, TagSeen> g_tagSeen;
    void hookTagPosChar(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t chr = GPR_U32(ctx, 4);
        if (!g_interpMode || !g_logic30Active || chr == 0u || chr >= 0x02000000u)
        {
            g_origTagPosChar(rdram, ctx, runtime);
            return;
        }
        float *pos = reinterpret_cast<float *>(rdram + chr + 0x40u);
        if (!g_logicFrameSkipped)
        {
            if (g_tagSeen.size() > 512u)
                g_tagSeen.clear();
            TagSeen &seen = g_tagSeen[chr];
            std::memcpy(seen.p, pos, 12);
            seen.gen = g_recordGeneration;
            g_origTagPosChar(rdram, ctx, runtime);
            return;
        }
        ++g_motionSkip[6];
        auto it = g_tagSeen.find(chr);
        float mid[3], len2 = 0.0f;
        if (it != g_tagSeen.end() && it->second.gen == g_recordGeneration)
            for (int i = 0; i < 3; ++i)
            {
                const float d = pos[i] - it->second.p[i];
                len2 += d * d;
                mid[i] = it->second.p[i] + 0.5f * d;
            }
        if (it == g_tagSeen.end() || it->second.gen != g_recordGeneration || len2 == 0.0f || len2 > 200.0f * 200.0f)
        {
            g_origTagPosChar(rdram, ctx, runtime);
            return;
        }
        float saved[3];
        std::memcpy(saved, pos, 12);
        std::memcpy(pos, mid, 12);
        ++g_motionSkip[7];
        g_origTagPosChar(rdram, ctx, runtime);
        std::memcpy(pos, saved, 12);
    }

    // Half a step ahead of a local matrix that went from a (previous logic frame) to b (last one): the rotation turns on
    // by half of the turn a->b (quaternion square root), the axis scales and the translation go on linearly. Returns
    // false where the rotation part cannot be read as a rotation or turned too far (a cut, a new animation): then only
    // the translation moves (when allowed). moveT: the translation may go ahead (steady motion).
    bool extrapolateLocal(const float *a, const float *b, bool moveT, float *out)
    {
        std::memcpy(out, b, 64);
        bool rotated = false;
        float ra[3][3], rb[3][3], sa[3], sb[3];
        bool ok = true;
        for (int i = 0; i < 3 && ok; ++i)
        {
            sa[i] = std::sqrt(a[i * 4] * a[i * 4] + a[i * 4 + 1] * a[i * 4 + 1] + a[i * 4 + 2] * a[i * 4 + 2]);
            sb[i] = std::sqrt(b[i * 4] * b[i * 4] + b[i * 4 + 1] * b[i * 4 + 1] + b[i * 4 + 2] * b[i * 4 + 2]);
            if (!(sa[i] > 1e-6f) || !(sb[i] > 1e-6f) || !std::isfinite(sa[i]) || !std::isfinite(sb[i]))
                ok = false;
            else
                for (int c = 0; c < 3; ++c)
                {
                    ra[i][c] = a[i * 4 + c] / sa[i];
                    rb[i][c] = b[i * 4 + c] / sb[i];
                }
        }
        // Both must be rotations (orthogonal axes, right-handed); a sheared or mirrored matrix is left alone.
        auto orthonormal = [](const float (*r)[3])
        {
            const float d01 = r[0][0] * r[1][0] + r[0][1] * r[1][1] + r[0][2] * r[1][2];
            const float d02 = r[0][0] * r[2][0] + r[0][1] * r[2][1] + r[0][2] * r[2][2];
            const float d12 = r[1][0] * r[2][0] + r[1][1] * r[2][1] + r[1][2] * r[2][2];
            const float det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
                              r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
            return std::fabs(d01) < 0.02f && std::fabs(d02) < 0.02f && std::fabs(d12) < 0.02f && det > 0.9f && det < 1.1f;
        };
        if (ok && orthonormal(ra) && orthonormal(rb))
        {
            // d = ra^T rb (rb = ra d): the turn of the last step.
            float d[3][3];
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    d[r][c] = ra[0][r] * rb[0][c] + ra[1][r] * rb[1][c] + ra[2][r] * rb[2][c];
            const float trace = d[0][0] + d[1][1] + d[2][2];
            const float cosAngle = 0.5f * (trace - 1.0f);
            if (cosAngle < 0.99999f && cosAngle > 0.5f) // turned, by less than 60 degrees
            {
                // Quaternion of d (w > 0 since the angle is under 180 degrees), then its square root: normalize(q + 1).
                float w = 0.5f * std::sqrt(std::max(0.0f, 1.0f + trace));
                const float k = 0.25f / w;
                float x = (d[2][1] - d[1][2]) * k, y = (d[0][2] - d[2][0]) * k, z = (d[1][0] - d[0][1]) * k;
                w += 1.0f;
                const float n = 1.0f / std::sqrt(w * w + x * x + y * y + z * z);
                w *= n; x *= n; y *= n; z *= n;
                const float h[3][3] = {
                    {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                    {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                    {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)},
                };
                for (int i = 0; i < 3; ++i)
                {
                    const float s = std::max(0.0f, sb[i] + kExtrapolate * (sb[i] - sa[i]));
                    for (int c = 0; c < 3; ++c)
                        out[i * 4 + c] = s * (rb[i][0] * h[0][c] + rb[i][1] * h[1][c] + rb[i][2] * h[2][c]);
                }
                rotated = true;
            }
        }
        if (moveT)
            for (int c = 0; c < 3; ++c)
                out[12 + c] = b[12 + c] + kExtrapolate * (b[12 + c] - a[12 + c]);
        return rotated || moveT;
    }

    // Midway between two local matrices (a = previous logic frame, b = last): half the turn a->b (quaternion square root)
    // from a, the axis scales and translation halfway. False where the rotation part is not a rotation or turned more than
    // 90 degrees in one step (a cut): then b stays.
    bool interpolateLocal(const float *a, const float *b, float *out)
    {
        std::memcpy(out, b, 64);
        float ra[3][3], rb[3][3], sa[3], sb[3];
        for (int i = 0; i < 3; ++i)
        {
            sa[i] = std::sqrt(a[i * 4] * a[i * 4] + a[i * 4 + 1] * a[i * 4 + 1] + a[i * 4 + 2] * a[i * 4 + 2]);
            sb[i] = std::sqrt(b[i * 4] * b[i * 4] + b[i * 4 + 1] * b[i * 4 + 1] + b[i * 4 + 2] * b[i * 4 + 2]);
            if (!(sa[i] > 1e-6f) || !(sb[i] > 1e-6f) || !std::isfinite(sa[i]) || !std::isfinite(sb[i]))
                return false;
            for (int c = 0; c < 3; ++c)
            {
                ra[i][c] = a[i * 4 + c] / sa[i];
                rb[i][c] = b[i * 4 + c] / sb[i];
            }
        }
        // Scaled along axes that are not the rows (a sheared or squashed bone): the rows are not a rotation and the
        // quaternion of "the turn" would be garbage (a limb thrown to a wild pose for one frame). Plain halfway lerp.
        const auto rotation = [](const float (*r)[3])
        {
            const float d01 = r[0][0] * r[1][0] + r[0][1] * r[1][1] + r[0][2] * r[1][2];
            const float d02 = r[0][0] * r[2][0] + r[0][1] * r[2][1] + r[0][2] * r[2][2];
            const float d12 = r[1][0] * r[2][0] + r[1][1] * r[2][1] + r[1][2] * r[2][2];
            return std::fabs(d01) < 0.02f && std::fabs(d02) < 0.02f && std::fabs(d12) < 0.02f;
        };
        if (!rotation(ra) || !rotation(rb))
        {
            float most = 0.0f;
            for (int i = 0; i < 12; ++i)
                most = std::max(most, std::fabs(b[i] - a[i]) / std::max(1.0f, std::max(std::fabs(a[i]), std::fabs(b[i]))));
            if (most > 0.5f)
                return false; // too different to be one motion: b stays
            for (int i = 0; i < 15; ++i)
                out[i] = 0.5f * (a[i] + b[i]);
            ++g_sceneShearCount;
            return true;
        }
        float d[3][3];
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c)
                d[r][c] = ra[0][r] * rb[0][c] + ra[1][r] * rb[1][c] + ra[2][r] * rb[2][c];
        const float trace = d[0][0] + d[1][1] + d[2][2];
        const float cosAngle = 0.5f * (trace - 1.0f);
        g_sceneMaxTurn = std::max(g_sceneMaxTurn, std::acos(std::clamp(cosAngle, -1.0f, 1.0f)) * 57.29578f);
        const float det = d[0][0] * (d[1][1] * d[2][2] - d[1][2] * d[2][1]) - d[0][1] * (d[1][0] * d[2][2] - d[1][2] * d[2][0]) +
                          d[0][2] * (d[1][0] * d[2][1] - d[1][1] * d[2][0]);
        if (!(det > 0.9f && det < 1.1f) || cosAngle < 0.0f)
            return false;
        float h[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
        if (cosAngle < 0.999999f)
        {
            float w = 0.5f * std::sqrt(std::max(0.0f, 1.0f + trace));
            const float k = 0.25f / w;
            float x = (d[2][1] - d[1][2]) * k, y = (d[0][2] - d[2][0]) * k, z = (d[1][0] - d[0][1]) * k;
            w += 1.0f;
            const float n = 1.0f / std::sqrt(w * w + x * x + y * y + z * z);
            w *= n; x *= n; y *= n; z *= n;
            const float q[3][3] = {
                {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)},
            };
            std::memcpy(h, q, sizeof(h));
        }
        for (int i = 0; i < 3; ++i)
        {
            const float sc = 0.5f * (sa[i] + sb[i]);
            for (int c = 0; c < 3; ++c)
                out[i * 4 + c] = sc * (ra[i][0] * h[0][c] + ra[i][1] * h[1][c] + ra[i][2] * h[2][c]);
        }
        for (int c = 0; c < 3; ++c)
            out[12 + c] = 0.5f * (a[12 + c] + b[12 + c]);
        return true;
    }

    // Called once at the start of every round (first task ccThControl wakes).
    void prepareRoundMotion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        restoreMotion(rdram);
        if (!g_interpMode || !g_logic30Active)
            return;
        if (!g_logicFrameSkipped)
            return; // a logic round: the true state is in memory again
        // The logic round that just ended left state N in memory: N-1 is in the "cur" snapshots. The history moves on in
        // repeated rounds too (open menus), so the first redrawn frame after them has its steps.
        uint32_t view = 0u;
        std::memcpy(&view, rdram + kFieldViewPtr, 4);
        viewSnapshot(rdram, g_fieldView, view);
        viewSnapshot(rdram, g_streamView, g_streamViewLogic != view ? g_streamViewLogic : 0u);
        g_camPrev2 = g_camPrev;
        g_camPrev = g_camCur;
        g_camCur.valid = false;
        if (const uint32_t cm = mainCameraMatrix(rdram))
        {
            g_camCur.addr = cm;
            std::memcpy(g_camCur.m, rdram + cm, 64);
            g_camCur.valid = true;
        }
        if (!g_roundDuplicate && g_camCur.valid && g_camPrev.valid && g_camPrev.addr == g_camCur.addr)
        {
            const float *a = g_camPrev.m, *b = g_camCur.m;
            float rot = 0.0f, move = 0.0f;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    rot = std::max(rot, std::fabs(b[r * 4 + c] - a[r * 4 + c]));
            for (int c = 0; c < 3; ++c)
                move = std::max(move, std::fabs(b[12 + c] - a[12 + c]));
            const bool steady = g_camPrev2.valid && g_camPrev2.addr == g_camCur.addr &&
                                steadyStep(g_camPrev2.m + 12, a + 12, b + 12);
            if (steady && rot < 0.25f && move < 400.0f && (rot > 0.0f || move > 0.0f))
            {
                float out[16];
                for (int i = 0; i < 16; ++i)
                    out[i] = b[i] + kExtrapolate * (b[i] - a[i]);
                std::memcpy(rdram + g_camCur.addr, out, 64);
                g_camApplied = true;
            }
        }
        g_coordPrev2Logic.swap(g_coordPrevLogic);
        g_coordPrevLogic.swap(g_coordCurLogic);
        g_coordCurLogic.clear();
        for (const uint32_t coord : g_coordTouched)
        {
            CoordMat m;
            std::memcpy(m.m, rdram + coord + 0x40u, 64);
            g_coordCurLogic.emplace(coord, m);
        }
        g_coordTouched.clear();
        if (g_roundDuplicate)
            return;

        viewExtrapolate(rdram, g_fieldView);
        viewExtrapolate(rdram, g_streamView);
        const std::unordered_set<uint32_t> animPosed = sampleAnimHalfStep(rdram, ctx, runtime);
        for (const auto &[coord, cur] : g_coordCurLogic)
        {
            if (animPosed.count(coord))
                continue;
            auto it = g_coordPrevLogic.find(coord);
            if (it == g_coordPrevLogic.end())
            {
                ++g_motionSkip[0];
                continue;
            }
            const float *a = it->second.m, *b = cur.m;
            if (std::memcmp(a, b, 64) == 0)
            {
                ++g_motionSkip[2];
                continue;
            }
            if (g_coordSetAfterStreamDraw.count(coord))
            {
                // A scene object: the logic frame drew a, memory holds the next state b. Midway, unless it cut.
                float len2 = 0.0f, mid[16];
                for (int i = 0; i < 3; ++i)
                    len2 += (b[12 + i] - a[12 + i]) * (b[12 + i] - a[12 + i]);
                if (len2 <= 200.0f * 200.0f && interpolateLocal(a, b, mid)) // (a cut shows the next state)
                {
                    g_coordApplied.push_back({coord, cur});
                    std::memcpy(rdram + coord + 0x40u, mid, 64);
                    rdram[coord + 0x8Du] = 1;
                    ++g_sceneMidCount;
                }
                continue;
            }
            float len2 = 0.0f;
            for (int i = 0; i < 3; ++i)
                len2 += (b[12 + i] - a[12 + i]) * (b[12 + i] - a[12 + i]);
            if (len2 > 200.0f * 200.0f)
            {
                ++g_motionSkip[3];
                continue; // a warp
            }
            // The translation goes ahead only when steady: a character that starts, stops or reverses (walking back and
            // forth) would be drawn half a step past where the next logic frame puts it, a visible step forward and back.
            // Turns (bones of the body animation, a character turning round) go ahead by half their last step.
            bool moveT = false;
            if (len2 > 0.0f)
            {
                auto it2 = g_coordPrev2Logic.find(coord);
                if (it2 == g_coordPrev2Logic.end())
                    ++g_motionSkip[4];
                else if (!steadyStep(it2->second.m + 12, a + 12, b + 12))
                    ++g_motionSkip[5];
                else
                    moveT = true;
            }
            float out[16];
            if (!extrapolateLocal(a, b, moveT, out) || std::memcmp(out, b, 64) == 0)
                continue;
            if (std::memcmp(out, b, 48) != 0)
                ++g_motionSkip[1];
            g_coordApplied.push_back({coord, cur});
            std::memcpy(rdram + coord + 0x40u, out, 64);
            rdram[coord + 0x8Du] = 1;
        }
        static const bool s_motionLog = std::getenv("PS2X_DOTHACK_MOTION_LOG") != nullptr;
        if (s_motionLog)
        {
            static int n = 0, cam = 0, view = 0, coords = 0, moving = 0;
            ++n;
            cam += g_camApplied;
            view += g_fieldView.applied || g_streamView.applied;
            coords += static_cast<int>(g_coordApplied.size());
            moving += static_cast<int>(g_coordCurLogic.size());
            if (n == 30)
            {
                std::fprintf(stderr,
                             "[motion] 30 in-between frames: camera ahead %d, view ahead %d, coords ahead %d of %d (turned %d; skipped: new %d, "
                             "still %d, jump %d; position kept: no history %d, unsteady %d), tags %d ahead of %d, bones sampled %d, scene midway %d (lerped %d, max turn %.0f deg)\n",
                             cam, view, coords, moving, g_motionSkip[1], g_motionSkip[0], g_motionSkip[2], g_motionSkip[3],
                             g_motionSkip[4], g_motionSkip[5], g_motionSkip[7], g_motionSkip[6], g_animSampledCount, g_sceneMidCount, g_sceneShearCount, double(g_sceneMaxTurn));
                g_sceneMidCount = g_sceneShearCount = 0;
                g_sceneMaxTurn = 0.0f;
                g_animSampledCount = 0;
                n = cam = view = coords = moving = 0;
                std::memset(g_motionSkip, 0, sizeof(g_motionSkip));
            }
        }
    }

    // The water of the towns (waterUVModifi2, gcmn 0x5025D0) projects every vertex to the screen to take the picture
    // behind it as its texture: six guest calls a vertex, a fifth of the game thread in Mac Anu, twice per logic frame.
    // At the loop's first call (sceVu0ScaleVector, returning to 0x502780) all vertices but the last are done here with
    // the same arithmetic; the game's own loop then does the last one, so everything it leaves behind is its own.
    // PS2X_DOTHACK_WATER=0 turns it off, =check does nothing but compare with what the game computes.
    constexpr uint32_t kScaleVector = 0x001108D0u;
    constexpr uint32_t kWaterLoopReturn = 0x00502780u;
    PS2Runtime::RecompiledFunction g_origScaleVector = nullptr;

    struct WaterVertex
    {
        uint32_t address = 0;
        uint16_t u = 0, v = 0;
    };

    inline uint16_t waterUnsigned(float f) // the game's fptoui
    {
        return f > 0.0f ? static_cast<uint16_t>(f >= 4294967296.0f ? 0xFFFFFFFFu : static_cast<uint32_t>(static_cast<int64_t>(f))) : 0u;
    }

    // Vertex `index` of the water being worked on (work area at s0, object at s1), as the loop body computes it.
    WaterVertex waterVertex(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, const __m128 *object, const __m128 *screen,
                            uint32_t vertices, uint32_t out, uint32_t index, __m128 scale)
    {
        (void)runtime;
        const auto apply = [](const __m128 *m, __m128 p)
        {
            __m128 acc = PS2_VMUL(m[0], _mm_shuffle_ps(p, p, _MM_SHUFFLE(0, 0, 0, 0)));
            acc = PS2_VADD(acc, PS2_VMUL(m[1], _mm_shuffle_ps(p, p, _MM_SHUFFLE(1, 1, 1, 1))));
            acc = PS2_VADD(acc, PS2_VMUL(m[2], _mm_shuffle_ps(p, p, _MM_SHUFFLE(2, 2, 2, 2))));
            return PS2_VADD(acc, PS2_VMUL(m[3], _mm_shuffle_ps(p, p, _MM_SHUFFLE(3, 3, 3, 3))));
        };
        const uint32_t from = vertices + index * 6u;
        const auto coordinate = [&](uint32_t at) { return static_cast<float>(static_cast<int16_t>(READ16(at))); };
        __m128 p = PS2_VMUL(_mm_set_ps(0.0f, coordinate(from + 4u), coordinate(from + 2u), coordinate(from)), scale);
        p = _mm_blend_ps(p, _mm_set1_ps(1.0f), 8);
        const __m128 clip = apply(screen, apply(object, p));
        const float q = ps2_vu0_div(1.0f, _mm_cvtss_f32(_mm_shuffle_ps(clip, clip, _MM_SHUFFLE(3, 3, 3, 3))));
        const __m128i fixed = _mm_cvttps_epi32(_mm_mul_ps(PS2_VMUL(clip, _mm_set1_ps(q)), _mm_set1_ps(16.0f)));
        const float x = static_cast<float>(_mm_extract_epi32(fixed, 0) / 16) - 1792.0f;
        const float y = static_cast<float>(_mm_extract_epi32(fixed, 1) / 16) - 1824.0f;
        return {out + index * 4u, waterUnsigned(256.0f * ps2_fpu_div_s(ctx, x, 512.0f)), waterUnsigned(256.0f * ps2_fpu_div_s(ctx, y, 448.0f))};
    }

    void hookScaleVector(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (GPR_U32(ctx, 31) == kWaterLoopReturn)
        {
            static const std::string s_mode = []() { const char *v = std::getenv("PS2X_DOTHACK_WATER"); return std::string(v ? v : ""); }();
            static std::vector<WaterVertex> s_expected;
            static uint64_t s_checked = 0, s_wrong = 0;
            const uint32_t work = GPR_U32(ctx, 16), object = GPR_U32(ctx, 17);
            const uint32_t index = READ32(work), left = READ32(work + 0x10u);
            const bool check = s_mode == "check";
            if (s_mode != "0" && left > 1u && left < 0x10000u && (!check || index == 0u))
            {
                if (check)
                {
                    for (const WaterVertex &e : s_expected) // the previous water, finished by the game since
                    {
                        ++s_checked;
                        if (READ16(e.address) != e.u || READ16(e.address + 2u) != e.v)
                            if (++s_wrong <= 8u)
                                std::fprintf(stderr, "[water] MISMATCH %08X: game %u %u, here %u %u\n", e.address, unsigned(READ16(e.address)),
                                             unsigned(READ16(e.address + 2u)), e.u, e.v);
                    }
                    static uint64_t s_reported = 0;
                    if (s_checked - s_reported > 200000u)
                    {
                        s_reported = s_checked;
                        std::fprintf(stderr, "[water] checked %llu vertices, %llu wrong\n", (unsigned long long)s_checked, (unsigned long long)s_wrong);
                    }
                    s_expected.clear();
                }
                __m128 toWorld[4], toScreen[4];
                for (uint32_t i = 0; i < 4u; ++i)
                {
                    toWorld[i] = _mm_castsi128_ps(READ128(object + i * 16u));
                    toScreen[i] = _mm_castsi128_ps(READ128(work + 0x80u + i * 16u));
                }
                const uint32_t vertices = READ32(work + 0x1Cu), out = READ32(work + 0x20u);
                const __m128 scale = _mm_set1_ps(ctx->f[12]);
                for (uint32_t i = 0; i + 1u < left; ++i)
                {
                    const WaterVertex v = waterVertex(rdram, ctx, runtime, toWorld, toScreen, vertices, out, index + i, scale);
                    if (check)
                        s_expected.push_back(v);
                    else
                    {
                        WRITE16(v.address, v.u);
                        WRITE16(v.address + 2u, v.v);
                    }
                }
                if (!check)
                {
                    const uint32_t last = index + left - 1u;
                    WRITE32(work, last);
                    WRITE32(work + 0x10u, 1u);
                    for (uint32_t c = 0; c < 3u; ++c)
                    {
                        const float f = static_cast<float>(static_cast<int16_t>(READ16(vertices + last * 6u + c * 2u)));
                        uint32_t bits;
                        std::memcpy(&bits, &f, 4);
                        WRITE32(work + 0x30u + c * 4u, bits);
                    }
                }
            }
        }
        g_origScaleVector(rdram, ctx, runtime);
    }

    void hookWakeupThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = runtime->eeScheduler();
        if (GPR_U32(ctx, 31) == kCcThControlWakeReturn)
        {
            if (g_roundPrepared != g_roundCounter)
            {
                g_roundPrepared = g_roundCounter;
                prepareRoundMotion(rdram, ctx, runtime);
            }
            uint32_t taskFunc = 0u;
            std::memcpy(&taskFunc, rdram + (GPR_U32(ctx, 17) & 0x01FFFFFFu), 4);
            g_skippedTaskThread[GPR_U32(ctx, 4) & 0xFFu] = !isDisplayTask(taskFunc);
            g_taskThread[GPR_U32(ctx, 4) & 0xFFu] = true;
            g_threadTaskFunc[GPR_U32(ctx, 4) & 0xFFu] = taskFunc;
        }
        if (g_logicFrameSkipped && GPR_U32(ctx, 31) == kCcThControlWakeReturn)
        {
            uint32_t func = 0u;
            std::memcpy(&func, rdram + (GPR_U32(ctx, 17) & 0x01FFFFFFu), 4); // $s1 = the ccTscb being woken
            if (g_roundDuplicate || !isDisplayTask(func))
            {
                SET_GPR_U32(ctx, 2, GPR_U32(ctx, 4));
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
        }
        const int targetId = static_cast<int>(GPR_U32(ctx, 4));
        const GuestThread *target = ee.thread(targetId);
        const GuestThread *self = ee.thread(ee.currentThreadId());
        if (target && self && target->status == EeThreadStatus::Waiting && target->wait.reason == EeWaitReason::VSync &&
            self->currentPriority > target->currentPriority)
        {
            // The idle thread's loop (ccThEndProcess): calls close together are time spent waiting for the vblank.
            static auto s_lastIdle = std::chrono::steady_clock::now();
            const auto now = std::chrono::steady_clock::now();
            const auto since = std::chrono::duration_cast<std::chrono::nanoseconds>(now - s_lastIdle).count();
            if (since < 200000)
                g_ps2GuestIdleNs.fetch_add(static_cast<uint64_t>(since), std::memory_order_relaxed);
            s_lastIdle = now;
            g_ps2GuestIdleAt.store(now.time_since_epoch().count(), std::memory_order_relaxed);
            SET_GPR_U32(ctx, 2, static_cast<uint32_t>(targetId));
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        g_originalWakeupThread(rdram, ctx, runtime);
    }

    // libkernel's iSuspendThread handles "suspend the thread this interrupt stopped" by editing the kernel's own thread
    // tables, which the runtime does not emulate, so it returned -1 and the thread kept running. .hack's movie player
    // suspends its spinning reader thread that way from the VBlank handler; without it nothing else ever ran again.
    // Go to the scheduler directly, which can suspend the interrupted thread.
    constexpr uint32_t kISuspendThread = 0x0011A9A8u;

    // The handler runs on the interrupted thread, so suspending that thread at once would park the handler itself.
    // Like the kernel, defer it until the thread runs again on its own: it is applied at the thread's next
    // RotateThreadReadyQueue (both movie threads call it in their loops).
    int g_pendingSelfSuspend = 0;
    constexpr uint32_t kRotateThreadReadyQueue = 0x00119750u;
    PS2Runtime::RecompiledFunction g_originalRotate = nullptr;

    void hookISuspendThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        EeScheduler &ee = runtime->eeScheduler();
        const int id = static_cast<int>(GPR_U32(ctx, 4));
        if (id != 0 && id == ee.currentThreadId())
        {
            g_pendingSelfSuspend = id;
            SET_GPR_U32(ctx, 2, static_cast<uint32_t>(id));
            ctx->pc = GPR_U32(ctx, 31);
            return;
        }
        const int result = ee.suspendThread(id, true);
        SET_GPR_U32(ctx, 2, static_cast<uint32_t>(result == 0 ? id : result));
        ctx->pc = GPR_U32(ctx, 31);
    }

    void hookRotate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = runtime->eeScheduler();
        if (g_pendingSelfSuspend != 0 && g_pendingSelfSuspend == ee.currentThreadId())
        {
            g_pendingSelfSuspend = 0;
            SET_GPR_U32(ctx, 2, 0u);
            ctx->pc = GPR_U32(ctx, 31);
            ee.suspendThread(0, false);
            ee.transferIfRequested(false);
            return;
        }
        g_originalRotate(rdram, ctx, runtime);
    }

    // PS2X_DOTHACK_TRACE=1: log thread suspend/resume calls with their caller.
    PS2Runtime::RecompiledFunction g_origSuspend = nullptr, g_origISuspend = nullptr, g_origResume = nullptr;
    template <PS2Runtime::RecompiledFunction *Orig, int Kind>
    void traceThreadCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const char *names[] = {"SuspendThread", "iSuspendThread", "ResumeThread"};
        std::fprintf(stderr, "[dothack] %s(%d) from thread %d ra=0x%x\n", names[Kind], static_cast<int>(GPR_U32(ctx, 4)),
                     runtime->eeScheduler().currentThreadId(), GPR_U32(ctx, 31));
        (*Orig)(rdram, ctx, runtime);
        if (const GuestThread *t = runtime->eeScheduler().thread(static_cast<int>(GPR_U32(ctx, 4))))
            std::fprintf(stderr, "[dothack]   -> v0=%d status=%d suspendCount=%u current=%d\n", static_cast<int>(GPR_U32(ctx, 2)),
                         static_cast<int>(t->status), t->suspendCount, runtime->eeScheduler().currentThreadId());
    }

    PS2Runtime::RecompiledFunction g_origWaitSema = nullptr;
    void traceWaitSema(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static unsigned s_count = 0;
        const uint32_t id = GPR_U32(ctx, 4), ra = GPR_U32(ctx, 31);
        g_origWaitSema(rdram, ctx, runtime);
        if (ra == 0x1096c4u && (++s_count % 5000u) == 1u)
            std::fprintf(stderr, "[dothack] WaitSema(%u) from 0x%x -> %d (x%u)\n", id, ra, static_cast<int>(GPR_U32(ctx, 2)), s_count);
    }

    PS2Runtime::RecompiledFunction g_origCreateSema = nullptr;
    void traceCreateSema(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t p = GPR_U32(ctx, 4) & 0x01FFFFFFu, ra = GPR_U32(ctx, 31);
        int32_t f[6] = {};
        std::memcpy(f, rdram + p, sizeof(f));
        g_origCreateSema(rdram, ctx, runtime);
        if (static_cast<int>(GPR_U32(ctx, 2)) < 0)
            std::fprintf(stderr, "[dothack] CreateSema FAILED ra=0x%x words=%d %d %d %d %d %d\n", ra, f[0], f[1], f[2], f[3], f[4], f[5]);
    }

    struct RetTrace { uint32_t addr; const char *name; PS2Runtime::RecompiledFunction orig; };
    RetTrace g_retTraces[] = {
        {0x001576B0u, "huft_build", nullptr}, {0x00157D50u, "inflate_codes", nullptr}, {0x00158920u, "inflate_dynamic", nullptr},
        {0x001586C0u, "inflate_fixed", nullptr}, {0x00158420u, "inflate_stored", nullptr}, {0x00159350u, "inflate_block", nullptr},
    };
    template <int I>
    void retTrace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static unsigned s_n = 0;
        const uint32_t a1 = GPR_U32(ctx, 5), a2 = GPR_U32(ctx, 6), a3 = GPR_U32(ctx, 7);
        g_retTraces[I].orig(rdram, ctx, runtime);
        if (s_n++ < 40)
            std::fprintf(stderr, "[dothack]   %s(a1=%x a2=%x a3=%x) -> %d\n", g_retTraces[I].name, a1, a2, a3,
                         static_cast<int>(GPR_U32(ctx, 2)));
    }

    PS2Runtime::RecompiledFunction g_origInflate = nullptr;
    void traceInflate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static unsigned s_calls = 0, s_bad = 0;
        {
            const uint32_t obj = GPR_U32(ctx, 4);
            uint32_t buf = 0, idx = 0, lim = 0;
            std::memcpy(&buf, rdram + ((obj + 0x38u) & 0x01FFFFFFu), 4);
            std::memcpy(&idx, rdram + ((obj + 0x34u) & 0x01FFFFFFu), 4);
            std::memcpy(&lim, rdram + ((obj + 0x3Cu) & 0x01FFFFFFu), 4);
            if (s_calls < 6)
            {
                std::fprintf(stderr, "[dothack] inflate obj=%x buf=%x idx=%u lim=%u bytes:", obj, buf, idx, lim);
                for (uint32_t i = 0; i < 24 && buf; ++i)
                    std::fprintf(stderr, " %02x", rdram[(buf + idx + i) & 0x01FFFFFFu]);
                std::fprintf(stderr, " | from buf start:");
                for (uint32_t i = 0; i < 24 && buf; ++i)
                    std::fprintf(stderr, " %02x", rdram[(buf + i) & 0x01FFFFFFu]);
                std::fprintf(stderr, "\n");
            }
        }
        g_origInflate(rdram, ctx, runtime);
        ++s_calls;
        const int r = static_cast<int>(GPR_U32(ctx, 2));
        if (r != 0 && s_bad++ < 20)
            std::fprintf(stderr, "[dothack] inflate -> %d (call %u)\n", r, s_calls);
        if ((s_calls % 50u) == 0u)
            std::fprintf(stderr, "[dothack] inflate calls=%u bad=%u\n", s_calls, s_bad);
    }


    // LOCAL PATCH: widescreen (settings [video] aspect 16:9 / 21:9 / 32:9 / auto -> ps2xWidescreenFactor() < 1).
    // ccSetViewScreenClipMatrix(viewScreen, viewClip, clipScreen, scrz, ax, ay, cx, cy, zmin, zmax, nearz, farz) builds
    // the camera's three matrices. The picture is narrowed by scaling ax (f13), as PCSX2's widescreen patches do; the
    // culling frustum (viewClip, whose x scale comes from a constant, not from ax) is widened by the same factor so the
    // new edges are not culled, and clipScreen keeps viewClip x clipScreen = viewScreen. The window then shows the 640
    // pixels stretched to 16:9 (the HUD is stretched with it, as with the PCSX2 patch).
    constexpr uint32_t kSetViewScreenClipMatrix = 0x00101F60u;
    PS2Runtime::RecompiledFunction g_origSetViewScreenClip = nullptr;
    // ccAnm::Draw draws the 2D-looking interface (desktop panels, mail and dialogue windows, logos) through a ccView of
    // its own. Widening that view moved the panels but not the text drawn over them, so it keeps the 4:3 view.
    constexpr uint32_t kAnmDraw = 0x001524D0u;
    PS2Runtime::RecompiledFunction g_origAnmDraw = nullptr;
    thread_local int t_inAnmDraw = 0;
    void hookAnmDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ++t_inAnmDraw;
        g_origAnmDraw(rdram, ctx, runtime);
        --t_inAnmDraw;
    }
    void hookSetViewScreenClip(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // The desktop (DESKTOP.PRG: mailer, news, board) and the title / data load menus (DEMO.PRG) are 2D screens with a few
        // 3D pieces (panels drawn through this camera, text not): they stay 4:3 whole.
        const float factor = (t_inAnmDraw > 0 || g_current == 2 || g_current == 3 || g_current == 4) ? 1.0f : ps2xWidescreenFactor();
        const uint32_t ra = GPR_U32(ctx, 31);
        const uint32_t viewClip = GPR_U32(ctx, 5), clipScreen = GPR_U32(ctx, 6);
        if (factor < 0.999f)
            ctx->f[13] *= factor;
        g_origSetViewScreenClip(rdram, ctx, runtime);
        if (factor < 0.999f && ctx->pc == ra)
        {
            auto scale = [&](uint32_t addr, float k)
            {
                float v = 0.0f;
                std::memcpy(&v, rdram + (addr & 0x01FFFFFFu), 4);
                v *= k;
                std::memcpy(rdram + (addr & 0x01FFFFFFu), &v, 4);
            };
            scale(viewClip, factor);          // [0][0]: wider frustum
            scale(clipScreen, 1.0f / factor); // [0][0]: same picture
        }
    }

    // LOCAL PATCH: frame rate. ccSystem::SetFrameRate(this, vsyncsPerFrame): 1 = 60 fps (desktop, title, demo), 2 = 30
    // fps (The World: ccSetupNewGame and the event scripts). ccSystem::Ctrl waits that many vsyncs per frame. Field logic
    // (movement, AI, effects, counters) advances a fixed step per frame, so forcing 1 there makes the game run twice as
    // fast: PS2X_DOTHACK_FPS=60 is a benchmark (can the port draw The World at 60?) until that logic is compensated.
    constexpr uint32_t kSetFrameRate = 0x0010AD00u;
    PS2Runtime::RecompiledFunction g_origSetFrameRate = nullptr;
    int g_requestedFrameRate = 0; // what the game asked for last
    void hookSetFrameRate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool s_force60 = []()
        {
            const char *v = std::getenv("PS2X_DOTHACK_FPS");
            return v && std::atoi(v) >= 60;
        }();
        const int requested = static_cast<int>(GPR_U32(ctx, 5));
        const int applied = (s_force60 && requested > 1) ? 1 : requested;
        if (requested != g_requestedFrameRate)
        {
            std::fprintf(stderr, "[dothack] frame rate: the game asks for %d vsync(s) per frame (%s, from %08x)%s\n",
                         requested, requested <= 1 ? "60 fps" : requested == 2 ? "30 fps" : "slower",
                         GPR_U32(ctx, 31), applied != requested ? " -> forced to 1 (PS2X_DOTHACK_FPS=60)" : "");
            g_requestedFrameRate = requested;
        }
        if (applied != requested)
            SET_GPR_U32(ctx, 5, static_cast<uint32_t>(applied));
        g_origSetFrameRate(rdram, ctx, runtime);
    }

    constexpr uint32_t kCcSystemCtrl = 0x0010A5F0u;
    PS2Runtime::RecompiledFunction g_origCcSystemCtrl = nullptr;
    void hookCcSystemCtrl(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        // logic30: decide whether the next frame steps the logic (see hookWakeupThread).
        static const bool s_logic30 = logic30Enabled();
        static const bool s_force60 = []() { const char *v = std::getenv("PS2X_DOTHACK_FPS"); return v && std::atoi(v) >= 60; }();
        g_logic30Active = s_logic30 && s_force60 && g_requestedFrameRate >= 2;
        g_logicFrameSkipped = g_logic30Active && !g_logicFrameSkipped;
        {
            uint32_t menuCtrl = 0u;
            int16_t menuMode = -1;
            std::memcpy(&menuCtrl, rdram + 0x00378C88u, 4); // ccMenuCtrl* at gp-0x6E68; +6 = current menu mode, -1 = none
            if (menuCtrl != 0u && menuCtrl < 0x02000000u)
                std::memcpy(&menuMode, rdram + menuCtrl + 6u, 2);
            g_presentDuplicate = g_roundDuplicate;
            g_ctrlThread = runtime->eeScheduler().currentThreadId();
            // Default: every skipped frame repeats the last picture. Camera and objects only move on logic frames, so redrawing
            // gained nothing visible and every effect the replay missed (event fades, menus) flickered at 30 Hz.
            // PS2X_DOTHACK_LOGIC30_REPLAY=1 keeps the redraw + replay path (for later, with interpolated motion).
            // Interpolated in-between frames are the 60 fps mode's default (PS2X_DOTHACK_LOGIC30_INTERP=0 repeats frames).
            static const bool s_interp = []() { const char *v = std::getenv("PS2X_DOTHACK_LOGIC30_INTERP"); return !v || v[0] != '0'; }();
            static const bool s_replayMode = s_interp || std::getenv("PS2X_DOTHACK_LOGIC30_REPLAY") != nullptr;
            g_interpMode = s_interp;
            ++g_roundCounter;
            // Something the replay cannot redraw keeps the in-between frames repeating for a second (30 logic frames):
            // event scenes draw it on some logic frames only, and alternating redraw/repeat made their text blink.
            static const bool s_logHold = std::getenv("PS2X_DOTHACK_LOGIC30_LOG") != nullptr;
            if (!g_logicFrameSkipped)
            {
                // The in-between frame was redrawn but nothing replayed into it (no ccThFieldDisp: event screens, the black
                // screen with text) while the logic frame drew: it showed without those draws.
                const bool inBetweenRedrawn = !g_roundDuplicate;
                if (inBetweenRedrawn && !g_replayRan && (g_logicWork > 0 || !g_recordedDraws.empty()))
                {
                    if (s_logHold && g_holdRepeat == 0)
                        std::fprintf(stderr, "[logic30] no replay for %d packet works, %zu draws: repeating\n", g_logicWork,
                                     g_recordedDraws.size());
                    g_holdRepeat = 30;
                }
                // A shortfall beyond a quarter: the field varies by 10-20% between a frame and its replay (culling with the
                // extrapolated camera) and must not trip this. Small scenes (a black screen with a line of text makes only a
                // few packets) trip on any missing packet.
                // Event scene cuts make one such frame (the first frame of a shot uploads more than its replay): a second-long
                // hold there dropped the scene to ~45 fps for nothing. The first shortfall holds two frames; only another one
                // within two seconds holds the full second.
                static uint64_t s_lastShortfall = 0;
                if (g_replayRan && g_logicWork - g_replayWork > (g_logicWork < 16 ? 0 : g_logicWork / 4))
                {
                    const bool again = s_lastShortfall != 0 && g_roundCounter - s_lastShortfall < 120;
                    if (s_logHold && g_holdRepeat == 0)
                        std::fprintf(stderr, "[logic30] replay incomplete (%d of %d packet works): repeating %s\n", g_replayWork,
                                     g_logicWork, again ? "a second" : "two frames");
                    g_holdRepeat = again ? 30 : 2;
                    s_lastShortfall = g_roundCounter;
                }
                else if (g_holdRepeat > 0)
                    --g_holdRepeat;
                g_replayRan = false;
                g_replayWork = 0;
                g_logicWork = 0;
            }
            else if (g_foreignDraw)
                g_holdRepeat = 30;
            // No ccThFieldDisp on the logic frame (the black screen with text, event screens): nothing can replay, so the
            // in-between frame repeats from the start instead of showing once without the draws (a blink every second).
            // An event scene (ccStream) without the field: the replay runs in ccThControl instead (hookSleepThread).
            // PS2X_DOTHACK_CTRLHOST_TEST=1 (debug): replay from ccThControl in the field too, to check that path.
            static const bool s_hostTest = std::getenv("PS2X_DOTHACK_CTRLHOST_TEST") != nullptr;
            const bool sceneHost = g_logicFrameSkipped && !g_recordedDraws.empty() &&
                                   ((!g_fieldDispOnLogic && g_streamDrawnOnLogic) || s_hostTest);
            const bool noReplayTask = (g_logicFrameSkipped && !g_fieldDispOnLogic && !sceneHost);
            // An open menu (ccMenuCtrl mode != -1) no longer repeats by itself: where the field keeps running behind it, the
            // in-between frame is redrawn and ccMenuCtrl::Disp replayed like the HUD (ccThMenu's own packets are watched by
            // the probe while a menu is open). The menus that pause the field (Personal, Key Items...) have no ccThFieldDisp
            // and repeat through noReplayTask: their logic only steps at 30 (run at 60 it animated twice as fast).
            // PS2X_DOTHACK_MENU60=0 brings back the old rule (every open menu repeats).
            static const bool s_menu60 = []() { const char *v = std::getenv("PS2X_DOTHACK_MENU60"); return !v || v[0] != '0'; }();
            if (!g_logicFrameSkipped)
                g_menuOpen = menuMode != -1;
            g_roundDuplicate = g_logicFrameSkipped &&
                               (!s_replayMode || (menuMode != -1 && !s_menu60) || g_foreignDraw || g_holdRepeat > 0 || noReplayTask);
            g_sceneHostPending = sceneHost && !g_roundDuplicate;
            if (!g_logicFrameSkipped)
                g_fieldDispOnLogic = false;
            {
                static const bool s_log = std::getenv("PS2X_DOTHACK_LOGIC30_LOG") != nullptr;
                static int s_frames = 0, s_open = 0, s_why[4] = {};
                if (s_log && g_logicFrameSkipped && s_replayMode)
                {
                    s_open += menuMode != -1;
                    if (g_roundDuplicate)
                        ++s_why[(menuMode != -1 && !s_menu60) ? 0 : g_foreignDraw ? 1 : g_holdRepeat > 0 ? 2 : 3];
                    if (++s_frames == 30)
                    {
                        std::fprintf(stderr, "[logic30] last 30 in-between frames repeated: %d for a menu, %d for an unrecorded draw, "
                                             "%d held after one, %d without the field task (menu open in %d)\n",
                                     s_why[0], s_why[1], s_why[2], s_why[3], s_open);
                        s_frames = s_open = 0;
                        std::memset(s_why, 0, sizeof(s_why));
                    }
                }
            }
            if (!g_logicFrameSkipped)
                g_foreignDraw = false; // a new logic frame: look again
        }
        if (!g_logicFrameSkipped)
        {
            g_recordedDraws.clear(); // the next frame steps the logic and records its draws again
            g_drawStates.clear();
            g_streamViewLogic = 0u;
            g_streamDrawnOnLogic = false;
            g_coordSetAfterStreamDraw.clear();
            g_animSteps.clear();
            g_animPoseLogic.clear();
            ++g_recordGeneration;
        }
        g_origCcSystemCtrl(rdram, ctx, runtime);
    }

    void applyDothackInfection(PS2Runtime &runtime)
    {
        if (!g_origCcSystemCtrl)
        {
            g_origCcSystemCtrl = runtime.lookupFunction(kCcSystemCtrl);
            runtime.replaceFunction(kCcSystemCtrl, &hookCcSystemCtrl);
        }
        auto hookSkip = [&](uint32_t addr, PS2Runtime::RecompiledFunction &orig, PS2Runtime::RecompiledFunction hook)
        {
            if (!orig)
            {
                orig = runtime.lookupFunction(addr);
                runtime.replaceFunction(addr, hook);
            }
        };
        hookSkip(0x0010AC40u, SkipOnDuplicate<0x0010AC40u>::orig, &SkipOnDuplicate<0x0010AC40u>::hook); // ccSystem::SwapDoubleBuffer
        hookSkip(0x00108570u, SkipOnDuplicate<0x00108570u>::orig, &SkipOnDuplicate<0x00108570u>::hook); // ccLayer::AddAll
        hookSkip(0x0010AA80u, SkipOnDuplicate<0x0010AA80u>::orig, &SkipOnDuplicate<0x0010AA80u>::hook); // ccSystem::SendDMA
        hookSkip(0x001382F0u, CoordRecorder<0x001382F0u>::orig, &CoordRecorder<0x001382F0u>::hook); // ccCoord::SetMatrix_PosRotZYX
        hookSkip(0x00138120u, CoordRecorder<0x00138120u>::orig, &CoordRecorder<0x00138120u>::hook); // ccCoord::SetMatrix_PosRotZYXScale
        hookSkip(0x00138240u, CoordRecorder<0x00138240u>::orig, &CoordRecorder<0x00138240u>::hook); // ccCoord::SetMatrix_PosRotXYZ
        hookSkip(0x00138050u, CoordRecorder<0x00138050u>::orig, &CoordRecorder<0x00138050u>::hook); // ccCoord::SetMatrix_PosRotXYZScale
        hookSkip(0x00110928u, AnimPoseRecorder<0x00110928u>::orig, &AnimPoseRecorder<0x00110928u>::hook); // sceVu0CopyMatrix (animation poses)
        hookSkip(0x001108E8u, AnimPoseRecorder<0x001108E8u>::orig, &AnimPoseRecorder<0x001108E8u>::hook); // sceVu0TransMatrix (animation poses)
        hookSkip(kAnimateForward, g_origAnimateForward, &hookAnimateForward); // ccAnm::AnimateForward (half-step sampling)
        if (!g_origSetFrameRate)
        {
            g_origSetFrameRate = runtime.lookupFunction(kSetFrameRate);
            runtime.replaceFunction(kSetFrameRate, &hookSetFrameRate);
        }
        {
            // LOCAL PATCH: the field HUD (PATH2, Z 0) for the window's post effects, at any aspect (ps2x::hud mask).
            {
                ps2x::hud::Rule maskRule;
                maskRule.pathMask = 1u << 2;
                maskRule.scenePathMask = 0x3u;
                maskRule.minZ = 0u;
                // Some models come through PATH2 too (Orca and the face in the sky in the opening): their depth
                // varies, the HUD's does not (Z 0, or one Z for a speech balloon). Marked as HUD they kept the post
                // effects off in boxes around them, with stepped edges along their outline.
                maskRule.flatHud = true;
                ps2x::hud::setMaskRule(maskRule);
            }
            if (ps2xWidescreenFactor() < 0.999f && !g_origSetViewScreenClip)
            {
                g_origSetViewScreenClip = runtime.lookupFunction(kSetViewScreenClipMatrix);
                runtime.replaceFunction(kSetViewScreenClipMatrix, &hookSetViewScreenClip);
                if (!std::getenv("PS2X_WIDESCREEN_ANM"))
                {
                    g_origAnmDraw = runtime.lookupFunction(kAnmDraw);
                    if (g_origAnmDraw)
                        runtime.replaceFunction(kAnmDraw, &hookAnmDraw);
                }
                std::fprintf(stderr, "[dothack] widescreen: camera width x%.3f\n", 1.0f / ps2xWidescreenFactor());
                // Frames with a 3D scene (VU1 XGKICK, PATH1) are shown wide; 2D screens (movies, the desktop, menus)
                // are laid out by hud::forceNarrow. The field HUD (map, party panels, dialogue and menu windows) comes
                // through PATH2 (VIF1 DIRECT) at Z 0, straight into the display buffer: kept in proportion
                // (settings [video] widescreen_hud: center / edges / stretch). Render-to-texture passes on PATH2 draw
                // into buffers without a scene and are left alone.
                ps2x::hud::Rule rule;
                rule.pathMask = 1u << 2;
                rule.scenePathMask = 0x3u;
                rule.minZ = 0u;
                rule.flatHud = true; // a model drawn on PATH2 is not HUD: it stays wide with the scene
                ps2x::hud::enable(ps2xWidescreenFactor(), rule);
                g_origMpegGetPicture = runtime.lookupFunction(0x00117AC0u);
                if (g_origMpegGetPicture)
                    runtime.replaceFunction(0x00117AC0u, &hookMpegGetPicture);
            }
        }
        ps2xDothackVu0StubSelect(runtime); // PS2X_VU0_STUB (diagnostic)
        if (std::getenv("PS2X_VU0_LIVECMP")) // LOCAL DEBUG
            ps2xDothackVu0LiveCompare(runtime);
        if (std::getenv("PS2X_VU0_SELFTEST")) // LOCAL DEBUG
        {
            ps2xDothackVu0SelfTest(runtime.memory().getRDRAM(), &runtime);
            std::exit(0);
        }
        if (std::getenv("PS2X_DOTHACK_TRACE"))
        {
            g_retTraces[0].orig = runtime.lookupFunction(g_retTraces[0].addr); runtime.replaceFunction(g_retTraces[0].addr, &retTrace<0>);
            g_retTraces[1].orig = runtime.lookupFunction(g_retTraces[1].addr); runtime.replaceFunction(g_retTraces[1].addr, &retTrace<1>);
            g_retTraces[2].orig = runtime.lookupFunction(g_retTraces[2].addr); runtime.replaceFunction(g_retTraces[2].addr, &retTrace<2>);
            g_retTraces[3].orig = runtime.lookupFunction(g_retTraces[3].addr); runtime.replaceFunction(g_retTraces[3].addr, &retTrace<3>);
            g_retTraces[4].orig = runtime.lookupFunction(g_retTraces[4].addr); runtime.replaceFunction(g_retTraces[4].addr, &retTrace<4>);
            g_retTraces[5].orig = runtime.lookupFunction(g_retTraces[5].addr); runtime.replaceFunction(g_retTraces[5].addr, &retTrace<5>);
            g_origInflate = runtime.lookupFunction(0x00159530u);
            runtime.replaceFunction(0x00159530u, &traceInflate);
        }
        if (std::getenv("PS2X_DOTHACK_TRACE"))
        {
            g_origCreateSema = runtime.lookupFunction(0x001198A0u);
            runtime.replaceFunction(0x001198A0u, &traceCreateSema);
            g_origWaitSema = runtime.lookupFunction(0x001198E0u);
            runtime.replaceFunction(0x001198E0u, &traceWaitSema);
        }
        runtime.replaceFunction(kISuspendThread, &hookISuspendThread);
        g_originalRotate = runtime.lookupFunction(kRotateThreadReadyQueue);
        runtime.replaceFunction(kRotateThreadReadyQueue, &hookRotate);
        if (std::getenv("PS2X_DOTHACK_TRACE"))
        {
            g_origSuspend = runtime.lookupFunction(0x00119810u);
            g_origISuspend = runtime.lookupFunction(0x0011A9A8u);
            g_origResume = runtime.lookupFunction(0x00119830u);
            runtime.replaceFunction(0x00119810u, &traceThreadCall<&g_origSuspend, 0>);
            runtime.replaceFunction(0x0011A9A8u, &traceThreadCall<&g_origISuspend, 1>);
            runtime.replaceFunction(0x00119830u, &traceThreadCall<&g_origResume, 2>);
        }
        g_originalWakeupThread = runtime.lookupFunction(kWakeupThread);
        runtime.replaceFunction(kWakeupThread, &hookWakeupThread);
        g_origScaleVector = runtime.lookupFunction(kScaleVector);
        if (g_origScaleVector)
            runtime.replaceFunction(kScaleVector, &hookScaleVector);
        runtime.replaceFunction(kMwBload, &hookMwBload);
        ps2xDothackTextInstall(runtime);
        g_origInitializeCppRts = runtime.lookupFunction(kInitializeCppRts);
        if (g_origInitializeCppRts)
            runtime.replaceFunction(kInitializeCppRts, &hookInitializeCppRts);
        runtime.replaceFunction(kSceDevctl, &hookSceDevctl);
        // ccHeap::InitFirst mallocs one ~25 MB pool from the end of the program; the runtime heap must reach the
        // bottom of the main thread's stack (32 KB at the top of RAM) like the kernel's.
        g_ps2GuestHeapEndOverride = 0x01FF8000u;
        // Translated subtitles: their copies take the top 512 KB of that heap (only when a translation is on).
        ps2xDothackSubtitlesInstall(runtime, runtime.memory().getRDRAM());
        g_ps2EeSuspendNoNest = true;
        g_ps2EeNoTimeSlice = true;
        if (std::getenv("PS2X_DOTHACK_PCMDUMP") && !g_origSewordCmd2)
        {
            g_origSewordCmd2 = runtime.lookupFunction(0x00122878u);
            runtime.replaceFunction(0x00122878u, &traceSewordCmd2);
        }
    }
}

PS2_REGISTER_GAME_OVERRIDE(".hack//INFECTION overlays", "SLUS_202.67", 0x00100008u, 0u, applyDothackInfection);

// LOCAL PATCH: which overlay is loaded (1 gcmn, 2 demo, 3 desktop, 4 toppage; 0 none), for dothack_text.cpp.
int dothackOverlayKind() { return g_current; }
