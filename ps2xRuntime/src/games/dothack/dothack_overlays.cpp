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
#include "runtime/gs/gs_hud_layout.h"

float ps2xWidescreenFactor(); // ps2_runtime.cpp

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
            break;
        case 2:
            ps2xRegisterOverlay_demo(runtime);
            installDemoHooks(runtime);
            break;
        case 3: ps2xRegisterOverlay_desktop(runtime); break;
        case 4: ps2xRegisterOverlay_toppage(runtime); break;
        default:
            std::fprintf(stderr, "[dothack] unknown overlay kind %d (%s)\n", kind, name);
            g_current = 0;
            return;
        }
        g_current = kind;
        ps2x::hud::forceNarrow(kind == 3 || kind == 2); // widescreen: the desktop and the title menus are shown 4:3 between bars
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
    };
    std::vector<RecordedDraw> g_recordedDraws;
    bool g_replayingDraws = false;
    bool g_skippedTaskThread[256] = {}; // threads of the ccTscb tasks that sleep through skipped frames: only their draws are recorded
    bool g_taskThread[256] = {};        // every thread ccThControl wakes (ccTscb tasks)
    bool g_foreignDraw = false;         // a logic frame drew from a thread outside the tasks (ccLoadDispTh...): no redraw next
    int g_ctrlThread = -1;              // the main loop thread (runs ccSystem::Ctrl every frame, skipped or not)
    void noteDrawThread(PS2Runtime *runtime)
    {
        if (g_logic30Active && !g_logicFrameSkipped && !g_taskThread[runtime->eeScheduler().currentThreadId() & 0xFF] &&
            runtime->eeScheduler().currentThreadId() != g_ctrlThread)
            g_foreignDraw = true;
    }
    thread_local int t_recordDepth = 0;   // only the outermost recorded draw is kept (ccChar::Draw calls ccAnm::Draw)

    template <uint32_t Func, int Slot>
    struct DrawRecorder
    {
        static inline PS2Runtime::RecompiledFunction orig = nullptr;
        static void hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            struct DepthGuard { DepthGuard() { ++t_recordDepth; } ~DepthGuard() { --t_recordDepth; } };
            noteDrawThread(runtime);
            if (t_recordDepth == 0 && g_logic30Active && !g_logicFrameSkipped && !g_replayingDraws && g_recordedDraws.size() < 1024u &&
                g_skippedTaskThread[runtime->eeScheduler().currentThreadId() & 0xFF])
            {
                RecordedDraw draw{};
                draw.func = Func;
                for (int i = 0; i < 8; ++i)
                {
                    draw.gpr[i] = ctx->r[4 + i];
                    draw.fpr[i] = ctx->f[12 + i];
                }
                g_recordedDraws.push_back(draw);
            }
            DepthGuard guard;
            orig(rdram, ctx, runtime);
        }
    };
    using RecordCharDraw = DrawRecorder<0x0056B1C0u, 0>; // ccChar::Draw
    using RecordMenuDisp = DrawRecorder<0x0051CFB0u, 1>; // ccMenuCtrl::Disp
    using RecordMessageDisp = DrawRecorder<0x001A4730u, 2>; // ccMessage::Disp (dialog box)
    using RecordEffDraw = DrawRecorder<0x0013BCB0u, 3>;   // ccEff::Draw (particles, effects)
    using RecordClumpDraw = DrawRecorder<0x0013F470u, 4>; // ccClump::Draw
    using RecordScFade = DrawRecorder<0x0015FB80u, 7>;    // ccScFade::SendPacket (screen fades of events)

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
        __m128i args[8];
    } g_replay;

    void replayContinue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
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
            SET_GPR_U32(ctx, 31, kReplayReturn);
            ctx->pc = draw.func;
            function(rdram, ctx, runtime);
            if (ctx->pc != kReplayReturn)
                return; // the draw jumped elsewhere: the dispatcher follows ctx->pc
        }
        // Done (or the records changed under a preempted replay): run the Breath the replay was inserted before.
        for (int i = 0; i < 8; ++i)
            ctx->r[4 + i] = g_replay.args[i];
        SET_GPR_U32(ctx, 31, g_replay.breathRa);
        g_replay.active = false;
        g_replayingDraws = false;
        ctx->pc = kBreath;
        g_origBreath(rdram, ctx, runtime);
    }

    void hookBreath(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        uint32_t taskFunc = 0u;
        std::memcpy(&taskFunc, rdram + (GPR_U32(ctx, 4) & 0x01FFFFFFu), 4);
        if (g_logicFrameSkipped && !g_roundDuplicate && taskFunc == kCcThFieldDisp && !g_recordedDraws.empty() && !g_replay.active)
        {
            g_replay.active = true;
            g_replay.next = 0;
            g_replay.generation = g_recordGeneration;
            g_replay.breathRa = GPR_U32(ctx, 31);
            for (int i = 0; i < 8; ++i)
                g_replay.args[i] = ctx->r[4 + i];
            g_replayingDraws = true;
            replayContinue(rdram, ctx, runtime);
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

    void installLogic30Hooks(PS2Runtime &runtime)
    {
        if (!g_origBreath)
        {
            g_origBreath = runtime.lookupFunction(kBreath);
            runtime.replaceFunction(kBreath, &hookBreath);
            runtime.registerFunction(kReplayReturn, &replayContinue);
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
        hookOnce(0x0015FB80u, RecordScFade::orig, &RecordScFade::hook);
        hookOnce(0x0013BCB0u, RecordEffDraw::orig, &RecordEffDraw::hook);
        hookOnce(0x0013F470u, RecordClumpDraw::orig, &RecordClumpDraw::hook);
        // ccAnm::Draw is left out: ccChar::Draw already covers characters, and recording it blacked out ccLoadDispTh.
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
    unsigned g_roundCounter = 0;     // bumped by ccSystem::Ctrl for each round
    unsigned g_roundPrepared = ~0u;  // round whose start was handled
    constexpr uint32_t kFieldViewPtr = 0x00379B3Cu;    // ccView* used by cameraSet (field camera)
    constexpr uint32_t kViewBlock = 0x10u, kViewBlockSize = 0x210u; // the matrices ccView::SetView writes
    struct ViewSnap { uint32_t view = 0; float m[kViewBlockSize / 4]; bool valid = false; };
    ViewSnap g_viewPrev, g_viewCur;
    bool g_viewApplied = false;
    // The camera matrix itself (ccCam +0x10, set by ccCam::SetMatrix_PosTarget): ccAnm::Draw rebuilds its view from it.
    struct CamSnap { uint32_t addr = 0; float m[16]; bool valid = false; };
    CamSnap g_camPrev, g_camCur;
    bool g_camApplied = false;
    uint32_t mainCameraMatrix(uint8_t *rdram)
    {
        uint32_t base = 0u, cam = 0u;
        std::memcpy(&base, rdram + 0x0037896Cu, 4); // gp-0x7184
        if (base == 0u || base >= 0x02000000u) return 0u;
        std::memcpy(&cam, rdram + base + 0x50u, 4);
        return (cam != 0u && cam < 0x02000000u) ? cam + 0x10u : 0u;
    }
    struct CoordPos { float t[3]; };
    std::unordered_map<uint32_t, CoordPos> g_coordLogic;  // translations set during the current logic round
    std::unordered_map<uint32_t, CoordPos> g_coordPrevLogic, g_coordCurLogic;
    std::vector<std::pair<uint32_t, CoordPos>> g_coordApplied; // coords moved for the in-between frame (true values)

    template <uint32_t Func>
    struct CoordRecorder
    {
        static inline PS2Runtime::RecompiledFunction orig = nullptr;
        static void hook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t coord = GPR_U32(ctx, 4);
            orig(rdram, ctx, runtime);
            if (g_interpMode && g_logic30Active && !g_logicFrameSkipped && coord != 0u && coord < 0x02000000u)
            {
                CoordPos p;
                std::memcpy(p.t, rdram + coord + 0x70u, 12); // local matrix row 3 = translation
                g_coordLogic[coord] = p;
            }
        }
    };

    constexpr float kExtrapolate = 0.5f; // the in-between frame shows the motion half a logic step ahead
    float *viewWords(uint8_t *rdram, uint32_t view) { return reinterpret_cast<float *>(rdram + view + kViewBlock); }

    void restoreMotion(uint8_t *rdram)
    {
        if (g_viewApplied && g_viewCur.valid)
            std::memcpy(viewWords(rdram, g_viewCur.view), g_viewCur.m, kViewBlockSize);
        g_viewApplied = false;
        if (g_camApplied && g_camCur.valid)
            std::memcpy(rdram + g_camCur.addr, g_camCur.m, 64);
        g_camApplied = false;
        for (const auto &[coord, p] : g_coordApplied)
        {
            std::memcpy(rdram + coord + 0x70u, p.t, 12);
            rdram[coord + 0x8Du] = 1; // recompute the world matrix from the restored local one
        }
        g_coordApplied.clear();
    }

    // Called once at the start of every round (first task ccThControl wakes).
    void prepareRoundMotion(uint8_t *rdram)
    {
        restoreMotion(rdram);
        if (!g_interpMode || !g_logic30Active)
            return;
        if (!g_logicFrameSkipped)
            return; // a logic round: the true state is in memory again
        if (g_roundDuplicate)
            return;
        // The logic round that just ended left state N in memory: N-1 is in the "cur" snapshots.
        uint32_t view = 0u;
        std::memcpy(&view, rdram + kFieldViewPtr, 4);
        g_viewPrev = g_viewCur;
        g_viewCur.valid = false;
        if (view != 0u && view < 0x02000000u)
        {
            g_viewCur.view = view;
            std::memcpy(g_viewCur.m, viewWords(rdram, view), kViewBlockSize);
            g_viewCur.valid = true;
        }
        g_camPrev = g_camCur;
        g_camCur.valid = false;
        if (const uint32_t cm = mainCameraMatrix(rdram))
        {
            g_camCur.addr = cm;
            std::memcpy(g_camCur.m, rdram + cm, 64);
            g_camCur.valid = true;
        }
        if (g_camCur.valid && g_camPrev.valid && g_camPrev.addr == g_camCur.addr)
        {
            const float *a = g_camPrev.m, *b = g_camCur.m;
            float rot = 0.0f, move = 0.0f;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    rot = std::max(rot, std::fabs(b[r * 4 + c] - a[r * 4 + c]));
            for (int c = 0; c < 3; ++c)
                move = std::max(move, std::fabs(b[12 + c] - a[12 + c]));
            if (rot < 0.25f && move < 400.0f && (rot > 0.0f || move > 0.0f))
            {
                float out[16];
                for (int i = 0; i < 16; ++i)
                    out[i] = b[i] + kExtrapolate * (b[i] - a[i]);
                std::memcpy(rdram + g_camCur.addr, out, 64);
                g_camApplied = true;
            }
        }
        g_coordPrevLogic.swap(g_coordCurLogic);
        g_coordCurLogic.swap(g_coordLogic);
        g_coordLogic.clear();

        if (g_viewCur.valid && g_viewPrev.valid && g_viewPrev.view == g_viewCur.view)
        {
            // world->view matrix (+0x10): reject cuts (big turn or big jump of the camera).
            const float *a = g_viewPrev.m, *b = g_viewCur.m;
            float rot = 0.0f, move = 0.0f;
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c)
                    rot = std::max(rot, std::fabs(b[r * 4 + c] - a[r * 4 + c]));
            // Camera translation: the last row of world->screen (+0xD0), relative to its size (a cut jumps far).
            for (int c = 0; c < 3; ++c)
                move = std::max(move, std::fabs(b[60 + c] - a[60 + c]) / (std::fabs(b[60 + c]) + 1.0f));
            const bool changed = std::memcmp(a, b, kViewBlockSize) != 0;
            if (changed && rot < 0.25f && move < 0.3f)
            {
                float *out = viewWords(rdram, view);
                for (uint32_t i = 0; i < kViewBlockSize / 4; ++i)
                    out[i] = b[i] + kExtrapolate * (b[i] - a[i]);
                g_viewApplied = true;
            }
        }
        for (const auto &[coord, cur] : g_coordCurLogic)
        {
            auto it = g_coordPrevLogic.find(coord);
            if (it == g_coordPrevLogic.end())
                continue;
            CoordPos now;
            std::memcpy(now.t, rdram + coord + 0x70u, 12);
            if (std::memcmp(now.t, cur.t, 12) != 0)
                continue; // changed since the logic round (not ours to touch)
            float d[3], len2 = 0.0f;
            for (int i = 0; i < 3; ++i)
            {
                d[i] = cur.t[i] - it->second.t[i];
                len2 += d[i] * d[i];
            }
            if (len2 == 0.0f || len2 > 200.0f * 200.0f)
                continue;
            g_coordApplied.push_back({coord, cur});
            float ext[3];
            for (int i = 0; i < 3; ++i)
                ext[i] = cur.t[i] + kExtrapolate * d[i];
            std::memcpy(rdram + coord + 0x70u, ext, 12);
            rdram[coord + 0x8Du] = 1;
        }
    }

    void hookWakeupThread(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        EeScheduler &ee = runtime->eeScheduler();
        if (GPR_U32(ctx, 31) == kCcThControlWakeReturn)
        {
            if (g_roundPrepared != g_roundCounter)
            {
                g_roundPrepared = g_roundCounter;
                prepareRoundMotion(rdram);
            }
            uint32_t taskFunc = 0u;
            std::memcpy(&taskFunc, rdram + (GPR_U32(ctx, 17) & 0x01FFFFFFu), 4);
            g_skippedTaskThread[GPR_U32(ctx, 4) & 0xFFu] = !isDisplayTask(taskFunc);
            g_taskThread[GPR_U32(ctx, 4) & 0xFFu] = true;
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
        const float factor = (t_inAnmDraw > 0 || g_current == 3 || g_current == 2) ? 1.0f : ps2xWidescreenFactor();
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
            static const bool s_interp = std::getenv("PS2X_DOTHACK_LOGIC30_INTERP") != nullptr;
            static const bool s_replayMode = s_interp || std::getenv("PS2X_DOTHACK_LOGIC30_REPLAY") != nullptr;
            g_interpMode = s_interp;
            ++g_roundCounter;
            g_roundDuplicate = g_logicFrameSkipped && (!s_replayMode || menuMode != -1 || g_foreignDraw);
            if (!g_logicFrameSkipped)
                g_foreignDraw = false; // a new logic frame: look again
        }
        if (!g_logicFrameSkipped)
        {
            g_recordedDraws.clear(); // the next frame steps the logic and records its draws again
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
        if (!g_origSetFrameRate)
        {
            g_origSetFrameRate = runtime.lookupFunction(kSetFrameRate);
            runtime.replaceFunction(kSetFrameRate, &hookSetFrameRate);
        }
        {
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
                // stay 4:3 between bars. The HUD over the scene is left as drawn (stretched), as with PCSX2's patch.
                ps2x::hud::Rule rule;
                rule.pathMask = 0u;
                rule.scenePathMask = 0x3u;
                ps2x::hud::enable(ps2xWidescreenFactor(), rule);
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
        runtime.replaceFunction(kMwBload, &hookMwBload);
        g_origInitializeCppRts = runtime.lookupFunction(kInitializeCppRts);
        if (g_origInitializeCppRts)
            runtime.replaceFunction(kInitializeCppRts, &hookInitializeCppRts);
        runtime.replaceFunction(kSceDevctl, &hookSceDevctl);
        // ccHeap::InitFirst mallocs one ~25 MB pool from the end of the program; the runtime heap must reach the
        // bottom of the main thread's stack (32 KB at the top of RAM) like the kernel's.
        g_ps2GuestHeapEndOverride = 0x01FF8000u;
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
