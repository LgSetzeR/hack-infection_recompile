#include <map>
#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "runtime/ps2_profiler.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_hud_layout.h"
#include "runtime/gs/gs_pgs.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <ctime>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <sstream>
#include "runtime/ps2_settings.h"
#include "runtime/ps2_sysstats.h"
#include "runtime/ps2_intro_video.h"
#include "runtime/ps2_ingame_menu.h"
#include "vu/ps2_vu0_native_dothack.h"
#include <memory>
#include <atomic>
// LOCAL PATCH: declared at global scope; a block-scope extern inside the anonymous namespace below names a different variable under GCC.
extern std::atomic<uint64_t> g_ps2SwapCount;

namespace
{
    struct WatchRange
    {
        uint32_t start = 0u;
        uint32_t length = 0u;
        uint64_t fromVsync = 0u;
    };

    WatchRange parseWatchRange()
    {
        WatchRange range;
        const char *value = std::getenv("PS2X_WATCH");
        if (!value || !*value)
            return range;
        char *end = nullptr;
        range.start = static_cast<uint32_t>(std::strtoul(value, &end, 0)) & 0x1FFFFFFFu;
        range.length = 4u;
        if (end && *end == ':')
            range.length = static_cast<uint32_t>(std::strtoul(end + 1, &end, 0));
        if (end && *end == ':')
            range.fromVsync = std::strtoull(end + 1, nullptr, 0);
        return range;
    }

    const WatchRange kWatchRange = parseWatchRange();
    const uint8_t *s_watchRdram = nullptr;
    const GSRegisters *s_watchGs = nullptr;

    bool looksLikeReturnAddress(const uint8_t *rdram, uint32_t value)
    {
        if ((value & 3u) != 0u || value < 0x00100008u || value >= PS2_RAM_SIZE)
            return false;
        uint32_t call = 0u;
        std::memcpy(&call, rdram + value - 8u, sizeof(call));
        const bool isJal = (call >> 26) == 3u;
        const bool isJalr = (call >> 26) == 0u && (call & 0x3Fu) == 9u;
        return isJal || isJalr;
    }
}

uint32_t g_ps2WatchStart = kWatchRange.start;
uint32_t g_ps2WatchLength = kWatchRange.length;

void ps2ReportWatchedWrite(uint32_t guestAddr, uint32_t size, uint64_t valueLo, uint64_t valueHi,
                           const char *op, const R5900Context *ctx)
{
    if (kWatchRange.fromVsync != 0u &&
        (!s_watchGs || s_watchGs->vsyncTick.load(std::memory_order_relaxed) < kWatchRange.fromVsync))
        return;
    static std::atomic<uint32_t> s_reports{0u};
    if (s_reports.fetch_add(1u, std::memory_order_relaxed) >= 4000u)
        return;
    std::fprintf(stderr, "[watch] %s addr=0x%08x size=%u value=0x%016llx%016llx pc=0x%08x ra=0x%08x\n",
                 op, guestAddr, size, static_cast<unsigned long long>(valueHi),
                 static_cast<unsigned long long>(valueLo), ctx ? ctx->pc : 0u,
                 ctx ? getRegU32(ctx, 31) : 0u);
    if (!ctx || !s_watchRdram)
        return;
    // Saved return addresses found in the stack frame give a rough backtrace.
    const uint32_t sp = getRegU32(ctx, 29) & 0x1FFFFFFFu;
    std::fprintf(stderr, "[watch]   a0-a3=%08x %08x %08x %08x s0-s8=%08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
                 getRegU32(ctx, 4), getRegU32(ctx, 5), getRegU32(ctx, 6), getRegU32(ctx, 7),
                 getRegU32(ctx, 16), getRegU32(ctx, 17), getRegU32(ctx, 18), getRegU32(ctx, 19),
                 getRegU32(ctx, 20), getRegU32(ctx, 21), getRegU32(ctx, 22), getRegU32(ctx, 23),
                 getRegU32(ctx, 30));
    std::fprintf(stderr, "[watch]   sp=0x%08x stack:", sp);
    for (uint32_t offset = 0u; offset < 0x400u && sp + offset + 4u <= PS2_RAM_SIZE; offset += 4u)
    {
        uint32_t value = 0u;
        std::memcpy(&value, s_watchRdram + sp + offset, sizeof(value));
        if (looksLikeReturnAddress(s_watchRdram, value))
            std::fprintf(stderr, " +0x%x=0x%08x", offset, value);
    }
    std::fputc('\n', stderr);
}

namespace ps2_stubs
{
    void resetSifState();
    void padSampleHostInput();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

extern uint32_t g_ps2GuestHeapEndOverride; // Kernel/Syscalls/System.cpp (LOCAL PATCH)
#define kGuestHeapHardLimit (g_ps2GuestHeapEndOverride ? g_ps2GuestHeapEndOverride : 0x01F00000u)

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;

    // Interrupt/alarm/callback handlers run on the EE kernel stack on hardware,
    // which lives below the user area (0x00080000). Keep their stacks there:
    // games freely place thread stacks at the top of user RAM.
    constexpr uint32_t kAsyncCallbackStackFloor = 0x00020000u;
    constexpr uint32_t kAsyncCallbackStackTop = 0x00080000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
        bool wrapped = false;
    };

    thread_local DispatchHistory g_dispatchHistory;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

// LOCAL PATCH: 48 kHz stereo frames handed to the sound card so far (= the position in captures/audio_played.raw), so a
// problem marked with F12 can be found in the recording.
std::atomic<uint64_t> g_ps2AudioPlayedFrames{0};

namespace
{
    // SPU2 output from the IOP, pulled by raylib's audio thread.
    std::atomic<ps2x::iop::IopSubsystem *> g_spu2AudioSource{nullptr};
#if !defined(PLATFORM_VITA)
    AudioStream g_spu2Stream{};

    void spu2AudioCallback(void *buffer, unsigned int frames)
    {
        g_ps2AudioPlayedFrames.fetch_add(frames, std::memory_order_relaxed);
        auto *out = static_cast<int16_t *>(buffer);
        size_t produced = 0u;
        if (ps2x::iop::IopSubsystem *iop = g_spu2AudioSource.load())
            produced = iop->readAudio(out, frames);
        std::fill(out + produced * 2u, out + static_cast<size_t>(frames) * 2u, int16_t{0});

        // PS2X_AUDIO_DUMP=<file>: append the played 48 kHz stereo s16 PCM.
        static FILE *s_dump = []() -> FILE *
        {
            const char *path = std::getenv("PS2X_AUDIO_DUMP");
            return (path && *path) ? std::fopen(path, "wb") : nullptr;
        }();
        if (s_dump)
        {
            std::fwrite(out, sizeof(int16_t) * 2u, frames, s_dump);
            std::fflush(s_dump);
        }
    }
#endif
}

// Interlaced field rendering: games draw each field into a half-height buffer (e.g. 512x224 for
// a 448-line display) and alternate buffers per VSync, offsetting the odd field by half a line.
// Showing each field as a full frame makes the picture bob up and down; weave the latest two
// fields instead, like a TV does. PS2X_DEINTERLACE=0 disables this.
static bool DeinterlaceEnabled()
{
    static const bool s_deinterlace = []()
    {
        const char *value = std::getenv("PS2X_DEINTERLACE");
        return !(value && value[0] == '0');
    }();
    return s_deinterlace;
}

class FieldWeaver
{
public:
    // Writes `field` (width x height, packed RGBA) woven with the previous field into `out`:
    // 2 * height rows, outStrideBytes apart.
    void weave(const uint8_t *field, size_t fieldBytes, uint32_t width, uint32_t height, uint64_t tick, uint8_t *out,
               size_t outStrideBytes)
    {
        const size_t rowBytes = static_cast<size_t>(width) * 4u;
        const bool havePrevious = m_width == width && m_height == height && m_previous.size() >= rowBytes * height;
        // Which output rows the current field owns. The field shown can lag the VSync it is
        // shown on (asynchronous rasterisation, dropped frames, a GPU readback), so pick the
        // order that combs least against the previous field instead of trusting VSync parity,
        // and only switch on a clear win.
        uint32_t parity = static_cast<uint32_t>(tick & 1u);
        if (havePrevious && height > 4u)
        {
            uint64_t combEven = 0u; // current on even rows: missing row above is previous[y-1]
            uint64_t combOdd = 0u;  // current on odd rows: missing row below is previous[y+1]
            for (uint32_t y = 1u; y + 1u < height; y += 2u)
            {
                const uint8_t *current = field + static_cast<size_t>(y) * rowBytes;
                const uint8_t *above = m_previous.data() + static_cast<size_t>(y - 1u) * rowBytes;
                const uint8_t *below = m_previous.data() + static_cast<size_t>(y + 1u) * rowBytes;
                for (uint32_t x = 0; x < width; x += 4u)
                {
                    const uint8_t *c = current + x * 4u;
                    const uint8_t *a = above + x * 4u;
                    const uint8_t *b = below + x * 4u;
                    for (uint32_t ch = 0; ch < 3u; ++ch)
                    {
                        combEven += static_cast<uint32_t>(std::abs(static_cast<int>(c[ch]) - static_cast<int>(a[ch])));
                        combOdd += static_cast<uint32_t>(std::abs(static_cast<int>(c[ch]) - static_cast<int>(b[ch])));
                    }
                }
            }
            if (combEven * 5u < combOdd * 4u)
                m_parity = 0u;
            else if (combOdd * 5u < combEven * 4u)
                m_parity = 1u;
            parity = m_parity;
        }
        const uint32_t fieldRows = std::min<uint32_t>(height, static_cast<uint32_t>(fieldBytes / rowBytes));
        for (uint32_t y = 0; y < fieldRows; ++y)
        {
            const uint8_t *current = field + static_cast<size_t>(y) * rowBytes;
            const uint8_t *previous = havePrevious ? m_previous.data() + static_cast<size_t>(y) * rowBytes : current;
            // The missing line sits between current lines y and y+1 (even field) or y-1 and y
            // (odd field).
            const uint32_t neighbourY = parity == 0u ? std::min(y + 1u, fieldRows - 1u) : (y == 0u ? 0u : y - 1u);
            const uint8_t *neighbour = field + static_cast<size_t>(neighbourY) * rowBytes;
            std::memcpy(out + static_cast<size_t>(2u * y + parity) * outStrideBytes, current, rowBytes);
            uint8_t *missing = out + static_cast<size_t>(2u * y + (1u - parity)) * outStrideBytes;
            // Motion adaptive: keep the previous field where the picture is static (full
            // vertical detail), interpolate where it moved so consecutive frames do not comb.
            for (uint32_t x = 0; x < width; ++x)
            {
                const uint8_t *cur = current + x * 4u;
                const uint8_t *nb = neighbour + x * 4u;
                const uint8_t *prev = previous + x * 4u;
                uint8_t *dst = missing + x * 4u;
                int difference = 0;
                uint8_t interpolated[4];
                for (uint32_t c = 0; c < 4u; ++c)
                {
                    interpolated[c] = static_cast<uint8_t>((static_cast<uint32_t>(cur[c]) + nb[c] + 1u) >> 1u);
                    if (c < 3u)
                        difference += std::abs(static_cast<int>(prev[c]) - static_cast<int>(interpolated[c]));
                }
                // LOCAL PATCH: ramp from "keep the old line" to "interpolate" instead of one hard threshold.
                const int weight = std::clamp((difference - 24) * 256 / 48, 0, 256);
                for (uint32_t c = 0; c < 4u; ++c)
                    dst[c] = static_cast<uint8_t>((prev[c] * (256 - weight) + interpolated[c] * weight + 128) >> 8);
            }
        }
        m_previous.assign(field, field + std::min(fieldBytes, rowBytes * height));
        m_width = width;
        m_height = height;
    }

private:
    std::vector<uint8_t> m_previous;
    uint32_t m_width = 0u;
    uint32_t m_height = 0u;
    uint32_t m_parity = 0u;
};

// Diagnostics: PS2X_FRAME_DUMP_DIR=<dir> saves the presented frame as PNG every
// PS2X_FRAME_DUMP_INTERVAL ticks (120 by default) from PS2X_FRAME_DUMP_FROM on, so a run can be
// inspected without watching the window.
extern std::atomic<long long> g_ps2CaptureTraceTick; // gs_frontend.cpp
extern std::atomic<bool> g_ps2StageDetected;         // ps2_vu1_core.cpp
extern std::atomic<bool> g_ps2MouseLookActive;       // Pad.cpp: the mouse is captured and turns the camera
extern std::atomic<float> g_ps2MouseStickX;          // Pad.cpp
extern std::atomic<float> g_ps2MouseStickY;          // Pad.cpp

// LOCAL PATCH: pictures shown whose content differs from the one before. The title's first number counts every refresh of
// the window, which can read 57 while the game repeats frames; this one is the game's real frame rate.
static std::atomic<uint64_t> s_newFrames{0};
extern std::atomic<uint64_t> g_ps2Vif1EeWaitNs; // ps2_memory.cpp
extern std::atomic<uint64_t> g_ps2Vif1IdleNs;   // ps2_memory.cpp
std::vector<std::pair<uintptr_t, uint64_t>> ps2x_takeVif1WaitCallers(); // ps2_memory.cpp

// LOCAL PATCH: performance recorder. Always on (PS2X_PERF=0 turns it off): one CSV row per second in captures/perf_<date>.csv with
//   present_fps / game_fps  window redraws per second / frames of the game that really changed the picture
//   vsync_per_s             emulated vblanks per real second (60 = the emulated machine runs at full speed)
//   f_p50/p95/max_ms        time between new game frames; v1..v4p: how many of them took 1, 2, 3 or 4+ vblanks (60/30/20/15 fps)
//   slow25/slow50           new-frame gaps over 25 / 50 ms; repeats: presented frames identical to the one before
//   ee_wait_ms ...          where the game's CPU waited (VIF1 thread), VIF1 thread idle, IOP emulation, audio underruns/drops/buffer
//   waitN_addr/ms/n         the three register addresses (0xFFFF000n = code path) the game's CPU waited on longest
// The whole run can be summarised afterwards with scripts/perf_summary.py.
struct PerfRecorder
{
    std::vector<float> gaps;       // ms between new game frames this second
    uint32_t bins[4] = {0, 0, 0, 0};
    uint32_t repeats = 0;
    uint64_t lastNewTick = 0;
    std::chrono::steady_clock::time_point lastNewTime{};
    bool haveLastNew = false;
    uint64_t lastTick = 0;
    bool file = false;
    bool opened = false;
};
static PerfRecorder s_perf;

#if defined(_WIN32)
// windows.h clashes with raylib here; this is the one call needed (the primary monitor's size, for aspect = auto).
extern "C" __declspec(dllimport) int __stdcall GetSystemMetrics(int index);
#endif

// LOCAL PATCH: widescreen / ultrawide. settings [video] aspect -> PS2X_WIDESCREEN = 16:9 | 21:9 | 32:9 | auto (the
// monitor's own shape). ps2xWidescreenShape() is the picture's width / height; ps2xWidescreenFactor() the horizontal
// camera scale Shinobi's AdjustDisplayGameAspect passes to HyScreen::SetAspect (1.0 on the PS2; PCSX2's 16:9 patch by
// nemesis2000 puts 0.75 there, i.e. (4/3) / (16/9)).
double ps2xWidescreenShape()
{
    static const double s_shape = []() -> double
    {
        const char *value = std::getenv("PS2X_WIDESCREEN");
        const std::string aspect = value ? value : "";
        double shape = 4.0 / 3.0;
        if (aspect == "16:9")
            shape = 16.0 / 9.0;
        else if (aspect == "21:9")
            shape = 64.0 / 27.0; // "21:9" monitors are 2560x1080 / 3440x1440 class
        else if (aspect == "32:9")
            shape = 32.0 / 9.0;
        else if (aspect == "auto")
        {
#if defined(_WIN32)
            const int w = GetSystemMetrics(0 /* SM_CXSCREEN */), h = GetSystemMetrics(1 /* SM_CYSCREEN */);
            if (w > 0 && h > 0)
                shape = static_cast<double>(w) / static_cast<double>(h);
#endif
        }
        shape = std::max(shape, 4.0 / 3.0);
        if (aspect == "16:9" || aspect == "21:9" || aspect == "32:9" || aspect == "auto")
            std::fprintf(stderr, "[widescreen] %s: picture %.3f:1, camera width x%.3f\n", aspect.c_str(), shape,
                         shape / (4.0 / 3.0));
        return shape;
    }();
    return s_shape;
}

float ps2xWidescreenFactor()
{
    return static_cast<float>((4.0 / 3.0) / ps2xWidescreenShape());
}

// LOCAL PATCH: one clock for the perf CSV's time_s and the F12 marks, so a mark can be found in the CSV.
// The statistics text of the window title (written by the presentation's drawFps, read by the title update).
static std::mutex g_ps2StatsTitleMutex;
static std::string g_ps2StatsTitle;

static double RunSeconds()
{
    static const auto s_t0 = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - s_t0).count();
}
static float s_lastSecondWorstMs = 0.0f; // slowest frame gap of the last full second (title bar, F12 marks)
static double s_lastSecondGameFps = 0.0;

// A presented frame: `isNew` when its picture differs from the previous one.
static void PerfNoteFrame(bool isNew, uint64_t tick)
{
    PerfRecorder &p = s_perf;
    if (!isNew)
    {
        ++p.repeats;
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (p.haveLastNew)
    {
        const float gapMs = static_cast<float>(std::chrono::duration<double, std::milli>(now - p.lastNewTime).count());
        p.gaps.push_back(gapMs);
        // How many 1/60 s vblanks the game took for this frame, by measured time (the tick counter is not reliable here).
        const uint32_t vblanks = gapMs < 25.0f ? 1u : gapMs < 41.7f ? 2u : gapMs < 58.3f ? 3u : 4u;
        ++p.bins[vblanks - 1u];
    }
    p.lastNewTime = now;
    p.lastNewTick = tick;
    p.haveLastNew = true;
}

std::vector<std::pair<uintptr_t, uint64_t>> ps2x_takeVif1WaitCallers(); // ps2_memory.cpp
struct Vif1WaitAddress
{
    uint32_t address;
    uint64_t ns;
    uint64_t count;
};
std::vector<Vif1WaitAddress> ps2x_takeVif1WaitAddresses(); // ps2_memory.cpp
std::string ps2x_takeGuestBlockStats(double seconds, uint64_t minCount); // EeScheduler.cpp

// The rows go to the disk on a thread of their own: the write was made by the window thread, and a slow disk (300 ms when
// another program keeps it busy) froze the picture.
struct PerfWriter
{
    std::string path;
    std::mutex mutex;
    std::condition_variable wake;
    std::string pending;
    bool started = false;

    static PerfWriter &instance()
    {
        static PerfWriter *s_writer = new PerfWriter; // never destroyed: its thread runs until the process ends
        return *s_writer;
    }
    void add(std::string row)
    {
        std::lock_guard<std::mutex> lock(mutex);
        pending += row;
        if (!started)
        {
            started = true;
            std::thread([this]() { run(); }).detach();
        }
        wake.notify_one();
    }
    void run()
    {
        FILE *file = std::fopen(path.c_str(), "w");
        for (;;)
        {
            std::string rows;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait(lock, [this]() { return !pending.empty(); });
                rows.swap(pending);
            }
            if (file)
            {
                std::fwrite(rows.data(), 1, rows.size(), file);
                std::fflush(file);
            }
        }
    }
};

template <typename... Args>
static void PerfPrint(std::string &out, const char *format, Args... args)
{
    const int size = std::snprintf(nullptr, 0, format, args...);
    if (size <= 0)
        return;
    const size_t at = out.size();
    out.resize(at + size_t(size) + 1u);
    std::snprintf(out.data() + at, size_t(size) + 1u, format, args...);
    out.resize(at + size_t(size));
}

static void PerfWriteRow(double seconds, uint64_t tick, double presentFps, double gameFps, const char *rendererTag)
{
    static const bool s_enabled = []() { const char *v = std::getenv("PS2X_PERF"); return !(v && v[0] == '0'); }();
    if (!s_enabled)
        return;
    PerfRecorder &p = s_perf;
    std::string row;
    if (!p.opened)
    {
        p.opened = true;
        std::error_code ec;
        std::filesystem::create_directories("captures", ec);
        const std::time_t t = std::time(nullptr);
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", std::localtime(&t));
        const std::string path = std::string("captures/perf_") + stamp + ".csv";
        p.file = true;
        PerfWriter::instance().path = path;
        {
            PerfPrint(row,
                         "time_s,stage,renderer,present_fps,game_fps,swap_fps,vsync_per_s,f_p50_ms,f_p95_ms,f_max_ms,v1,v2,v3,v4p,slow25,slow50,"
                         "repeats,ee_wait_ms,other_wait_ms,vif1_idle_ms,iop_ms,aud_calls,aud_under,aud_drop,aud_buf_ms,"
                         "w1_addr,w1_ms,w1_n,w2_addr,w2_ms,w2_n,w3_addr,w3_ms,w3_n,blocked,system\n");
            std::fprintf(stderr, "[perf] recording to %s\n", path.c_str());
        }
    }
    if (!p.file)
        return;
    static uint64_t s_lastEe = 0u, s_lastOther = 0u, s_lastIdle = 0u, s_lastIop = 0u, s_lastAudCalls = 0u, s_lastAudUnder = 0u,
                    s_lastAudDrop = 0u;
    extern std::atomic<uint64_t> g_ps2Vif1OtherWaitNs;
    extern std::atomic<uint64_t> g_ps2IopNs;
    extern std::atomic<uint64_t> g_ps2AudioCalls, g_ps2AudioUnderruns, g_ps2AudioDropped;
    extern std::atomic<uint32_t> g_ps2AudioBuffered;
    const uint64_t ee = g_ps2Vif1EeWaitNs.load(std::memory_order_relaxed);
    const uint64_t other = g_ps2Vif1OtherWaitNs.load(std::memory_order_relaxed);
    const uint64_t idle = g_ps2Vif1IdleNs.load(std::memory_order_relaxed);
    const uint64_t iop = g_ps2IopNs.load(std::memory_order_relaxed);
    const uint64_t calls = g_ps2AudioCalls.load(std::memory_order_relaxed);
    const uint64_t under = g_ps2AudioUnderruns.load(std::memory_order_relaxed);
    const uint64_t drop = g_ps2AudioDropped.load(std::memory_order_relaxed);
    std::sort(p.gaps.begin(), p.gaps.end());
    auto pct = [&](double q) { return p.gaps.empty() ? 0.0 : static_cast<double>(p.gaps[std::min(p.gaps.size() - 1u, static_cast<size_t>(q * p.gaps.size()))]); };
    uint32_t slow25 = 0u, slow50 = 0u;
    for (float g : p.gaps)
    {
        slow25 += g > 25.0f ? 1u : 0u;
        slow50 += g > 50.0f ? 1u : 0u;
    }
    const double vsyncPerSec = p.lastTick != 0u && tick >= p.lastTick ? (tick - p.lastTick) / seconds : 0.0;
    // The game's own display swaps per second (counted at the GS, exact), unlike game_fps which compares sampled pixels of
    // the shown picture and can miss small changes. If swap_fps is about 60 while game_fps is about 50, the "repeats" are
    // a measuring artefact; if both are about 50, the game really makes fewer new frames.
    static uint64_t s_lastSwaps = 0u;
    const uint64_t swapsNow = g_ps2SwapCount.load(std::memory_order_relaxed);
    const double swapFps = static_cast<double>(swapsNow - s_lastSwaps) / seconds;
    s_lastSwaps = swapsNow;
    std::string system = ps2x::sysstats::summary();
    std::replace(system.begin(), system.end(), ',', ';');
    PerfPrint(row, "%.1f,%d,%s,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%u,%u,%u,%u,%u,%u,%u,%.0f,%.0f,%.0f,%.0f,%llu,%llu,%llu,%.0f",
                 RunSeconds(),
                 g_ps2StageDetected.load(std::memory_order_relaxed) ? 1 : 0, rendererTag, presentFps, gameFps, swapFps, vsyncPerSec, pct(0.5),
                 pct(0.95), p.gaps.empty() ? 0.0 : static_cast<double>(p.gaps.back()), p.bins[0], p.bins[1], p.bins[2], p.bins[3],
                 slow25, slow50, p.repeats, (ee - s_lastEe) / 1e6 / seconds, (other - s_lastOther) / 1e6 / seconds,
                 (idle - s_lastIdle) / 1e6 / seconds,
                 (iop - s_lastIop) / 1e6 / seconds, static_cast<unsigned long long>(calls - s_lastAudCalls),
                 static_cast<unsigned long long>(under - s_lastAudUnder), static_cast<unsigned long long>(drop - s_lastAudDrop),
                 g_ps2AudioBuffered.load(std::memory_order_relaxed) / 48.0);
    auto waits = ps2x_takeVif1WaitAddresses();
    std::sort(waits.begin(), waits.end(), [](const Vif1WaitAddress &a, const Vif1WaitAddress &b) { return a.ns > b.ns; });
    // LOCAL PATCH: the same in the log (PS2X_STATS_LOG): which register (or 0xFFFF00xx code path) made the game wait.
    static const bool s_statsLog = std::getenv("PS2X_STATS_LOG") != nullptr;
    if (s_statsLog)
        for (size_t i = 0; i < waits.size() && i < 4u; ++i)
            std::fprintf(stderr, "[wait]   %5.0f ms/s  at %08X (%llu times)\n", waits[i].ns / 1e6 / seconds, waits[i].address,
                         static_cast<unsigned long long>(waits[i].count));
    for (size_t i = 0; i < 3u; ++i)
    {
        if (i < waits.size())
            PerfPrint(row, ",%08X,%.0f,%llu", waits[i].address, waits[i].ns / 1e6 / seconds,
                         static_cast<unsigned long long>(waits[i].count));
        else
            PerfPrint(row, ",,,");
    }
    // What the guest's threads waited for this second (frequent waits only), see ps2x_takeGuestBlockStats in EeScheduler.cpp.
    const std::string blocked = ps2x_takeGuestBlockStats(seconds, static_cast<uint64_t>(10.0 * seconds));
    PerfPrint(row, ",%s,%s\n", blocked.c_str(), system.c_str());
    PerfWriter::instance().add(std::move(row));
    s_lastEe = ee;
    s_lastOther = other;
    s_lastIdle = idle;
    s_lastIop = iop;
    s_lastAudCalls = calls;
    s_lastAudUnder = under;
    s_lastAudDrop = drop;
    p.gaps.clear();
    p.bins[0] = p.bins[1] = p.bins[2] = p.bins[3] = 0u;
    p.repeats = 0u;
    p.lastTick = tick;
}

// LOCAL PATCH: frame timeline. Called on the game thread at each buffer swap (sceGsSwapDBuff*, once per game frame). Splits
// the time since the previous swap into: asleep in the scheduler (nothing to run), IOP emulation, waiting for the VIF1
// thread, and the rest (the game's own code). A frame is "slow" when it took 2+ vblanks (> 25 ms). Every 10 s a
// [frame-split] summary compares fast and slow frames; with PS2X_FRAME_TIMELINE=1 each slow frame also gets a
// [slow-frame] line. "by deadline" = the first vblank after the swap: how much of that window the game worked and how much
// it slept (sleeping before the deadline in a frame that missed it = waiting on something, not out of time).
extern std::atomic<uint64_t> g_ps2EeSleepNs, g_ps2VblankLateNs, g_ps2VblankLateMaxNs, g_ps2VblankCount;
extern std::atomic<bool> g_ps2SwapArmed;
extern std::atomic<uint64_t> g_ps2FirstVblankNs, g_ps2FirstVblankSleepNs;
extern std::atomic<uint64_t> g_ps2IopNs;
extern std::atomic<uint64_t> g_ps2Vif1OtherWaitNs;

// The game's idle thread spinning until the next vblank (dothack_overlays.cpp hookWakeupThread): not work, though the
// processor is busy. [real-work] = what a frame really needs of its 16.7 ms.
std::atomic<uint64_t> g_ps2GuestIdleNs{0};
std::atomic<int64_t> g_ps2GuestIdleAt{0}; // steady clock, last time round that loop
std::atomic<uint64_t> g_ps2SwapCount{0}; // the game's own buffer swaps (sceGsSwapDBuff / Dc), exact

void ps2xFrameTimelineSwap(PS2Runtime *runtime)
{
    g_ps2SwapCount.fetch_add(1u, std::memory_order_relaxed);
    struct Counters
    {
        uint64_t t, sleep, iop, eeWait, vif1Idle, winWait, tick;
    };
    struct Sum
    {
        uint64_t n = 0;
        double work = 0, game = 0, iop = 0, eeWait = 0, vif1Busy = 0, winWait = 0, earlyWork = 0, earlySleep = 0, gap = 0;
        void add(double gapMs, double workMs, double gameMs, double iopMs, double eeWaitMs, double vif1BusyMs, double winWaitMs,
                 double earlyWorkMs, double earlySleepMs)
        {
            ++n;
            gap += gapMs;
            work += workMs;
            game += gameMs;
            iop += iopMs;
            eeWait += eeWaitMs;
            vif1Busy += vif1BusyMs;
            winWait += winWaitMs;
            earlyWork += earlyWorkMs;
            earlySleep += earlySleepMs;
        }
        std::string line() const
        {
            if (n == 0)
                return "-";
            char text[256];
            const double d = static_cast<double>(n);
            std::snprintf(text, sizeof(text),
                          "gap %.1f | work %.1f = game %.1f + iop %.1f + vif1-wait %.1f | by deadline: worked %.1f slept %.1f | "
                          "vif1 busy %.1f, window waits %.1f",
                          gap / d, work / d, game / d, iop / d, eeWait / d, earlyWork / d, earlySleep / d, vif1Busy / d,
                          winWait / d);
            return text;
        }
    };
    static const bool s_detail = std::getenv("PS2X_FRAME_TIMELINE") != nullptr;
    static bool s_have = false;
    static Counters s_last{};
    static Sum s_fast, s_slow;
    static uint64_t s_windowStart = 0, s_lateAt = 0, s_lateCountAt = 0;

    const Counters now{static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now().time_since_epoch())
                                                 .count()),
                       g_ps2EeSleepNs.load(std::memory_order_relaxed),
                       g_ps2IopNs.load(std::memory_order_relaxed),
                       g_ps2Vif1EeWaitNs.load(std::memory_order_relaxed),
                       g_ps2Vif1IdleNs.load(std::memory_order_relaxed),
                       g_ps2Vif1OtherWaitNs.load(std::memory_order_relaxed),
                       runtime ? runtime->eeScheduler().currentVSyncTick() : 0u};
    const uint64_t firstVblank = g_ps2FirstVblankNs.load(std::memory_order_relaxed);
    const uint64_t firstVblankSleep = g_ps2FirstVblankSleepNs.load(std::memory_order_relaxed);
    g_ps2SwapArmed.store(true, std::memory_order_relaxed); // the scheduler notes the next vblank for the next frame
    if (!s_have)
    {
        s_have = true;
        s_last = now;
        s_windowStart = now.t;
        return;
    }
    const auto ms = [](uint64_t ns) { return static_cast<double>(ns) / 1e6; };
    const double gap = ms(now.t - s_last.t);
    const double sleep = ms(now.sleep - s_last.sleep);
    const double iop = std::min(ms(now.iop - s_last.iop), gap);
    const double eeWait = ms(now.eeWait - s_last.eeWait);
    const double work = std::max(gap - sleep, 0.0);
    const double game = std::max(work - iop - eeWait, 0.0);
    const double vif1Busy = std::max(gap - ms(now.vif1Idle - s_last.vif1Idle), 0.0);
    const double winWait = ms(now.winWait - s_last.winWait);
    double earlyWork = work, earlySleep = sleep;
    if (firstVblank > s_last.t && firstVblank <= now.t && firstVblankSleep >= s_last.sleep)
    {
        earlySleep = ms(firstVblankSleep - s_last.sleep);
        earlyWork = std::max(ms(firstVblank - s_last.t) - earlySleep, 0.0);
    }
    const bool slow = gap > 25.0;
    static uint64_t s_idleAt = 0;
    static std::vector<float> s_real;
    const uint64_t idleNow = g_ps2GuestIdleNs.load(std::memory_order_relaxed);
    s_real.push_back(static_cast<float>(std::max(work - ms(idleNow - s_idleAt), 0.0)));
    s_idleAt = idleNow;
    (slow ? s_slow : s_fast).add(gap, work, game, iop, eeWait, vif1Busy, winWait, earlyWork, earlySleep);
    if (slow && s_detail)
        std::fprintf(stderr,
                     "[slow-frame] t=%.1f gap=%.1f vblanks=%llu | work %.1f = game %.1f + iop %.1f + vif1-wait %.1f | asleep %.1f | "
                     "by deadline: worked %.1f slept %.1f | vif1 busy %.1f\n",
                     RunSeconds(), gap, static_cast<unsigned long long>(now.tick - s_last.tick), work, game, iop, eeWait, sleep,
                     earlyWork, earlySleep, vif1Busy);
    s_last = now;
    if (now.t - s_windowStart >= 10000000000ull)
    {
        const uint64_t late = g_ps2VblankLateNs.load(std::memory_order_relaxed);
        const uint64_t lateCount = g_ps2VblankCount.load(std::memory_order_relaxed);
        const uint64_t frames = s_fast.n + s_slow.n;
        static uint64_t s_producedAt = 0, s_droppedAt = 0;
        uint64_t produced = 0, dropped = 0, waiting = 0;
        ps2x::pgs::frameStats(produced, dropped, waiting);
        std::fprintf(stderr,
                     "[frame-split] t=%.0f frames=%llu slow=%llu (%.0f%%) vblank late avg %.2f max %.2f ms | renderer pictures %llu, "
                     "dropped before the window %llu, waiting %llu\n"
                     "[frame-split]   fast: %s\n[frame-split]   slow: %s\n",
                     RunSeconds(), static_cast<unsigned long long>(frames), static_cast<unsigned long long>(s_slow.n),
                     frames ? 100.0 * s_slow.n / frames : 0.0,
                     lateCount > s_lateCountAt ? ms(late - s_lateAt) / static_cast<double>(lateCount - s_lateCountAt) : 0.0,
                     ms(g_ps2VblankLateMaxNs.exchange(0, std::memory_order_relaxed)),
                     static_cast<unsigned long long>(produced - s_producedAt), static_cast<unsigned long long>(dropped - s_droppedAt),
                     static_cast<unsigned long long>(waiting), s_fast.line().c_str(), s_slow.line().c_str());
        if (!s_real.empty())
        {
            std::sort(s_real.begin(), s_real.end());
            const auto q = [](double f) { return s_real[std::min(s_real.size() - 1, static_cast<size_t>(f * s_real.size()))]; };
            std::fprintf(stderr, "[real-work] game thread ms per frame: p50 %.1f p75 %.1f p95 %.1f max %.1f | over 16.7: %d of %d\n", q(0.5),
                         q(0.75), q(0.95), s_real.back(),
                         static_cast<int>(std::count_if(s_real.begin(), s_real.end(), [](float v) { return v > 16.7f; })),
                         static_cast<int>(s_real.size()));
            s_real.clear();
        }
        s_producedAt = produced;
        s_droppedAt = dropped;
        s_fast = Sum{};
        s_slow = Sum{};
        s_windowStart = now.t;
        s_lateAt = late;
        s_lateCountAt = lateCount;
    }
}

// LOCAL PATCH: skippable start-up logos. Shinobi's LogoDisp shows SEGA, Overworks and ADX (5 s each, no button checked) and
// the content notice (3 s, skippable on the PS2 too). Each logo function (ps2__SEGALogo/OWLogo/ADXLogo/Violence__8LogoDisp,
// runner/*.cpp) calls this on entry with the LogoDisp object: its step is at +0x40 (2 = holding the logo) and the hold
// countdown at +0x48. After a fresh press of Start / Cross / Circle (pad) or Enter / Space / Escape / X / Z, or always with
// [game] skip_intro (PS2X_SKIP_INTRO=1), the countdown is set to 0: the game fades the logo out the normal way and moves
// on, for this and every later logo of the sequence (about 1 s each instead of 6).
static bool LogoSkipInputDown()
{
    if (!IsWindowReady())
        return false;
    for (int key : {KEY_ENTER, KEY_KP_ENTER, KEY_SPACE, KEY_ESCAPE, KEY_X, KEY_Z})
        if (IsKeyDown(key))
            return true;
    for (int pad = 0; pad < 4; ++pad)
        if (IsGamepadAvailable(pad))
            for (int button : {GAMEPAD_BUTTON_RIGHT_FACE_DOWN, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT, GAMEPAD_BUTTON_MIDDLE_RIGHT})
                if (IsGamepadButtonDown(pad, button))
                    return true;
    return false;
}

void ps2xLogoSkipHook(uint8_t *rdram, uint32_t self)
{
    static const bool s_always = []()
    {
        const char *e = std::getenv("PS2X_SKIP_INTRO");
        return e && e[0] == '1';
    }();
    static uint32_t s_self = 0u;
    static bool s_skip = false;
    static bool s_released = false; // a key still held from before (e.g. the one that skipped the studio intro) does not count
    if (self != s_self)
    {
        s_self = self;
        s_skip = false;
        s_released = false;
    }
    if (!s_skip)
    {
        const bool down = LogoSkipInputDown();
        if (!down)
            s_released = true;
        if (s_always || (down && s_released))
        {
            s_skip = true;
            std::fprintf(stderr, "[logos] %s\n", s_always ? "skipped (setting)" : "skipped by a button press");
        }
    }
    if (!s_skip || !rdram)
        return;
    const uint32_t offset = self & 0x01FFFFFFu;
    if (offset + 0x4Cu > PS2_RAM_SIZE)
        return;
    uint8_t *object = rdram + offset;
    uint32_t step = 0u;
    std::memcpy(&step, object + 0x40, sizeof(step));
    if (step == 2u)
    {
        const uint32_t zero = 0u;
        std::memcpy(object + 0x48, &zero, sizeof(zero));
    }
}

// LOCAL PATCH: once a second the window title shows presented FPS, real game frames per second, CPU, RAM and VRAM.
static void UpdateStatsTitle(uint64_t currentTick)
{
    static uint32_t s_presents = 0u;
    static auto s_start = std::chrono::steady_clock::now();
    static uint64_t s_lastGameFrames = 0u;
    static uint64_t s_lastEeWait = 0u, s_lastVif1Idle = 0u;
    ++s_presents;
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - s_start).count();
    if (seconds < 1.0)
        return;
    // LOCAL DEBUG: this runs on the window thread, so any time spent here delays a frame. Log it when it is not tiny
    // (it used to take long enough to cause a 110-170 ms frame gap every second; see sysstats::summary).
    struct SelfTimer
    {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~SelfTimer()
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            if (ms > 4.0)
                std::fprintf(stderr, "[hitch-self] once-a-second stats update took %.1f ms on the window thread\n", ms);
        }
    } selfTimer;
    const uint64_t games = s_newFrames.load(std::memory_order_relaxed);
    // Which renderer is drawing right now, so two windows side by side can be told apart (CPU again after a fallback).
    const char *rendererTag = "CPU renderer";
    if (ps2x::pgs::active())
    {
        const char *kind = std::getenv("PS2X_RENDERER");
        if (kind && std::strcmp(kind, "pcsx2") == 0)
        {
            const char *gpu = std::getenv("PS2X_PCSX2_RENDERER");
            rendererTag = !gpu || std::strcmp(gpu, "d3d11") == 0 ? "PCSX2 GS D3D11"
                          : std::strcmp(gpu, "vulkan") == 0      ? "PCSX2 GS Vulkan"
                                                                 : "PCSX2 GS software";
        }
        else
            rendererTag = "paraLLEl-GS Vulkan";
    }
    // A scripted test run (PS2X_PAD_SCRIPT) presses the buttons itself and ignores the real controller: say so in the title.
    static const bool s_scriptedPad = std::getenv("PS2X_PAD_SCRIPT") != nullptr;
    // LOCAL PATCH: the slowest frame of this second, the number that shows a hitch (an average fps hides it).
    s_lastSecondWorstMs = s_perf.gaps.empty() ? 0.0f : *std::max_element(s_perf.gaps.begin(), s_perf.gaps.end());
    s_lastSecondGameFps = static_cast<double>(games - s_lastGameFrames) / seconds;
    char title[320];
    // The title is short and plain; the statistics are the overlay (the "Debug overlay" switch in the Mod Menu).
    std::string stats;
    {
        std::lock_guard<std::mutex> lock(g_ps2StatsTitleMutex);
        stats = g_ps2StatsTitle;
    }
    if (stats.empty())
        stats = "FPS " + std::to_string(static_cast<int>(s_lastSecondGameFps + 0.5));
    std::snprintf(title, sizeof(title), ".hack//INFECTION (PS2 Recomp) [%s]%s | %s", rendererTag,
                  s_scriptedPad ? " [SCRIPTED PAD - your controller is ignored]" : "", stats.c_str());
    SetWindowTitle(title);
    PerfWriteRow(seconds, currentTick, s_presents / seconds, static_cast<double>(games - s_lastGameFrames) / seconds, rendererTag);
    if (std::getenv("PS2X_STATS_LOG"))
    {
        std::fprintf(stderr, "[stats] stage=%d %s\n", g_ps2StageDetected.load(std::memory_order_relaxed) ? 1 : 0, title);
        // Where the second went: how long the game's CPU waited for the VIF1 thread, and how long that thread sat idle.
        const uint64_t eeWait = g_ps2Vif1EeWaitNs.load(std::memory_order_relaxed);
        const uint64_t vifIdle = g_ps2Vif1IdleNs.load(std::memory_order_relaxed);
        std::fprintf(stderr, "[wait] ee_waits_for_vif1=%.0f ms/s  vif1_idle=%.0f ms/s\n",
                     (eeWait - s_lastEeWait) / 1e6 / seconds, (vifIdle - s_lastVif1Idle) / 1e6 / seconds);
        s_lastEeWait = eeWait;
        s_lastVif1Idle = vifIdle;
        {
            // Time the game's CPU thread spent running the IOP emulator inline (see advanceIopEeCycles).
            extern std::atomic<uint64_t> g_ps2GsSnapshots;
            extern std::atomic<uint64_t> g_ps2GsNewFrames;
            static uint64_t s_lastSnaps = 0u, s_lastNew = 0u;
            const uint64_t snaps = g_ps2GsSnapshots.load(std::memory_order_relaxed);
            const uint64_t newFrames = g_ps2GsNewFrames.load(std::memory_order_relaxed);
            std::fprintf(stderr, "[gsframes] snapshots=%.0f/s new_game_frames=%.0f/s\n", (snaps - s_lastSnaps) / seconds,
                         (newFrames - s_lastNew) / seconds);
            s_lastSnaps = snaps;
            s_lastNew = newFrames;
            extern std::atomic<uint64_t> g_ps2IopNs;
            extern std::atomic<uint64_t> g_ps2IopCalls;
            static uint64_t s_lastIopNs = 0u, s_lastIopCalls = 0u;
            const uint64_t iopNs = g_ps2IopNs.load(std::memory_order_relaxed);
            const uint64_t iopCalls = g_ps2IopCalls.load(std::memory_order_relaxed);
            std::fprintf(stderr, "[wait] iop_inline=%.0f ms/s in %.0f calls/s\n", (iopNs - s_lastIopNs) / 1e6 / seconds,
                         (iopCalls - s_lastIopCalls) / seconds);
            s_lastIopNs = iopNs;
            s_lastIopCalls = iopCalls;
        }
        // The call sites those waits come from, worst first.
        auto callers = ps2x_takeVif1WaitCallers();
        std::sort(callers.begin(), callers.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        for (size_t i = 0; i < callers.size() && i < 4u; ++i)
            std::fprintf(stderr, "[wait]   %5.0f ms/s  syncVif1 <- %s\n", callers[i].second / 1e6 / seconds,
                         ps2x::sysstats::symbolName(callers[i].first).c_str());
    }
    s_presents = 0u;
    s_lastGameFrames = games;
    s_start = now;
}

// LOCAL PATCH: F9 saves the presented frame to captures/f9_t<tick>.png (next to the game) and arms the GS draw trace for
// the next 3 VSyncs; the trace goes to stderr, so launch with stderr redirected (see "Play Shinobi.bat").
static void CaptureOnHotkey(uint64_t currentTick, const uint8_t *rgba, uint32_t width, uint32_t height, uint32_t strideBytes)
{
#if !defined(__ANDROID__)
    // A gamepad can do the same: View/Select + right stick click (R3), in case F9 is taken by a recording overlay.
    bool padCombo = false;
    {
        static bool s_prev = false;
        bool now = false;
        for (int i = 0; i < 4; ++i)
            if (IsGamepadAvailable(i) && IsGamepadButtonDown(i, GAMEPAD_BUTTON_MIDDLE_LEFT) && IsGamepadButtonDown(i, GAMEPAD_BUTTON_RIGHT_THUMB))
                now = true;
        padCombo = now && !s_prev;
        s_prev = now;
    }
    // LOCAL DEBUG: PS2X_F9_AT_TICK=<vsync tick> presses F9 once at that tick (headless captures).
    static const long long s_f9At = []() { const char *e = std::getenv("PS2X_F9_AT_TICK"); return e ? std::atoll(e) : -1ll; }();
    static bool s_f9AtDone = false;
    const bool autoF9 = s_f9At >= 0 && !s_f9AtDone && static_cast<long long>(currentTick) >= s_f9At;
    if (autoF9)
        s_f9AtDone = true;
    if ((!IsKeyPressed(KEY_F9) && !padCombo && !autoF9) || width == 0u || height == 0u)
        return;
    std::error_code ec;
    std::filesystem::create_directories("captures", ec);
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y)
        std::memcpy(pixels.data() + static_cast<size_t>(y) * width * 4u, rgba + static_cast<size_t>(y) * strideBytes,
                    static_cast<size_t>(width) * 4u);
    for (size_t i = 3; i < pixels.size(); i += 4u)
        pixels[i] = 0xFFu;
    Image frame{};
    frame.data = pixels.data();
    frame.width = static_cast<int>(width);
    frame.height = static_cast<int>(height);
    frame.mipmaps = 1;
    frame.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    const std::string name = "captures/f9_t" + std::to_string(currentTick) + ".png";
    ExportImage(frame, name.c_str());
    g_ps2CaptureTraceTick.store(static_cast<long long>(currentTick) + 1, std::memory_order_relaxed);
    std::fprintf(stderr, "[F9] capture at tick %llu -> %s (GS draw trace for the next 3 ticks follows)\n",
                 static_cast<unsigned long long>(currentTick), name.c_str());
#else
    (void)currentTick; (void)rgba; (void)width; (void)height; (void)strideBytes;
#endif
}

// LOCAL PATCH: F8 (or both thumbsticks clicked together) marks "something is wrong right now" (a hitch, doubled sound...):
// a [MARK n] line in the log with the time in the perf CSV, the position in captures/audio_played.raw and the last
// second's frame numbers, plus a screenshot captures/mark_<n>_t<s>.png, encoded on a background thread so marking does
// not itself cause a hitch. (F12 is raylib's own screenshot key, which encodes on this thread.)
// A mark waiting for its screenshot (taken from the next picture shown); empty when none.
static std::string s_pendingMarkShot;

// Called once per window frame (after EndDrawing). The check used to sit in DumpPresentedFrame, which only runs when a new
// picture arrives from the GS thread: a key press is reported for a single frame, so most presses were lost. It also only
// looked at gamepad 0 while the game's controller can be another slot (the user's DualSense is gamepad 1).
static void PollMarkHotkey(uint64_t currentTick)
{
#if !defined(__ANDROID__)
    static bool s_padWasDown = false;
    bool padDown = false;
    // LOCAL PATCH: the controller shortcut (L3 + R3 together) is gone; F8 on the keyboard still marks a problem in the log.
    (void)padDown;
    const bool padPressed = padDown && !s_padWasDown;
    s_padWasDown = padDown;
    if (IsKeyPressed(KEY_F6))
    {
        extern std::atomic<int> g_ps2PerfTestMode;
        const int mode = (g_ps2PerfTestMode.load(std::memory_order_relaxed) + 1) & 3;
        g_ps2PerfTestMode.store(mode, std::memory_order_relaxed);
        std::fprintf(stderr, "[perf-mode] %d: VU1 %s, GS %s\n", mode, (mode & 1) ? "inline" : "workers", (mode & 2) ? "inline" : "bands");
    }
    if (!IsKeyPressed(KEY_F8) && !padPressed)
        return;
    extern std::atomic<uint64_t> g_ps2AudioPlayedFrames;
    static int s_marks = 0;
    const int mark = ++s_marks;
    const double t = RunSeconds();
    char name[128];
    std::snprintf(name, sizeof(name), "captures/mark_%02d_t%.0fs.png", mark, t);
    std::fprintf(stderr,
                 "[MARK %d] t=%.1f s (perf csv time_s) audio=%.2f s (audio_played.raw) tick=%llu stage=%d | last second: game fps %.0f, "
                 "slowest frame %.0f ms | screenshot %s | by %s\n",
                 mark, t, g_ps2AudioPlayedFrames.load(std::memory_order_relaxed) / 48000.0,
                 static_cast<unsigned long long>(currentTick), g_ps2StageDetected.load(std::memory_order_relaxed) ? 1 : 0,
                 s_lastSecondGameFps, s_lastSecondWorstMs, name, padPressed ? "controller L3+R3" : "F8");
    s_pendingMarkShot = name;
#else
    (void)currentTick;
#endif
}

static void MarkOnHotkey(uint64_t currentTick, const uint8_t *rgba, uint32_t width, uint32_t height, uint32_t strideBytes)
{
#if !defined(__ANDROID__)
    (void)currentTick;
    if (s_pendingMarkShot.empty())
        return;
    const std::string name = std::move(s_pendingMarkShot);
    s_pendingMarkShot.clear();
    if (width == 0u || height == 0u || !rgba)
        return;
    std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4u);
    for (uint32_t y = 0; y < height; ++y)
        std::memcpy(pixels.data() + static_cast<size_t>(y) * width * 4u, rgba + static_cast<size_t>(y) * strideBytes,
                    static_cast<size_t>(width) * 4u);
    std::thread(
        [pixels = std::move(pixels), width, height, file = std::string(name)]() mutable
        {
            for (size_t i = 3; i < pixels.size(); i += 4u)
                pixels[i] = 0xFFu;
            std::error_code ec;
            std::filesystem::create_directories("captures", ec);
            Image frame{};
            frame.data = pixels.data();
            frame.width = static_cast<int>(width);
            frame.height = static_cast<int>(height);
            frame.mipmaps = 1;
            frame.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            ExportImage(frame, file.c_str());
        })
        .detach();
#else
    (void)currentTick; (void)rgba; (void)width; (void)height; (void)strideBytes;
#endif
}

static void DumpPresentedFrame(uint64_t currentTick, const uint8_t *rgba, uint32_t width, uint32_t height,
                               uint32_t strideBytes, uint32_t displayFbp)
{
    // Count a frame as new when its picture differs from the previous one (cheap sampled hash, always on).
    if (width >= 8u && height >= 8u)
    {
        static uint64_t s_lastHash = 0u;
        uint64_t h = 1469598103934665603ull;
        for (uint32_t y = 0; y < height; y += 7u)
            for (uint32_t x = 0; x < width; x += 7u)
            {
                const uint8_t *p = rgba + y * strideBytes + x * 4u;
                h = (h ^ (p[0] | (p[1] << 8) | (p[2] << 16))) * 1099511628211ull;
            }
        if (h != s_lastHash)
            s_newFrames.fetch_add(1u, std::memory_order_relaxed);
        PerfNoteFrame(h != s_lastHash, currentTick);
        s_lastHash = h;
    }
    ps2x::sysstats::noteFrameShown();
    UpdateStatsTitle(currentTick);
    CaptureOnHotkey(currentTick, rgba, width, height, strideBytes);
    MarkOnHotkey(currentTick, rgba, width, height, strideBytes);
    // LOCAL PATCH: PS2X_FRAME_LOG=1 prints one line per presented frame: vsync tick, ms since the previous frame, mean
    // brightness of the HUD ring, the kunai stack and the player area, and a hash of the whole picture (a repeated frame has
    // the same hash). Flicker and frame-pacing problems show up in these numbers without saving any images.
    static const bool s_frameLog = std::getenv("PS2X_FRAME_LOG") != nullptr;
    if (s_frameLog && width >= 64 && height >= 64 && g_ps2StageDetected.load(std::memory_order_relaxed))
    {
        static auto s_prev = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        auto region = [&](double x0, double y0, double x1, double y1) -> double
        {
            uint64_t sum = 0u, count = 0u;
            for (uint32_t y = static_cast<uint32_t>(y0 * height); y < static_cast<uint32_t>(y1 * height); y += 3u)
                for (uint32_t x = static_cast<uint32_t>(x0 * width); x < static_cast<uint32_t>(x1 * width); x += 3u)
                {
                    const uint8_t *p = rgba + y * strideBytes + x * 4u;
                    sum += p[0] + p[1] + p[2];
                    ++count;
                }
            return count ? static_cast<double>(sum) / (3.0 * count) : 0.0;
        };
        uint64_t hash = 1469598103934665603ull;
        for (uint32_t y = 0; y < height; y += 7u)
            for (uint32_t x = 0; x < width; x += 7u)
            {
                const uint8_t *p = rgba + y * strideBytes + x * 4u;
                hash = (hash ^ (p[0] | (p[1] << 8) | (p[2] << 16))) * 1099511628211ull;
            }
        std::fprintf(stderr, "[fl] %llu %.1f %.1f %.1f %.1f %llx\n", static_cast<unsigned long long>(currentTick),
                     std::chrono::duration<double, std::milli>(now - s_prev).count(), region(0.03, 0.70, 0.20, 0.97),
                     region(0.88, 0.55, 0.99, 0.90), region(0.38, 0.40, 0.62, 0.90), static_cast<unsigned long long>(hash));
        s_prev = now;
    }
    static const char *s_frameDumpDir = std::getenv("PS2X_FRAME_DUMP_DIR");
    static uint64_t s_lastFrameDumpTick = 0u;
    static uint32_t s_frameDumpIndex = 0u;
    static const uint64_t s_frameDumpInterval = []() -> uint64_t
    {
        const char *value = std::getenv("PS2X_FRAME_DUMP_INTERVAL");
        return value ? std::max<uint64_t>(1u, std::strtoull(value, nullptr, 10)) : 120u;
    }();
    static const uint64_t s_frameDumpFromTick = []() -> uint64_t
    {
        const char *value = std::getenv("PS2X_FRAME_DUMP_FROM");
        return value ? std::strtoull(value, nullptr, 10) : 0u;
    }();
    // LOCAL PATCH: PS2X_FRAME_DUMP_STAGE=1 starts dumping only once a stage is running (VU1 load detector);
    // PS2X_FRAME_DUMP_MAX=<n> stops after n frames.
    static const bool s_dumpOnlyInStage = std::getenv("PS2X_FRAME_DUMP_STAGE") != nullptr;
    static const uint32_t s_dumpMax = []() -> uint32_t
    {
        const char *value = std::getenv("PS2X_FRAME_DUMP_MAX");
        return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0xFFFFFFFFu;
    }();
    // PS2X_FRAME_DUMP_DELAY=<ticks>: with STAGE, wait this many presented frames after the stage is detected.
    static const uint64_t s_stageDelay = []() -> uint64_t
    {
        const char *value = std::getenv("PS2X_FRAME_DUMP_DELAY");
        return value ? std::strtoull(value, nullptr, 10) : 0u;
    }();
    static uint64_t s_stageSeenTick = 0u;
    if (s_dumpOnlyInStage && g_ps2StageDetected.load(std::memory_order_relaxed) && s_stageSeenTick == 0u)
        s_stageSeenTick = currentTick ? currentTick : 1u;
    if (!s_frameDumpDir || !*s_frameDumpDir || currentTick < s_frameDumpFromTick ||
        currentTick < s_lastFrameDumpTick + s_frameDumpInterval || s_frameDumpIndex >= s_dumpMax ||
        (s_dumpOnlyInStage && (s_stageSeenTick == 0u || currentTick < s_stageSeenTick + s_stageDelay)))
        return;
    s_lastFrameDumpTick = currentTick;
    const uint32_t dumpWidth = std::max<uint32_t>(1u, width);
    const uint32_t dumpHeight = std::max<uint32_t>(1u, height);
    std::vector<uint8_t> pixels(static_cast<size_t>(dumpWidth) * dumpHeight * 4u);
    for (uint32_t y = 0; y < dumpHeight; ++y)
    {
        std::memcpy(pixels.data() + static_cast<size_t>(y) * dumpWidth * 4u,
                    rgba + static_cast<size_t>(y) * strideBytes,
                    static_cast<size_t>(dumpWidth) * 4u);
    }
    const std::string name = std::string(s_frameDumpDir) + "/frame_" + std::to_string(s_frameDumpIndex++) + "_t" +
                             std::to_string(currentTick) + "_g" + std::to_string(ps2x::settings::gameFrames()) + "_fbp" + std::to_string(displayFbp);
    // LOCAL PATCH: PS2X_FRAME_DUMP_RAW=1 writes an uncompressed PPM (a couple of ms) so dumping every presented frame
    // does not slow the game and the frames really are consecutive.
    static const bool s_dumpRaw = std::getenv("PS2X_FRAME_DUMP_RAW") != nullptr;
    if (s_dumpRaw)
    {
        if (FILE *out = std::fopen((name + ".ppm").c_str(), "wb"))
        {
            std::fprintf(out, "P6\n%u %u\n255\n", dumpWidth, dumpHeight);
            std::vector<uint8_t> rgb(static_cast<size_t>(dumpWidth) * dumpHeight * 3u);
            for (size_t i = 0, o = 0; i < pixels.size(); i += 4u, o += 3u)
            {
                rgb[o] = pixels[i];
                rgb[o + 1] = pixels[i + 1];
                rgb[o + 2] = pixels[i + 2];
            }
            std::fwrite(rgb.data(), 1u, rgb.size(), out);
            std::fclose(out);
        }
        return;
    }
#if defined(__ANDROID__)
    // raylib on Android prefixes every file it writes with the app's internal data folder, so
    // write a PPM here instead of going through ExportImage.
    if (FILE *out = std::fopen((name + ".ppm").c_str(), "wb"))
    {
        std::fprintf(out, "P6\n%u %u\n255\n", dumpWidth, dumpHeight);
        for (size_t i = 0; i < pixels.size(); i += 4u)
            std::fwrite(&pixels[i], 1u, 3u, out);
        std::fclose(out);
    }
#else
    for (size_t i = 3; i < pixels.size(); i += 4u)
    {
        pixels[i] = 0xFFu; // PS2 alpha is 0..0x80; make the dump opaque
    }
    Image frame{};
    frame.data = pixels.data();
    frame.width = static_cast<int>(dumpWidth);
    frame.height = static_cast<int>(dumpHeight);
    frame.mipmaps = 1;
    frame.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    ExportImage(frame, (name + ".png").c_str());
#endif
}

// The Vulkan renderer's newest scanout, in a texture resized to it: 2x and 4x internal
// resolution scan out larger frames than the 640x512 one the software renderer fills.
// LOCAL PATCH: PS2X_FPS_TARGET (settings [video] fps_target): 30, 50, 60 (default) or "unlocked" (returned as 0).
static uint32_t FpsTargetSetting()
{
    static const uint32_t s_target = []() -> uint32_t
    {
        const char *value = std::getenv("PS2X_FPS_TARGET");
        if (!value || !*value)
            return 60u;
        if (std::strcmp(value, "unlocked") == 0)
            return 0u;
        const int n = std::atoi(value);
        return (n == 30 || n == 50) ? static_cast<uint32_t>(n) : 60u;
    }();
    return s_target;
}

std::atomic<int> g_ps2ExitCode{0}; // LOCAL PATCH: what main() ends with; 2 = the game stopped because of an error

// LOCAL PATCH: the light source for the sun rays (settings video.postfx_sunrays), found once per picture here instead of
// by every pixel of the window shader (that was 48 texture reads per pixel, a large part of the effects' cost at 1080p and
// above): the centroid of the very bright parts of an 8 x 6 grid of 4 x 4-pixel averages. x, y in picture coordinates
// (0..1), z = strength (0: no light, no rays).
static float g_postfxLight[3] = {0.0f, 0.0f, 0.0f};
static void FindPostfxLight(const uint8_t *pixels, uint32_t width, uint32_t height, size_t rowBytes)
{
    if (!pixels || width < 16u || height < 16u)
        return;
    float ax = 0.0f, ay = 0.0f, total = 0.0f;
    for (uint32_t gy = 0; gy < 6u; ++gy)
        for (uint32_t gx = 0; gx < 8u; ++gx)
        {
            const float fx = (gx + 0.5f) / 8.0f, fy = (gy + 0.5f) / 6.0f;
            const uint32_t cx = std::min<uint32_t>(static_cast<uint32_t>(fx * width), width - 3u);
            const uint32_t cy = std::min<uint32_t>(static_cast<uint32_t>(fy * height), height - 3u);
            float l = 0.0f;
            for (uint32_t y = cy - 1u; y < cy + 3u; ++y)
            {
                const uint8_t *row = pixels + y * rowBytes + (cx - 1u) * 4u;
                for (uint32_t x = 0; x < 4u; ++x)
                    l += 0.299f * row[x * 4u] + 0.587f * row[x * 4u + 1u] + 0.114f * row[x * 4u + 2u];
            }
            const float w = std::max(l / (16.0f * 255.0f) - 0.82f, 0.0f);
            ax += fx * w;
            ay += fy * w;
            total += w;
        }
    // Eased a little from picture to picture, so the rays do not jump when a bright spot appears or goes.
    const float x = total > 0.02f ? ax / total : g_postfxLight[0];
    const float y = total > 0.02f ? ay / total : g_postfxLight[1];
    const float z = total > 0.02f ? std::min(total * 2.0f, 1.0f) : 0.0f;
    const float k = g_postfxLight[2] > 0.0f ? 0.35f : 1.0f;
    g_postfxLight[0] += (x - g_postfxLight[0]) * k;
    g_postfxLight[1] += (y - g_postfxLight[1]) * k;
    g_postfxLight[2] += (z - g_postfxLight[2]) * 0.35f;
}

// LOCAL PATCH: where the window thread's time goes, as the player sees it: [window-split] every 10 s. "pictures" are new
// game pictures that reached the window; their gaps are what looks smooth or not (the game's own frame rate can be 60
// while the window shows 3).
struct WindowSplit
{
    using clock = std::chrono::steady_clock;
    struct Part
    {
        double sum = 0.0, worst = 0.0;
        double since = 0.0; // the worst one since the last picture (PS2X_GAP_LOG)
        void add(double ms) { sum += ms; worst = std::max(worst, ms); since = std::max(since, ms); }
    } take, upload, draw, swap, age; // age: from the picture's VSync to the window taking it
    uint32_t loops = 0;
    uint64_t pictures = 0; // ever
    bool photo = false;    // PS2X_LIVE saved the window since the last picture
    std::vector<float> gaps;
    clock::time_point lastPicture{}, start = clock::now();
    static double ms(clock::time_point a, clock::time_point b) { return std::chrono::duration<double, std::milli>(b - a).count(); }
    void picture()
    {
        ++pictures;
        const auto now = clock::now();
        if (lastPicture != clock::time_point{})
            gaps.push_back(static_cast<float>(ms(lastPicture, now)));
        // LOCAL DEBUG: PS2X_GAP_LOG=1: one line per gap the player can see (over 25 ms); gs_pgs.cpp logs its own late work
        // on the same clock.
        static const bool s_gapLog = std::getenv("PS2X_GAP_LOG") != nullptr;
        if (s_gapLog && lastPicture != clock::time_point{} && ms(lastPicture, now) > 25.0)
            std::fprintf(stderr, "[gap-win] at %.0f: %.1f ms without a picture | worst take %.1f upload %.1f draw %.1f swap %.1f%s\n",
                         std::chrono::duration<double, std::milli>(now.time_since_epoch()).count(), ms(lastPicture, now), take.since,
                         upload.since, draw.since, swap.since, photo ? " | PHOTO" : "");
        take.since = upload.since = draw.since = swap.since = 0.0;
        photo = false;
        lastPicture = now;
    }
    void loop()
    {
        ++loops;
        const double seconds = ms(start, clock::now()) / 1000.0;
        if (seconds < 10.0)
            return;
        std::sort(gaps.begin(), gaps.end());
        const auto at = [this](double q) { return gaps.empty() ? 0.0f : gaps[std::min(gaps.size() - 1, size_t(q * gaps.size()))]; };
        const auto over = std::count_if(gaps.begin(), gaps.end(), [](float g) { return g > 25.0f; });
        std::fprintf(stderr, "[window-split] %.1f pictures/s (gap ms p50 %.1f p95 %.1f p99 %.1f max %.1f, %d over 25) | %.1f loops/s | "
                             "ms avg/max: take %.2f/%.1f upload %.2f/%.1f draw %.2f/%.1f swap %.2f/%.1f | picture age %.1f/%.1f\n",
                     gaps.size() / seconds, at(0.5), at(0.95), at(0.99), gaps.empty() ? 0.0f : gaps.back(), int(over), loops / seconds,
                     take.sum / loops, take.worst, upload.sum / loops, upload.worst, draw.sum / loops, draw.worst, swap.sum / loops, swap.worst,
                     gaps.empty() ? 0.0 : age.sum / gaps.size(), age.worst);
        const auto keep = lastPicture;
        const uint64_t keepPictures = pictures;
        *this = WindowSplit{};
        lastPicture = keep;
        pictures = keepPictures;
    }
};
static WindowSplit s_windowSplit;

// LOCAL PATCH (perf, frame pacing): paraLLEl-GS hands each picture over the moment it is drawn, so in scenes where a heavy
// picture follows a light one the gaps went 12, 21, 12, 21 ms: 60 pictures a second that do not look smooth. An early
// picture now waits for its beat (16.7 ms after the last one, at most 9 ms); a late one is shown at once and sets the
// beat. The beat moves 0.15 ms earlier each time, so the wait shrinks to what the scene needs.
static bool PictureIsDue()
{
    using clock = WindowSplit::clock;
    constexpr double kBeat = 1000.0 / 60.0 - 0.15, kLongestWait = 9.0;
    static clock::time_point s_due{}, s_seen{};
    if (!ps2x::pgs::frameWaiting())
    {
        s_seen = {};
        return false;
    }
    auto now = clock::now();
    if (s_seen == clock::time_point{})
        s_seen = now;
    const double left = std::min(WindowSplit::ms(now, s_due), kLongestWait - WindowSplit::ms(s_seen, now));
    if (left > 1.8)
        return false; // the window loop sleeps 1 ms and asks again
    const auto until = now + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double, std::milli>(left));
    while ((now = clock::now()) < until)
        std::this_thread::yield();
    s_due = now + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double, std::milli>(kBeat));
    s_seen = {};
    return true;
}

static void UploadVulkanFrame(Texture2D &tex, uint64_t currentTick, uint32_t &outWidth, uint32_t &outHeight)
{
    static std::vector<uint8_t> s_frame;
    static uint32_t s_width = 0u;
    static uint32_t s_height = 0u;
    static std::vector<uint8_t> s_woven;
    static FieldWeaver s_weaver;
    uint32_t width = 0u;
    uint32_t height = 0u;
    bool field = false;
    // LOCAL PATCH: settings [video] fps_target (PS2X_FPS_TARGET): 30 takes a new picture on every second vblank (an even
    // 33 ms rhythm instead of a mix of 16 and 33 ms gaps), 50 on 5 of every 6 (the game still runs at its real 60 Hz
    // speed), 60 and unlocked on every vblank (unlocked also turns the vsync wait off, see the window loop).
    static const uint32_t s_target = FpsTargetSetting();
    static uint64_t s_lastNewTick = 0u;
    const bool capped = s_target == 30u || s_target == 50u;
    bool mayTakeNew = !capped || s_lastNewTick == 0u ||
                      (currentTick * s_target) / 60u > (s_lastNewTick * s_target) / 60u;
    // LOCAL PATCH (perf, frame pacing): at 60, one new picture per emulated vblank, so pictures reach the screen on an even
    // 16.7 ms beat even when the GS thread finishes two close together (the queue in gs_pcsx2.cpp holds the second). If
    // pictures pile up (2+ waiting) one more is taken at once to catch up, so the delay never grows past a frame.
    // PS2X_FRAME_PACING=0 = show each picture as soon as it is ready.
    static const bool s_pace = []() { const char *e = std::getenv("PS2X_FRAME_PACING"); return !(e && e[0] == '0'); }();
    // With vsync on the screen itself keeps the beat, and the wait could miss a refresh.
    if (s_pace && s_target == 60u && !ps2x::pgs::queuedPictures() && !IsWindowState(FLAG_VSYNC_HINT))
        mayTakeNew = PictureIsDue();
    else if (s_pace && s_target == 60u && s_lastNewTick != 0u && currentTick == s_lastNewTick)
    {
        uint64_t produced = 0u, dropped = 0u, waiting = 0u;
        ps2x::pgs::frameStats(produced, dropped, waiting);
        mayTakeNew = waiting >= 2u;
    }
    const auto takeStart = WindowSplit::clock::now();
    const bool taken = mayTakeNew && ps2x::pgs::takeFrame(s_frame, width, height, field) && width != 0u && height != 0u;
    const auto takeEnd = WindowSplit::clock::now();
    s_windowSplit.take.add(WindowSplit::ms(takeStart, takeEnd));
    if (taken)
    {
        s_lastNewTick = currentTick;
        const uint8_t *pixels = s_frame.data();
        if (field && DeinterlaceEnabled())
        {
            s_woven.resize(static_cast<size_t>(width) * height * 8u);
            s_weaver.weave(s_frame.data(), s_frame.size(), width, height, currentTick, s_woven.data(),
                           static_cast<size_t>(width) * 4u);
            pixels = s_woven.data();
            height *= 2u;
        }
        if (tex.width != static_cast<int>(width) || tex.height != static_cast<int>(height))
        {
            UnloadTexture(tex);
            Image blank = GenImageColor(static_cast<int>(width), static_cast<int>(height), BLANK);
            tex = LoadTextureFromImage(blank);
            UnloadImage(blank);
        }
        UpdateTexture(tex, pixels);
        FindPostfxLight(pixels, width, height, size_t(width) * 4u);
        s_width = width;
        s_height = height;
        DumpPresentedFrame(currentTick, pixels, width, height, width * 4u, 0u);
        s_windowSplit.picture();
        s_windowSplit.age.add(ps2x::pgs::takenFrameAgeMs());
        s_windowSplit.upload.add(WindowSplit::ms(takeEnd, WindowSplit::clock::now()));
    }
    outWidth = s_width != 0u ? s_width : FB_WIDTH;
    outHeight = s_height != 0u ? s_height : DEFAULT_DISPLAY_HEIGHT;
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    if (ps2x::pgs::replaying()) // PS2X_GS_REPLAY: no game behind the pictures
        return UploadVulkanFrame(tex, ps2x::pgs::replayTick(), outWidth, outHeight);
    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    // LOCAL PATCH: PCSX2 renderer while the game flips its display buffer: the VIF1 thread announces each finished frame to
    // the renderer itself, in order behind the frame's draws (GS::processGIFPacket -> latchPresentationOnDisplaySwap), and
    // finished pictures wait in a queue (gs_pcsx2.cpp). The window thread then only takes pictures: it no longer waits for
    // the VIF1 thread every vblank (~9 ms of each 16.7, which made it miss pictures). It still steps in when a flip has
    // waited 2 vblanks unannounced, and for screens that do not flip. PS2X_PCSX2_PRESENT_SYNC=1 = the old way every vblank.
    static const bool s_pgsPresentSync = std::getenv("PS2X_PCSX2_PRESENT_SYNC") != nullptr;
    static uint64_t s_pendingSince = 0u;
    if (needsLatch && s_hasLatchedInitialFrame && !s_pgsPresentSync && ps2x::pgs::active() &&
        rt->gs().isPresentationSwapDriven(currentTick))
    {
        bool stepIn = false;
        if (rt->gs().displaySwapPending())
        {
            if (s_pendingSince == 0u)
                s_pendingSince = currentTick;
            stepIn = currentTick >= s_pendingSince + 2u;
        }
        else
            s_pendingSince = 0u;
        if (stepIn)
        {
            rt->memory().syncVif1For(0xFFFF0030u);
            rt->gs().latchPresentationOnDisplaySwap();
            s_pendingSince = 0u;
        }
        s_lastPresentationTick = currentTick;
        UploadVulkanFrame(tex, currentTick, outWidth, outHeight);
        return;
    }
    if (needsLatch)
    {
        // LOCAL PATCH: the frame about to be shown must include everything the game already sent down VIF1/VU1.
        // The VIF1+VU1 thread runs behind the game, so without this the last packets of a frame (Shinobi, HUD)
        // were sometimes still queued when the display flip was latched, and that frame flashed without them.
        // Only this window thread waits here, not the game's CPU (the recorder counts it as other_wait_ms). Skipping the wait
        // for the PCSX2 path (tried once) let frames reach the window out of step with the vblanks and the picture flickered,
        // so it stays; PS2X_NO_VIF1_SYNC_ON_PRESENT=1 still removes it for experiments.
        if (!std::getenv("PS2X_NO_VIF1_SYNC_ON_PRESENT"))
            rt->memory().syncVif1For(0xFFFF0030u);
        rt->gs().latchPresentationOnDisplaySwap();
        if (!rt->gs().isPresentationSwapDriven(currentTick))
            rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    if (ps2x::pgs::active())
    {
        UploadVulkanFrame(tex, currentTick, outWidth, outHeight);
        return;
    }
    if (!needsLatch && s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    static FieldWeaver s_weaver;
    const bool weaveFields = DeinterlaceEnabled() && !s_scratch.empty() && width != 0u && height != 0u &&
                             height <= 256u && height * 2u <= static_cast<uint32_t>(FB_HEIGHT) &&
                             width <= static_cast<uint32_t>(FB_WIDTH);

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    uint32_t presentedHeight = height;
    if (weaveFields)
    {
        s_weaver.weave(s_scratch.data(), s_scratch.size(), width, height, currentTick, s_uploadBuffer.data(),
                       static_cast<size_t>(FB_WIDTH) * 4u);
        presentedHeight = height * 2u;
    }
    else if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    FindPostfxLight(s_uploadBuffer.data(), std::min<uint32_t>(width, FB_WIDTH), std::min<uint32_t>(presentedHeight, FB_HEIGHT),
                    size_t(FB_WIDTH) * 4u);
    outWidth = width;
    outHeight = presentedHeight;
    s_lastHeight = presentedHeight;
    s_hasUploadedFrame = true;

    DumpPresentedFrame(currentTick, s_uploadBuffer.data(), std::min<uint32_t>(width, FB_WIDTH),
                       std::min<uint32_t>(presentedHeight, FB_HEIGHT), FB_WIDTH * 4u, displayFbp);
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = kAsyncCallbackStackFloor;
    m_asyncCallbackStackTop = kAsyncCallbackStackTop;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        m_memory.shutdownVif1();
        g_spu2AudioSource.store(nullptr);
#if !defined(PLATFORM_VITA)
        if (IsAudioDeviceReady() && IsAudioStreamValid(g_spu2Stream))
            StopAudioStream(g_spu2Stream);
#endif
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            g_spu2AudioSource.store(nullptr);
            if (IsAudioStreamValid(g_spu2Stream))
                UnloadAudioStream(g_spu2Stream);
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

// LOCAL PATCH: nanoseconds the game's CPU thread spends running the IOP emulator inline, printed once a second in the
// [wait] stats line. (The IOP cannot simply move to its own thread: it calls back into the EE through the host interface.)
std::atomic<uint64_t> g_ps2IopNs{0};
std::atomic<uint64_t> g_ps2IopCalls{0};

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    // LOCAL PATCH: keep the IOP from running ahead of real time. Busy guest loops (the movie player polls constantly)
    // charge EE cycles faster than the wall clock, and the IOP followed: the SPU2 then made ~20% more samples than the
    // speakers play, and the full output ring dropped 10 ms pieces (the crackle in the movies). Cycles over the real-time
    // budget (plus 40 ms of slack) are held back and given to the IOP as soon as the clock catches up, so none are lost.
    // PS2X_IOP_REALTIME=0 turns this off.
    {
        static const bool s_realtime = []() { const char *e = std::getenv("PS2X_IOP_REALTIME"); return !(e && e[0] == '0'); }();
        if (s_realtime)
        {
            static std::chrono::steady_clock::time_point s_start{};
            static uint64_t s_issued = 0u, s_held = 0u, s_budget = 0u;
            static uint32_t s_tick = 0u;
            constexpr uint64_t kClock = 294912000ull;
            constexpr uint64_t kSlack = kClock / 25u; // 40 ms
            if (s_start == std::chrono::steady_clock::time_point{})
                s_start = std::chrono::steady_clock::now();
            // LOCAL PATCH: while the IOP is held back (the game charges cycles faster than real time), reading the clock on
            // every call cost 10%+ of the game thread (RtlQueryPerformanceCounter); one call in 8 is plenty.
            const uint32_t tick = s_tick++;
            if ((tick & 63u) == 0u || ((tick & 7u) == 0u && s_issued + s_held + eeCycles > s_budget))
            {
                const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                                              std::chrono::steady_clock::now() - s_start).count());
                s_budget = us * (kClock / 1000000ull) + kSlack;
                if (s_issued + kClock < s_budget) // far behind (pause, load): do not let a debt of real time build up
                    s_issued = s_budget - kClock;
            }
            uint64_t want = s_held + eeCycles;
            const uint64_t room = s_budget > s_issued ? s_budget - s_issued : 0u;
            const uint64_t give = std::min(want, room);
            s_held = want - give;
            s_issued += give;
            if (give == 0u)
                return;
            eeCycles = give;
        }
    }
    // This is called up to millions of times a second: two clock reads per call cost 100+ ms of every second on the game's
    // CPU thread (the timer measured more than the thing it timed). Time one call in 32 and count it 32 times.
    static thread_local uint32_t s_calls = 0u;
    g_ps2IopCalls.fetch_add(1u, std::memory_order_relaxed);
    if ((++s_calls & 31u) != 0u)
    {
        m_iopSubsystem->runEeCycles(eeCycles);
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    m_iopSubsystem->runEeCycles(eeCycles);
    g_ps2IopNs.fetch_add(32u * static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                         std::chrono::steady_clock::now() - start).count()),
                         std::memory_order_relaxed);
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    return m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    // The GS helpers that call this touch GS state: queued VIF1 transfers come first.
    m_memory.syncVif1For(0xFFFF0031u);
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    // VU1 runs read the D/T enables from FBRST and report D/T stops in VPU-STAT of the EE
    // context; with PS2X_VIF1_THREAD they run on the VIF1 thread, so PS2Memory hands them a
    // copy of FBRST taken when the transfer was queued and applies the stops on the EE thread.
    m_memory.setVu1ContextHooks(
        [this]() -> uint32_t
        {
            R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
            return (cpuContext ? cpuContext : &m_cpuContext)->vu0_fbrst;
        },
        [this](uint32_t stopBits)
        {
            R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
            if (!cpuContext)
                cpuContext = &m_cpuContext;
            cpuContext->vu0_vpu_stat = (cpuContext->vu0_vpu_stat & ~0x0600u) | stopBits;
        });
    m_memory.setVif1IdleHook([this]()
                             {
                                 if (m_eeScheduler)
                                     m_eeScheduler->postEvent(EeEvent{EeEventType::Dmac, 1u, 0u}); });
    // While guest code waits for the VIF1 thread, pull the EE clock to host time as a
    // checkpoint would, so the IOP runs during the wait instead of in one burst after it.
    m_memory.setGsKickHook([this]() { m_gs.kickBackend(); });
    m_memory.setVif1WaitHook([this]()
                             {
                                 if (m_eeScheduler && m_eeScheduler->isExecutingGuest())
                                     m_eeScheduler->syncCyclesToHostTime(); });
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     const uint32_t fbrst = m_memory.vu1RunFbrst();
                                     m_vu1.state().dBitEnabled = (fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled = (fbrst & (1u << 11)) != 0u;
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     m_memory.noteVu1RunStop((m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                                             (m_vu1.state().stoppedByT ? 0x0400u : 0u)); });
    m_memory.setVu1RunQueue(m_vu1.runQueue());
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     const uint32_t fbrst = m_memory.vu1RunFbrst();
                                     m_vu1.state().dBitEnabled = (fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled = (fbrst & (1u << 11)) != 0u;
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     m_memory.noteVu1RunStop((m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                                             (m_vu1.state().stoppedByT ? 0x0400u : 0u)); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }
        // VIF1 transfers (and the VU1 programs they start) run alongside the EE, as on the
        // console; PS2X_VIF1_THREAD=0 processes them on the EE thread instead.
        m_memory.enableVif1ThreadByDefault();

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        // LOCAL PATCH: the window loop runs with monitor vsync instead of raylib's 60 fps software timer, which was out of
        // phase with the game's 60 Hz ticks and delivered frames 8 ms / 25 ms apart. A fast loop notices each new frame
        // within one refresh (about 3 ms on a 359 Hz monitor). PS2X_HOST_FPS60=1 restores the old timer.
        const bool legacyHostTimer = std::getenv("PS2X_HOST_FPS60") != nullptr;
        SetConfigFlags(legacyHostTimer ? FLAG_WINDOW_RESIZABLE : (FLAG_WINDOW_RESIZABLE | FLAG_VSYNC_HINT));
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title);
        // LOCAL PATCH: raylib closes the window when Escape is pressed. Escape is Circle (cancel / back) in the default key
        // bindings, so backing out of a menu quit the whole game. Closing is the window's X, Alt+F4 or the F1 menu's Quit.
        SetExitKey(KEY_NULL);
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
        if (IsAudioDeviceReady() && m_iopSubsystem)
        {
            g_spu2AudioSource.store(m_iopSubsystem.get());
            SetAudioStreamBufferSizeDefault(1024);
            g_spu2Stream = LoadAudioStream(48000, 16, 2);
            SetAudioStreamCallback(g_spu2Stream, spu2AudioCallback);
            PlayAudioStream(g_spu2Stream);
        }
#endif
        SetTargetFPS(legacyHostTimer ? 60 : 480); // 480 only caps the loop if the driver ignores vsync
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        m_asyncCallbackStackFloor = kAsyncCallbackStackFloor;
        m_asyncCallbackStackTop = kAsyncCallbackStackTop;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        g_ps2RecompiledFunctionTable[slot] = func;
        return true;
    }

    if ((address & 3u) != 0u)
    {
        std::cerr << "[function-table] cannot register unaligned guest PC 0x" << std::hex << address
                  << std::dec << std::endl;
        return false;
    }

    // Outside the generated dense table: code loaded at runtime.
    if (func != nullptr)
    {
        m_dynamicFunctions[address] = func;
    }
    else
    {
        m_dynamicFunctions.erase(address);
    }
    return true;
}

void PS2Runtime::setMissingFunctionResolver(MissingFunctionResolver resolver)
{
    m_missingFunctionResolver = std::move(resolver);
}

void PS2Runtime::registerGuestModule(uint32_t base, uint32_t size)
{
    unregisterGuestModule(base);
    m_guestModules.push_back(GuestModuleRange{base, base + size});
}

void PS2Runtime::unregisterGuestModule(uint32_t base)
{
    m_guestModules.erase(std::remove_if(m_guestModules.begin(), m_guestModules.end(),
                                        [base](const GuestModuleRange &module)
                                        { return module.base == base; }),
                         m_guestModules.end());
}

uint32_t PS2Runtime::guestModuleBase(uint32_t address) const
{
    // Loaders may hand a module's tail (relocation tables and the like) back to
    // the heap once it is linked, so a later module can sit inside an earlier
    // module's registered range. The innermost module, the one with the
    // highest base, is the one that owns the address.
    uint32_t best = 0u;
    bool found = false;
    for (const GuestModuleRange &module : m_guestModules)
    {
        if (address >= module.base && address < module.end && (!found || module.base > best))
        {
            best = module.base;
            found = true;
        }
    }
    if (!found)
    {
        std::cerr << "[guest-module] no loaded module contains PC 0x" << std::hex << address << std::dec << std::endl;
    }
    return best;
}

void PS2Runtime::unregisterFunctionRange(uint32_t start, uint32_t end)
{
    for (auto it = m_dynamicFunctions.begin(); it != m_dynamicFunctions.end();)
    {
        if (it->first >= start && it->first < end)
        {
            it = m_dynamicFunctions.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::findFunction(uint32_t address)
{
    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        if (RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot])
        {
            return fn;
        }
    }

    if (!m_dynamicFunctions.empty())
    {
        const auto it = m_dynamicFunctions.find(address);
        if (it != m_dynamicFunctions.end())
        {
            return it->second;
        }
    }

    if (m_missingFunctionResolver && !m_resolvingMissingFunction)
    {
        m_resolvingMissingFunction = true;
        RecompiledFunction fn = m_missingFunctionResolver(*this, address);
        m_resolvingMissingFunction = false;
        if (fn != nullptr)
        {
            m_dynamicFunctions[address] = fn;
            return fn;
        }
        // The resolver may have registered a whole module instead.
        const auto it = m_dynamicFunctions.find(address);
        if (it != m_dynamicFunctions.end())
        {
            return it->second;
        }
    }
    return nullptr;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    // findFunction() may consult the resolver, which registers loaded code.
    return const_cast<PS2Runtime *>(this)->findFunction(address) != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    if (RecompiledFunction fn = findFunction(address))
    {
        return fn;
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        return false;
    }

    if (!isCall)
    {
        if (!hasFunction(targetPc))
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        return false;
    }

    // LOCAL PATCH: one lookup per call (hasFunction() and lookupFunction() each searched the table: 3% of the game
    // thread in .hack).
    RecompiledFunction targetFn = findFunction(targetPc);
    if (!targetFn)
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();

        if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
        {
            ctx->pc = fallthroughPc;
            return true;
        }

        if (policy == MissingFunctionPolicy::ContinueToTarget)
        {
            ctx->pc = targetPc;
            // if you need the app to keep open to open debug pannel change this to false
            return false;
        }

        return false;
    }

    pushDispatchPc(targetPc);
    const uint32_t entryPc = ctx->pc;
    targetFn(rdram, ctx, this);

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

// LOCAL DEBUG: PS2X_VU0_NATIVE_SELFTEST=<runs> runs the game's bounding-box micro programs (read from the ELF image in
// RDRAM at 0x1de7a0) with random boxes, matrices and planes, natively and in a VU0 interpreter, and reports differences.
namespace
{
    void vu0NativeSelfTest(PS2Runtime &runtime)
    {
        constexpr uint32_t kMicrocodeAddress = 0x1de7a0u;
        const long long runs = std::max(1ll, std::atoll(std::getenv("PS2X_VU0_NATIVE_SELFTEST")));
        std::vector<uint8_t> code(PS2_VU0_CODE_SIZE, 0u);
        std::memcpy(code.data(), runtime.memory().getRDRAM() + kMicrocodeAddress, 0x400u);
        std::vector<uint8_t> nativeData(PS2_VU0_DATA_SIZE), interpData(PS2_VU0_DATA_SIZE);
        VU1Interpreter vu(VU1Interpreter::Unit::VU0);
        uint64_t seed = 0x9E3779B97F4A7C15ull;
        const auto rnd = [&seed]()
        {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            return seed;
        };
        const auto value = [&rnd](float scale)
        {
            const uint64_t r = rnd();
            if ((r & 15u) == 0u)
                return 0.0f; // zero lanes exercise the Z flags
            if ((r & 15u) == 1u)
                return -0.0f;
            return (static_cast<float>((r >> 8) & 0xFFFFFFu) / 16777216.0f * 2.0f - 1.0f) * scale;
        };
        uint64_t ran = 0, declined = 0, mismatched = 0, results[3] = {};
        const uint64_t mismatchesBefore = ps2x::vu0n::g_mismatches.load();
        for (long long n = 0; n < runs; ++n)
        {
            auto base = std::make_unique<R5900Context>();
            std::memset(base.get(), 0, sizeof(R5900Context));
            const float pos = (rnd() & 1u) ? 1000.0f : 10.0f;
            for (int r = 1; r < 32; ++r)
                base->vu0_vf[r] = _mm_set_ps(value(pos), value(pos), value(pos), value(pos));
            for (int r = 1; r <= 3; ++r)
                base->vu0_vf[r] = _mm_set_ps(value(1.0f), value(2.0f), value(2.0f), value(2.0f));
            base->vu0_vf[4] = _mm_set_ps(value(pos), value(pos), value(pos), value(pos));
            const uint64_t tiny = rnd() & 7u; // lanes as small as the game's shadow matrix has: products underflow
            if (tiny < 3u)
                for (int r = 1; r <= (tiny == 2u ? 4 : 3); ++r)
                    base->vu0_vf[r] = _mm_mul_ps(base->vu0_vf[r], _mm_set_ps(1e-36f, tiny ? 1e-37f : 1.0f, 1.0f, tiny ? 2e-38f : 1.0f));
            for (int r = 13; r <= 16; ++r)
                base->vu0_vf[r] = _mm_set_ps(value(pos), value(2.0f), value(2.0f), value(2.0f));
            if (rnd() & 1u)
            {
                // A view volume: inner planes -a..a, -b..b on x/y and near..far on w, outer ones wider.
                const float a = 0.5f + std::fabs(value(2.0f)), b = 0.5f + std::fabs(value(2.0f));
                const float nearW = std::fabs(value(5.0f)), farW = nearW + 1.0f + std::fabs(value(pos));
                base->vu0_vf[13] = _mm_set_ps(nearW, 0.0f, -b, -a);
                base->vu0_vf[14] = _mm_set_ps(farW, 0.0f, b, a);
                base->vu0_vf[15] = _mm_set_ps(nearW * 0.5f, 0.0f, -2.0f * b, -2.0f * a);
                base->vu0_vf[16] = _mm_set_ps(farW * 2.0f, 0.0f, 2.0f * b, 2.0f * a);
                base->vu0_vf[1] = _mm_set_ps(0.0f, value(1.0f), value(1.0f), value(1.0f));
                base->vu0_vf[2] = _mm_set_ps(0.0f, value(1.0f), value(1.0f), value(1.0f));
                base->vu0_vf[3] = _mm_set_ps(1.0f, value(1.0f), value(1.0f), value(1.0f));
                base->vu0_vf[4] = _mm_set_ps(std::fabs(value(pos)), value(pos * 0.2f), value(pos * 0.2f), value(pos * 0.2f));
                const float c = pos * 0.05f;
                const __m128 lo = _mm_set_ps(1.0f, value(pos * 0.2f), value(pos * 0.2f), value(pos * 0.2f));
                const __m128 size = _mm_set_ps(0.0f, std::fabs(value(c)), std::fabs(value(c)), std::fabs(value(c)));
                base->vu0_vf[18] = lo;
                base->vu0_vf[19] = _mm_add_ps(lo, size);
                base->vu0_vf[20] = _mm_sub_ps(lo, size);
                base->vu0_vf[21] = lo;
            }
            base->vu0_acc = _mm_set_ps(value(pos), value(pos), value(pos), value(pos));
            base->vu0_status = static_cast<uint16_t>(rnd() & 0xFFFu);
            base->vu0_mac_flags = static_cast<uint32_t>(rnd() & 0xFFu);
            base->vu0_q = 1.0f;
            base->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
            for (int i = 1; i < 16; ++i)
                base->vi[i] = static_cast<uint16_t>(rnd());
            for (uint32_t i = 0; i < PS2_VU0_DATA_SIZE; i += 4u)
            {
                const float f = value(pos);
                std::memcpy(&interpData[i], &f, 4);
            }
            nativeData = interpData;
            const uint32_t startPC = (rnd() & 1u) ? 0x0f8u : 0x000u;

            R5900Context nativeCtx = *base;
            R5900Context interpCtx = *base;
            if (!ps2x::vu0n::run(&nativeCtx, code.data(), nativeData.data(), startPC))
            {
                ++declined;
                continue;
            }
            vu.reset();
            copyVu0ContextToState(&interpCtx, vu.state());
            vu.execute(code.data(), PS2_VU0_CODE_SIZE, interpData.data(), PS2_VU0_DATA_SIZE, runtime.gs(),
                       &runtime.memory(), startPC, 0u, interpCtx.vu0_itop, 4096);
            copyVu0StateToContext(vu.state(), &interpCtx);
            ++ran;
            ++results[interpCtx.vi[1] < 3u ? interpCtx.vi[1] : 0u];
            if (!ps2x::vu0n::compare(nativeCtx, interpCtx, nativeData.data(), interpData.data(), startPC))
            {
                if (++mismatched <= 2u)
                {
                    const auto hex = [](const char *name, const __m128 &v)
                    {
                        alignas(16) uint32_t w[4];
                        _mm_store_si128(reinterpret_cast<__m128i *>(w), _mm_castps_si128(v));
                        std::fprintf(stderr, "[vu0-native]   %s %08x %08x %08x %08x\n", name, w[0], w[1], w[2], w[3]);
                    };
                    hex("vf1", base->vu0_vf[1]);
                    hex("vf2", base->vu0_vf[2]);
                    hex("vf3", base->vu0_vf[3]);
                    hex("vf4", base->vu0_vf[4]);
                    hex("corner(vf20 after)", interpCtx.vu0_vf[20]);
                    hex("vf21 native", nativeCtx.vu0_vf[21]);
                    hex("vf21 interp", interpCtx.vu0_vf[21]);
                }
            }
        }
        std::fprintf(stderr, "[vu0-native] self-test: %llu compared, %llu declined, %llu mismatched (answers 0/1/2: %llu/%llu/%llu)\n",
                     (unsigned long long)ran, (unsigned long long)declined, (unsigned long long)mismatched,
                     (unsigned long long)results[0], (unsigned long long)results[1], (unsigned long long)results[2]);
        ps2x::vu0n::g_mismatches.store(mismatchesBefore);
    }
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    // LOCAL PATCH: the game's bounding-box micro programs run natively (lib/vu/ps2_vu0_native_dothack.cpp).
    std::unique_ptr<R5900Context> nativeCtx;
    std::vector<uint8_t> nativeData;
    if (ps2x::vu0n::enabled())
    {
        if (!ps2x::vu0n::checking())
        {
            if (ps2x::vu0n::run(ctx, vu0Code, vu0Data, startPC))
            {
                ps2x::vu0n::g_runs.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (startPC == 0x0f8u || startPC == 0x000u)
                ps2x::vu0n::g_declined.fetch_add(1, std::memory_order_relaxed);
        }
        else
        {
            nativeCtx = std::make_unique<R5900Context>(*ctx);
            nativeData.assign(vu0Data, vu0Data + PS2_VU0_DATA_SIZE);
            if (ps2x::vu0n::run(nativeCtx.get(), vu0Code, nativeData.data(), startPC))
                ps2x::vu0n::g_runs.fetch_add(1, std::memory_order_relaxed);
            else
            {
                nativeCtx.reset();
                if (startPC == 0x0f8u || startPC == 0x000u)
                    ps2x::vu0n::g_declined.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
    if (nativeCtx)
        ps2x::vu0n::compare(*nativeCtx, *ctx, nativeData.data(), vu0Data, startPC);
    // LOCAL DEBUG: PS2X_VU0_MICRO_TRACE=1 logs the first runs of each VU0 micro program start address.
    static const bool s_trace = std::getenv("PS2X_VU0_MICRO_TRACE") != nullptr;
    if (s_trace)
    {
        static std::map<uint32_t, uint32_t> s_seen;
        if (s_seen[startPC]++ < 4u)
        {
            if (std::FILE *f = std::fopen("vu0code.bin", "wb")) { std::fwrite(vu0Code, 1, PS2_VU0_CODE_SIZE, f); std::fwrite(vu0Data, 1, PS2_VU0_DATA_SIZE, f); std::fclose(f); }
            uint32_t w[8];
            std::memcpy(w, vu0Code + startPC, sizeof(w));
            for (int r : {1, 2, 3, 4, 13, 14, 15, 16, 18, 19, 20})
            {
                float v[4];
                std::memcpy(v, &m_vu0.state().vf[r], sizeof(v));
                std::fprintf(stderr, "[vu0-micro]   vf%d %.9g %.9g %.9g %.9g\n", r, v[0], v[1], v[2], v[3]);
            }
            std::fprintf(stderr, "[vu0-micro]   vi9=%x vi10=%x vi11=%x vi12=%x\n", m_vu0.state().vi[9], m_vu0.state().vi[10], m_vu0.state().vi[11], m_vu0.state().vi[12]);
            std::fprintf(stderr, "[vu0-micro] start=0x%x code %08x %08x %08x %08x %08x %08x vi1=%u cycles=%llu caller=0x%x\n",
                         startPC, w[1], w[0], w[3], w[2], w[5], w[4], ctx->vi[1],
                         static_cast<unsigned long long>(m_vu0.state().cycles), ctx->pc);
        }
    }
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    return allocateGuestBlockLocked(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > kAsyncCallbackStackTop)
    {
        top = kAsyncCallbackStackTop;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

// LOCAL PATCH: PS2X_SCRATCH_FAST=0 turns the scratchpad fast paths below off (to rule them out).
static bool scratchFastPath()
{
    static const bool s_on = []()
    {
        const char *value = std::getenv("PS2X_SCRATCH_FAST");
        return !(value && value[0] == '0');
    }();
    return s_on;
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    // LOCAL PATCH: scratchpad fast path (.hack keeps work data there; read32() checked every region first).
    if (scratchFastPath() && vaddr - PS2_SCRATCHPAD_BASE < PS2_SCRATCHPAD_SIZE && (vaddr & 3u) == 0u)
    {
        uint32_t value;
        std::memcpy(&value, m_memory.getScratchpad() + (vaddr - PS2_SCRATCHPAD_BASE), sizeof(value));
        return value;
    }
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    // LOCAL PATCH: scratchpad fast path (.hack keeps work data there; read64() checked every region first).
    if (scratchFastPath() && vaddr - PS2_SCRATCHPAD_BASE < PS2_SCRATCHPAD_SIZE && (vaddr & 7u) == 0u)
    {
        uint64_t value;
        std::memcpy(&value, m_memory.getScratchpad() + (vaddr - PS2_SCRATCHPAD_BASE), sizeof(value));
        return value;
    }
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    // LOCAL PATCH: scratchpad fast path.
    if (scratchFastPath() && vaddr - PS2_SCRATCHPAD_BASE < PS2_SCRATCHPAD_SIZE && (vaddr & 15u) == 0u)
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(m_memory.getScratchpad() + (vaddr - PS2_SCRATCHPAD_BASE)));
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    // LOCAL PATCH: scratchpad fast path (plain memory, as write32() treats it).
    if (scratchFastPath() && vaddr - PS2_SCRATCHPAD_BASE < PS2_SCRATCHPAD_SIZE && (vaddr & 3u) == 0u)
    {
        ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
        std::memcpy(m_memory.getScratchpad() + (vaddr - PS2_SCRATCHPAD_BASE), &value, sizeof(value));
        drainCompletedDmacHandlers(rdram); // as the slow path: DMAC handlers run right after any 32-bit store
        return;
    }
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    // LOCAL PATCH: scratchpad fast path (plain memory, as write64() treats it).
    if (scratchFastPath() && vaddr - PS2_SCRATCHPAD_BASE < PS2_SCRATCHPAD_SIZE && (vaddr & 7u) == 0u)
    {
        ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
        std::memcpy(m_memory.getScratchpad() + (vaddr - PS2_SCRATCHPAD_BASE), &value, sizeof(value));
        return;
    }
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;
    m_memory.syncVif1For(0xFFFF0032u);

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    // LOCAL DEBUG: the game used to close by itself with nothing in the log. Say when and what the keys were doing.
    if (!m_stopRequested.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[stop] the game was asked to stop (window closing: %d, Alt down: %d, Escape down: %d)\n",
                     IsWindowReady() ? (WindowShouldClose() ? 1 : 0) : -1, IsWindowReady() ? (IsKeyDown(KEY_LEFT_ALT) ? 1 : 0) : -1,
                     IsWindowReady() ? (IsKeyDown(KEY_ESCAPE) ? 1 : 0) : -1);
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    return m_eeScheduler->checkpointDue(cycles);
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

// LOCAL PATCH: the depth picture for the ambient-occlusion post effect. The Vulkan renderer (gs_pgs.cpp) reads the GS
// Z buffer of the scanned-out frame when the window asks for it (g_ps2PostfxDepthWanted) and hands it over here as
// floats (0 far .. 1 near), one per frame-buffer pixel; the window thread uploads the newest one.
std::atomic<bool> g_ps2PostfxDepthWanted{false};
namespace
{
    std::mutex g_postfxDepthMutex;
    std::vector<uint8_t> g_postfxDepth;
    uint32_t g_postfxDepthW = 0, g_postfxDepthH = 0, g_postfxDepthSerial = 0;
}
void ps2PostfxPutDepth(const float *depth, uint32_t width, uint32_t height)
{
    std::lock_guard<std::mutex> lock(g_postfxDepthMutex);
    g_postfxDepth.assign(reinterpret_cast<const uint8_t *>(depth), reinterpret_cast<const uint8_t *>(depth) + size_t(width) * height * 4u);
    g_postfxDepthW = width;
    g_postfxDepthH = height;
    ++g_postfxDepthSerial;
}
static bool ps2PostfxTakeDepth(uint32_t &serial, std::vector<uint8_t> &out, uint32_t &width, uint32_t &height)
{
    std::lock_guard<std::mutex> lock(g_postfxDepthMutex);
    if (g_postfxDepthSerial == serial || g_postfxDepth.empty())
        return false;
    serial = g_postfxDepthSerial;
    out = g_postfxDepth;
    width = g_postfxDepthW;
    height = g_postfxDepthH;
    return true;
}

namespace
{
    // Live player settings for the window and the picture (ps2x::settings, the F1 menu),
    // applied on the thread that owns the window.
    // Presentation filters, applied while drawing the frame to the window (GLSL 330, desktop).
    const char *kFilterShader = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec4 colDiffuse;
uniform vec2 textureSize;  // texels of the frame texture
uniform vec2 pictureUv;    // texture coordinates of the picture's far corner
uniform int mode;          // 0 plain, 1 scanlines, 2 CRT
uniform int fxaa;
uniform float sharpen;     // 0 = off .. 1 = strongest (settings video.sharpening / 100)
uniform vec2 screenStep;   // texture coordinates of one window pixel
// LOCAL PATCH: post effects (settings video.postfx_*, 0..1 each): glow around bright areas, light shafts from the
// brightest spot, livelier colours, and ambient occlusion from the GS depth buffer (texture1, when the renderer sends one).
uniform float bloom;
uniform float rays;
uniform float vibrance;
uniform float aoStrength;
uniform sampler2D texture1; // depth: r = GS Z / 2^24 (0 far .. 1 near), picture-sized
uniform int aoValid;
// LOCAL PATCH: more post effects. aoMode 1: ambient occlusion from the horizon around each pixel (GTAO-like) instead of
// the plain neighbour count. dof: depth of field, focused at focusZ (the depth in the middle of the picture, from the
// CPU). lutMode: colour grading, 1 ALTIMIT (cool, digital), 2 twilight (warm), 3 cinema (teal and orange), 4 a LUT file
// (texture2: a strip of N tiles of N x N, blue picks the tile, as ReShade's lut.png), mixed in by lutStrength.
uniform int aoMode;
uniform float dof;
uniform float focusZ;
uniform int lutMode;
uniform float lutStrength;
uniform sampler2D texture2;
uniform vec2 lutSize;
uniform int debugView; // PS2X_POSTFX_SHOW: 1 depth, 2 occlusion, 3 blur amount, 4 HUD mask
uniform sampler2D texture3; // HUD mask: cells of 4 x 4 frame pixels, r = 1 where the HUD was drawn
uniform vec2 maskScale;     // picture uv (0..1) -> mask uv
uniform int maskValid;
uniform int flatPicture; // ps2x::hud::flatPicture(): no 3D scene, all of the picture is interface
float hudAt(vec2 uv)
{
    if (flatPicture == 1)
        return 1.0;
    if (maskValid == 0)
        return 0.0;
    return texture(texture3, uv / pictureUv * maskScale).r;
}
out vec4 finalColor;

float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }

// LOCAL PATCH: contrast adaptive sharpening (after AMD FidelityFX CAS, MIT): a cross of neighbours one window pixel away,
// weighted less where the local contrast is already high, so edges get crisper without halos.
vec3 casSharpen(vec2 uv, vec3 c)
{
    vec3 n = texture(texture0, uv + vec2(0.0, -screenStep.y)).rgb;
    vec3 s = texture(texture0, uv + vec2(0.0, screenStep.y)).rgb;
    vec3 e = texture(texture0, uv + vec2(screenStep.x, 0.0)).rgb;
    vec3 w = texture(texture0, uv + vec2(-screenStep.x, 0.0)).rgb;
    vec3 mn = min(c, min(min(n, s), min(e, w)));
    vec3 mx = max(c, max(max(n, s), max(e, w)));
    vec3 amp = sqrt(clamp(min(mn, 1.0 - mx) / max(mx, vec3(1.0 / 255.0)), 0.0, 1.0));
    vec3 weight = amp * (-1.0 / mix(8.0, 5.0, sharpen));
    return clamp((c + (n + s + e + w) * weight) / (1.0 + 4.0 * weight), 0.0, 1.0);
}

// FXAA in the style of the console version: blend along the local edge direction.
vec3 antialiased(vec2 uv)
{
    vec2 px = 1.0 / textureSize;
    vec3 nw = texture(texture0, uv + vec2(-1.0, -1.0) * px).rgb;
    vec3 ne = texture(texture0, uv + vec2(1.0, -1.0) * px).rgb;
    vec3 sw = texture(texture0, uv + vec2(-1.0, 1.0) * px).rgb;
    vec3 se = texture(texture0, uv + vec2(1.0, 1.0) * px).rgb;
    vec3 m = texture(texture0, uv).rgb;
    float lnw = luma(nw), lne = luma(ne), lsw = luma(sw), lse = luma(se), lm = luma(m);
    float lmin = min(lm, min(min(lnw, lne), min(lsw, lse)));
    float lmax = max(lm, max(max(lnw, lne), max(lsw, lse)));
    vec2 dir = vec2(-((lnw + lne) - (lsw + lse)), (lnw + lsw) - (lne + lse));
    float reduce = max((lnw + lne + lsw + lse) * 0.03125, 1.0 / 128.0);
    float scale = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
    dir = clamp(dir * scale, vec2(-8.0), vec2(8.0)) * px;
    vec3 a = 0.5 * (texture(texture0, uv + dir * (1.0 / 3.0 - 0.5)).rgb +
                    texture(texture0, uv + dir * (2.0 / 3.0 - 0.5)).rgb);
    vec3 b = a * 0.5 + 0.25 * (texture(texture0, uv - dir * 0.5).rgb + texture(texture0, uv + dir * 0.5).rgb);
    float lb = luma(b);
    return (lb < lmin || lb > lmax) ? a : b;
}

vec3 brightPass(vec3 c, float threshold) { float l = luma(c); return c * max(l - threshold, 0.0) / max(l, 1e-3); }

vec3 bloomAt(vec2 uv)
{
    vec3 sum = vec3(0.0);
    vec2 r1 = vec2(0.006, 0.008) * pictureUv;
    vec2 r2 = vec2(0.015, 0.020) * pictureUv;
    for (int i = 0; i < 8; ++i)
    {
        float a = float(i) * 0.785398 + 0.39;
        vec2 d = vec2(cos(a), sin(a));
        // (the HUD gives no glow: the minimap and portraits are bright and burned white)
        sum += brightPass(texture(texture0, uv + d * r1).rgb, 0.62) * (1.0 - hudAt(uv + d * r1));
        sum += 0.6 * brightPass(texture(texture0, uv + d * r2).rgb, 0.62) * (1.0 - hudAt(uv + d * r2));
    }
    return sum / 12.8;
}

// The light source (found on the CPU once per picture, FindPostfxLight): xy in texture coordinates, z strength (0: none).
uniform vec3 lightInfo;

vec3 raysAt(vec2 uv, vec3 light)
{
    vec2 delta = (light.xy - uv) / 24.0;
    vec2 p = uv;
    float decay = 1.0;
    vec3 sum = vec3(0.0);
    for (int i = 0; i < 24; ++i)
    {
        p += delta;
        sum += brightPass(texture(texture0, p).rgb, 0.7) * decay * (1.0 - hudAt(p));
        decay *= 0.93;
    }
    return sum / 24.0 * light.z * vec3(1.0, 0.92, 0.78);
}

float depthAt(vec2 uv) { return texture(texture1, uv / pictureUv).r; }

// Ambient occlusion from the depth buffer: neighbours nearer than this pixel (by a little, not by a whole object in
// front) darken it. GS Z grows towards the camera.
float occlusion(vec2 uv)
{
    float d = depthAt(uv);
    if (d <= 0.0 || hudAt(uv) > 0.5)
        return 1.0;
    float occ = 0.0;
    vec2 radius = vec2(0.010, 0.013) * pictureUv;
    for (int i = 0; i < 12; ++i)
    {
        float a = float(i) * 2.399963;
        float r = (float(i) + 1.0) / 12.0;
        vec2 o = vec2(cos(a), sin(a)) * radius * r;
        float diff = depthAt(uv + o) - d;
        float range = d * 0.02;
        occ += diff > d * 0.0008 ? smoothstep(range * 4.0, range, diff) : 0.0;
    }
    return 1.0 - occ / 12.0;
}

// GTAO-like: in 4 directions, the highest point on each side of the pixel, as the sine of its elevation; a flat
// surface has one side up and the other down (they cancel), a corner or a crease has both up. Heights are GS Z
// differences relative to the pixel's Z (Z is affine on screen over a plane, so planes cancel exactly), the depth
// picture is filtered, and only the steps are jittered (a turning pattern per pixel showed as grain).
float horizonOcclusion(vec2 uv)
{
    float d = depthAt(uv);
    if (d <= 0.0 || hudAt(uv) > 0.5)
        return 1.0;
    vec2 radius = vec2(0.024, 0.032) * pictureUv;
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    float occ = 0.0;
    for (int dir = 0; dir < 4; ++dir)
    {
        float a = (float(dir) + 0.125) * 0.785398;
        vec2 step = vec2(cos(a), sin(a)) * radius;
        float h1 = -1.0, h2 = -1.0;
        for (int i = 1; i <= 6; ++i)
        {
            float t = (float(i) - 0.75 + 0.5 * noise) / 6.0;
            float dist = t * 0.05;
            float da = depthAt(uv + step * t), db = depthAt(uv - step * t);
            if (da > 0.0)
            {
                float dz = (da - d) / d; // > 0: that point is nearer the camera
                float h = dz / sqrt(dz * dz + dist * dist);
                h1 = max(h1, mix(-1.0, h, 1.0 - smoothstep(0.08, 0.25, dz))); // a whole object in front does not count
            }
            if (db > 0.0)
            {
                float dz = (db - d) / d;
                float h = dz / sqrt(dz * dz + dist * dist);
                h2 = max(h2, mix(-1.0, h, 1.0 - smoothstep(0.08, 0.25, dz)));
            }
        }
        occ += max(h1 + h2 - 0.1, 0.0) * 0.5; // a small bias: rounding in the depth does not darken flat ground
    }
    // Far away (less than a fifth of the focus depth, i.e. 5x farther than what the camera looks at) the half-resolution
    // depth is too coarse: occlusion there only made black speckles on silhouettes, so it fades out.
    float near = focusZ > 0.0 ? smoothstep(focusZ * 0.12, focusZ * 0.3, d) : 1.0;
    return clamp(1.0 - occ / 4.0 * 1.5 * near, 0.0, 1.0);
}

// How blurred a pixel at depth z is, 0 .. 1: only what lies well behind the focus (from 1.7x its distance, fully at
// 10x); nothing in front of it is blurred (a character nearer than the middle of the picture stays sharp).
float blurOf(float z)
{
    if (z <= 0.0 || focusZ <= 0.0)
        return 0.0; // nothing drawn there: kept sharp
    float r = z / focusZ; // = focus distance / distance
    return clamp((0.6 - r) * 2.0, 0.0, 1.0);
}

vec3 depthOfField(vec2 uv, vec3 color)
{
    if (hudAt(uv) > 0.5)
        return color; // the HUD stays sharp
    float coc = blurOf(depthAt(uv));
    if (coc < 0.03)
        return color;
    vec2 radius = vec2(0.0045, 0.006) * pictureUv * (0.5 + 1.5 * dof) * coc;
    vec3 sum = color;
    float total = 1.0;
    for (int i = 0; i < 16; ++i)
    {
        float a = float(i) * 2.399963;
        float r = sqrt((float(i) + 0.5) / 16.0);
        vec2 p = uv + vec2(cos(a), sin(a)) * radius * r;
        float c = blurOf(depthAt(p));
        float w = clamp(c / coc, 0.0, 1.0) * (1.0 - hudAt(p)); // a sharp pixel nearby (or the HUD) does not smear in
        sum += texture(texture0, p).rgb * w;
        total += w;
    }
    return mix(color, sum / total, smoothstep(0.03, 0.25, coc) * clamp(dof * 2.0, 0.0, 1.0));
}

vec3 tone(vec3 c, vec3 shadows, vec3 highlights, float contrast, float saturation)
{
    float l = luma(c);
    c *= mix(shadows, highlights, smoothstep(0.0, 1.0, l));
    c = mix(vec3(luma(c)), c, saturation);
    c = clamp(c, 0.0, 1.0);
    return mix(c, c * c * (3.0 - 2.0 * c), contrast);
}

vec3 lutFile(vec3 c)
{
    float n = lutSize.y;
    float b = clamp(c.b, 0.0, 1.0) * (n - 1.0);
    float b0 = floor(b), b1 = min(b0 + 1.0, n - 1.0);
    float y = (clamp(c.g, 0.0, 1.0) * (n - 1.0) + 0.5) / lutSize.y;
    float x = clamp(c.r, 0.0, 1.0) * (n - 1.0) + 0.5;
    vec3 c0 = texture(texture2, vec2((b0 * n + x) / lutSize.x, y)).rgb;
    vec3 c1 = texture(texture2, vec2((b1 * n + x) / lutSize.x, y)).rgb;
    return mix(c0, c1, b - b0);
}

vec3 grade(vec3 c)
{
    vec3 g = c;
    if (lutMode == 1) // ALTIMIT: cool shadows, clean cyan-white highlights, a little more contrast
        g = tone(c, vec3(0.90, 0.99, 1.10), vec3(0.98, 1.02, 1.05), 0.18, 1.04);
    else if (lutMode == 2) // twilight: violet shadows, amber light
        g = tone(c, vec3(0.97, 0.92, 1.10), vec3(1.08, 1.00, 0.86), 0.12, 1.06);
    else if (lutMode == 3) // cinema: teal shadows, warm skin and light, softer colours, more contrast
        g = tone(c, vec3(0.86, 1.00, 1.08), vec3(1.08, 1.00, 0.90), 0.28, 0.90);
    else if (lutMode == 4 && lutSize.y > 1.0)
        g = lutFile(c);
    return mix(c, g, lutStrength);
}

void main()
{
    vec2 uv = fragTexCoord;
    float shade = 1.0;
    if (mode == 2)
    {
        // Slightly curved glass and darker corners.
        vec2 n = uv / pictureUv * 2.0 - 1.0;
        n *= 1.0 + 0.035 * dot(n.yx, n.yx);
        if (abs(n.x) > 1.0 || abs(n.y) > 1.0)
        {
            finalColor = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
        uv = (n * 0.5 + 0.5) * pictureUv;
        shade *= clamp(1.0 - 0.25 * dot(n * n, n * n), 0.0, 1.0);
    }
    // (not on the HUD: FXAA mottled the HD letters)
    vec3 color = fxaa == 1 && hudAt(uv) < 0.5 ? antialiased(uv) : texture(texture0, uv).rgb;
    if (debugView > 0)
    {
        float d = aoValid == 1 ? depthAt(uv) : -1.0;
        vec3 v = d < 0.0 ? vec3(1.0, 0.0, 1.0)
               : debugView == 1 ? vec3(fract(d * 4.0), d, d > 0.0 ? 0.0 : 1.0)
               : debugView == 2 ? vec3(aoMode == 1 ? horizonOcclusion(uv) : occlusion(uv))
               : debugView == 3 ? vec3(blurOf(d), focusZ > 0.0 ? 0.0 : 1.0, 0.0)
               : vec3(hudAt(uv), maskValid == 1 ? 0.0 : 1.0, d > 0.0 ? 0.3 : 0.0);
        finalColor = vec4(v, 1.0);
        return;
    }
    if (sharpen > 0.0)
        color = casSharpen(uv, color);
    if (dof > 0.0 && aoValid == 1)
        color = depthOfField(uv, color);
    if (aoStrength > 0.0 && aoValid == 1)
        color *= mix(1.0, aoMode == 1 ? horizonOcclusion(uv) : occlusion(uv), aoStrength);
    float scene = 1.0 - hudAt(uv); // the HUD itself is not brightened either
    if (bloom > 0.0)
        color += bloomAt(uv) * bloom * 1.6 * scene;
    if (rays > 0.0)
    {
        vec3 light = lightInfo;
        if (light.z > 0.0)
            color += raysAt(uv, light) * rays * 2.2 * scene;
    }
    if (vibrance > 0.0)
    {
        float l = luma(color);
        float sat = max(color.r, max(color.g, color.b)) - min(color.r, min(color.g, color.b));
        color = max(mix(vec3(l), color, 1.0 + vibrance * 0.6 * (1.0 - sat)), 0.0);
        color = mix(color, color * color * (3.0 - 2.0 * color), vibrance * 0.25); // a gentle S-curve: more depth
    }
    color = min(color, vec3(1.0));
    if (lutMode > 0 && lutStrength > 0.0)
        color = grade(color);
    if (mode >= 1)
    {
        // A dark gap between the picture's lines.
        float line = fract(uv.y * textureSize.y);
        shade *= mix(0.62, 1.0, smoothstep(0.0, 0.35, line) * smoothstep(1.0, 0.65, line));
        color *= 1.08;
    }
    if (mode == 2)
    {
        // Phosphor triads across the screen.
        int column = int(mod(gl_FragCoord.x, 3.0));
        vec3 mask = column == 0 ? vec3(1.0, 0.82, 0.82) : column == 1 ? vec3(0.82, 1.0, 0.82) : vec3(0.82, 0.82, 1.0);
        color *= mask * 1.12;
    }
    finalColor = vec4(color * shade, 1.0) * colDiffuse * fragColor;
}
)";

    struct PresentationSettings
    {
        Shader shader{};
        bool shaderTried = false;
        int shaderMode = 0;
        bool antialias = false;
        int uniformTextureSize = -1;
        int uniformPictureUv = -1;
        int uniformMode = -1;
        int uniformFxaa = -1;
        int uniformSharpen = -1;
        int uniformScreenStep = -1;
        float sharpen = 0.0f; // settings video.sharpening (0..100) / 100
        float bloom = 0.0f, rays = 0.0f, vibrance = 0.0f, ao = 0.0f; // settings video.postfx_* / 100
        int uniformLight = -1;
        int uniformBloom = -1, uniformRays = -1, uniformVibrance = -1, uniformAo = -1, uniformAoValid = -1, uniformDepth = -1;
        int uniformAoMode = -1, uniformDof = -1, uniformFocus = -1, uniformLutMode = -1, uniformLutStrength = -1,
            uniformLut = -1, uniformLutSize = -1;
        int aoMode = 0, lutMode = 0, uniformDebugView = -1, uniformMask = -1, uniformMaskScale = -1, uniformMaskValid = -1;
        Texture2D maskTex{};
        uint32_t maskSerial = 0;
        uint32_t maskFrameW = 512, maskFrameH = 448; // frame pixels the picture shows (for the mask's scale)
        float dof = 0.0f, lutStrength = 0.0f, focusZ = 0.0f;
        static constexpr float kMaxSharpen = 0.8f, kMaxBloom = 0.45f, kMaxRays = 0.7f, kMaxVibrance = 0.55f, kMaxAo = 0.55f,
                               kMaxDof = 0.6f;
        Texture2D lutTex{};
        bool lutTried = false;
        Texture2D depthTex{};
        uint32_t depthSerial = 0;
        std::string window = "windowed";
        std::string aspect = "4:3";
        std::string filter;
        int volume = -1;
        int vsync = -1;
        bool showFps = false;
        int restoreWidth = 0;
        int restoreHeight = 0;
        int restoreX = -1;
        int restoreY = -1;
        uint64_t fpsFrames = 0;
        double fpsTime = 0.0;
        float fps = 0.0f;
        // statistics overlay (drawFps)
        std::vector<float> gaps; // ms between game frames, the last 600
        size_t gapNext = 0;
        uint64_t statFrames = 0, avgFrames0 = 0;
        double statTime = 0.0, avgTime0 = 0.0, sysTime = 0.0;
        int cpuPercent = -1;
        float ramGb = -1.0f, vramGb = -1.0f;

        void apply(Texture2D &frameTex)
        {
            namespace settings = ps2x::settings;
            std::string wantedWindow = settings::get("video", "window");
            // Exclusive fullscreen cannot show the in-game menu's window over it: borderless while the menu is open.
            if (wantedWindow == "fullscreen" && ps2x::ingame::isOpen())
                wantedWindow = "borderless";
            // LOCAL PATCH (window modes): "borderless" is our own full-monitor window, NOT raylib's ToggleBorderlessWindowed,
            // which also makes the window always-on-top (GLFW_FLOATING): Alt+Tab, Win+Down and other apps could not get
            // over it. Going back to "windowed" gives a decorated window of a useful size (the last one the player used,
            // else 75% of the monitor's height in the picture's shape) centred on the monitor, with the usual minimise /
            // maximise / close. "fullscreen" (exclusive) still uses raylib's ToggleFullscreen; GLFW minimises it on Alt+Tab.
            if (wantedWindow != window)
            {
                const int monitor = GetCurrentMonitor();
                const Vector2 monitorPos = GetMonitorPosition(monitor);
                const int monitorW = GetMonitorWidth(monitor), monitorH = GetMonitorHeight(monitor);
                if (window == "windowed")
                {
                    // Remember the player's window to come back to.
                    restoreWidth = GetScreenWidth();
                    restoreHeight = GetScreenHeight();
                    const Vector2 pos = GetWindowPosition();
                    restoreX = static_cast<int>(pos.x);
                    restoreY = static_cast<int>(pos.y);
                }
                // Leave the current mode.
                if (window == "fullscreen")
                    ToggleFullscreen();
                else if (window == "borderless")
                    ClearWindowState(FLAG_WINDOW_UNDECORATED);
                if (IsWindowState(FLAG_WINDOW_TOPMOST))
                    ClearWindowState(FLAG_WINDOW_TOPMOST);
                // Enter the wanted one.
                if (wantedWindow == "fullscreen")
                {
                    SetWindowSize(monitorW, monitorH);
                    ToggleFullscreen();
                }
                else if (wantedWindow == "borderless")
                {
                    SetWindowState(FLAG_WINDOW_UNDECORATED);
                    SetWindowPosition(static_cast<int>(monitorPos.x), static_cast<int>(monitorPos.y));
                    SetWindowSize(monitorW, monitorH);
                }
                else
                {
                    int w = restoreWidth, h = restoreHeight;
                    // No size of the player's yet (the start-up window is small), or one that fills the monitor: 75% high.
                    if (w < monitorW * 2 / 5 || h < monitorH * 2 / 5 || w >= monitorW * 19 / 20 || h >= monitorH * 19 / 20)
                    {
                        const double shape = (aspect == "16:9" || aspect == "21:9" || aspect == "32:9" || aspect == "auto")
                                                 ? ps2xWidescreenShape()
                                                 : 4.0 / 3.0;
                        h = monitorH * 3 / 4;
                        w = std::min(static_cast<int>(h * shape), monitorW * 9 / 10);
                        restoreX = restoreY = -1;
                    }
                    SetWindowSize(w, h);
                    if (restoreX >= 0 && restoreY >= 0)
                        SetWindowPosition(restoreX, restoreY);
                    else
                        SetWindowPosition(static_cast<int>(monitorPos.x) + (monitorW - w) / 2,
                                          static_cast<int>(monitorPos.y) + (monitorH - h) / 2);
                }
                std::fprintf(stderr, "[window] %s -> %s (%dx%d)\n", window.c_str(), wantedWindow.c_str(), GetScreenWidth(),
                             GetScreenHeight());
                window = wantedWindow;
            }
            // LOCAL PATCH: the in-game menu is a WebView2 child window of this one. A borderless window that covers the whole
            // monitor exactly is shown by Windows with "independent flip" (the picture goes straight to the screen), and a
            // child window is not drawn over that: the menu paused the game but stayed invisible. One line of height less keeps
            // Windows compositing the window normally, so the menu shows; the bottom line of the picture is not noticeable.
            if (window == "borderless")
            {
                static bool s_menuShrunk = false;
                const bool menuOpen = ps2x::ingame::isOpen();
                if (menuOpen != s_menuShrunk)
                {
                    const int monitor = GetCurrentMonitor();
                    SetWindowSize(GetMonitorWidth(monitor), GetMonitorHeight(monitor) - (menuOpen ? 1 : 0));
                    s_menuShrunk = menuOpen;
                }
            }
            // LOCAL PATCH: fps_target = unlocked also drops the vsync wait (no cap of any kind). The window is created with
            // vsync on, so "off" has to be applied on the first pass too (it used to be skipped until changed in-game).
            const int wantedVsync = (settings::getBool("video", "vsync") && FpsTargetSetting() != 0) ? 1 : 0;
            if (wantedVsync != vsync)
            {
                if (wantedVsync)
                    SetWindowState(FLAG_VSYNC_HINT);
                else
                    ClearWindowState(FLAG_VSYNC_HINT);
                vsync = wantedVsync;
            }
            const std::string wantedFilter = settings::get("video", "filter");
            if (wantedFilter != filter)
            {
                SetTextureFilter(frameTex, wantedFilter == "sharp" ? TEXTURE_FILTER_POINT : TEXTURE_FILTER_BILINEAR);
                filter = wantedFilter;
                shaderMode = wantedFilter == "scanlines" ? 1 : wantedFilter == "crt" ? 2 : 0;
            }
            aspect = settings::get("video", "aspect");
            const int wantedVolume = settings::getNumber("audio", "volume");
            if (wantedVolume != volume && IsAudioDeviceReady())
            {
                SetMasterVolume(static_cast<float>(std::clamp(wantedVolume, 0, 100)) / 100.0f);
                volume = wantedVolume;
            }
            showFps = settings::getBool("performance", "show_fps");
            antialias = settings::getBool("video", "antialias");
            // The settings are levels (launcher: 25 low, 50 medium, 75 high, 100 ultra); kMax* is the shader strength at 100,
            // the strongest each effect was checked to still look right (above it: burned highlights, black halos, the
            // whole scene blurred). The old neighbour-count SSAO darkened flat ground and showed the HUD as light boxes:
            // the horizon AO (GTAO) is always used now.
            const auto level = [](const char *key, float max)
            { return static_cast<float>(std::clamp(settings::getNumber("video", key), 0, 100)) / 100.0f * max; };
            sharpen = level("sharpening", kMaxSharpen);
            bloom = level("postfx_bloom", kMaxBloom);
            rays = level("postfx_sunrays", kMaxRays);
            vibrance = level("postfx_vibrance", kMaxVibrance);
            ao = level("postfx_ssao", kMaxAo);
            aoMode = 1;
            dof = level("postfx_dof", kMaxDof);
            {
                const std::string look = settings::get("video", "postfx_lut");
                lutMode = look == "altimit" ? 1 : look == "crepusculo" ? 2 : look == "cinema" ? 3 : look == "arquivo" ? 4 : 0;
            }
            lutStrength = static_cast<float>(std::clamp(settings::getNumber("video", "postfx_lut_strength"), 0, 100)) / 100.0f;
            g_ps2PostfxDepthWanted.store(ao > 0.0f || dof > 0.0f, std::memory_order_relaxed);
            ps2x::hud::setMaskWanted(ao > 0.0f || dof > 0.0f || bloom > 0.0f || rays > 0.0f);
        }

        // Draws the frame, through the filter shader when a filter or FXAA is on.
        void drawFrame(const Texture2D &frameTex, const Rectangle &src, const Rectangle &dst)
        {
            const bool filtered = shaderMode != 0 || antialias || sharpen > 0.0f || bloom > 0.0f || rays > 0.0f ||
                                  vibrance > 0.0f || ao > 0.0f || dof > 0.0f || (lutMode > 0 && lutStrength > 0.0f);
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            if (filtered && !shaderTried)
            {
                shaderTried = true;
                shader = LoadShaderFromMemory(nullptr, kFilterShader);
                if (!IsShaderValid(shader))
                    std::cerr << "[video] filter shader unavailable; showing the plain picture" << std::endl;
                uniformTextureSize = GetShaderLocation(shader, "textureSize");
                uniformPictureUv = GetShaderLocation(shader, "pictureUv");
                uniformMode = GetShaderLocation(shader, "mode");
                uniformFxaa = GetShaderLocation(shader, "fxaa");
                uniformSharpen = GetShaderLocation(shader, "sharpen");
                uniformScreenStep = GetShaderLocation(shader, "screenStep");
                uniformBloom = GetShaderLocation(shader, "bloom");
                uniformRays = GetShaderLocation(shader, "rays");
                uniformLight = GetShaderLocation(shader, "lightInfo");
                uniformVibrance = GetShaderLocation(shader, "vibrance");
                uniformAo = GetShaderLocation(shader, "aoStrength");
                uniformAoValid = GetShaderLocation(shader, "aoValid");
                uniformDepth = GetShaderLocation(shader, "texture1");
                uniformAoMode = GetShaderLocation(shader, "aoMode");
                uniformDof = GetShaderLocation(shader, "dof");
                uniformFocus = GetShaderLocation(shader, "focusZ");
                uniformLutMode = GetShaderLocation(shader, "lutMode");
                uniformLutStrength = GetShaderLocation(shader, "lutStrength");
                uniformLut = GetShaderLocation(shader, "texture2");
                uniformLutSize = GetShaderLocation(shader, "lutSize");
                uniformDebugView = GetShaderLocation(shader, "debugView");
                uniformMask = GetShaderLocation(shader, "texture3");
                uniformMaskScale = GetShaderLocation(shader, "maskScale");
                uniformMaskValid = GetShaderLocation(shader, "maskValid");
            }
            if (filtered && IsShaderValid(shader))
            {
                const float size[2] = {static_cast<float>(frameTex.width), static_cast<float>(frameTex.height)};
                const float corner[2] = {src.width / size[0], src.height / size[1]};
                const int fxaa = antialias ? 1 : 0;
                SetShaderValue(shader, uniformTextureSize, size, SHADER_UNIFORM_VEC2);
                SetShaderValue(shader, uniformPictureUv, corner, SHADER_UNIFORM_VEC2);
                SetShaderValue(shader, uniformMode, &shaderMode, SHADER_UNIFORM_INT);
                SetShaderValue(shader, uniformFxaa, &fxaa, SHADER_UNIFORM_INT);
                {
                    static int s_uniformFlat = -2;
                    if (s_uniformFlat == -2)
                        s_uniformFlat = GetShaderLocation(shader, "flatPicture");
                    const int flat = ps2x::hud::flatPicture() ? 1 : 0;
                    SetShaderValue(shader, s_uniformFlat, &flat, SHADER_UNIFORM_INT);
                }
                // One window pixel in texture coordinates (the picture is usually drawn smaller or larger than its texels).
                const float step[2] = {dst.width > 0.0f ? src.width / dst.width / size[0] : 1.0f / size[0],
                                       dst.height > 0.0f ? src.height / dst.height / size[1] : 1.0f / size[1]};
                SetShaderValue(shader, uniformSharpen, &sharpen, SHADER_UNIFORM_FLOAT);
                SetShaderValue(shader, uniformScreenStep, step, SHADER_UNIFORM_VEC2);
                SetShaderValue(shader, uniformBloom, &bloom, SHADER_UNIFORM_FLOAT);
                SetShaderValue(shader, uniformRays, &rays, SHADER_UNIFORM_FLOAT);
                const float light[3] = {g_postfxLight[0] * corner[0], g_postfxLight[1] * corner[1], g_postfxLight[2]};
                SetShaderValue(shader, uniformLight, light, SHADER_UNIFORM_VEC3);
                SetShaderValue(shader, uniformVibrance, &vibrance, SHADER_UNIFORM_FLOAT);
                SetShaderValue(shader, uniformAo, &ao, SHADER_UNIFORM_FLOAT);
                int aoValid = 0;
                if (ao > 0.0f || dof > 0.0f)
                {
                    // The renderer's latest depth picture (ps2PostfxTakeDepth), uploaded when it changed.
                    uint32_t w = 0, h = 0;
                    static std::vector<uint8_t> s_depth;
                    if (ps2PostfxTakeDepth(depthSerial, s_depth, w, h))
                    {
                        if (depthTex.id == 0 || depthTex.width != static_cast<int>(w) || depthTex.height != static_cast<int>(h))
                        {
                            if (depthTex.id != 0)
                                UnloadTexture(depthTex);
                            Image img{s_depth.data(), static_cast<int>(w), static_cast<int>(h), 1,
                                      PIXELFORMAT_UNCOMPRESSED_R32};
                            depthTex = LoadTextureFromImage(img);
                            SetTextureFilter(depthTex, TEXTURE_FILTER_BILINEAR); // half resolution: smooth slopes
                        }
                        else
                            UpdateTexture(depthTex, s_depth.data());
                        // Depth of field focuses on what is in the middle of the picture (the character, what the camera
                        // looks at): the median depth there, eased over a few frames so the focus does not jump.
                        double sum = 0.0;
                        uint32_t count = 0;
                        const float *z = reinterpret_cast<const float *>(s_depth.data());
                        static std::vector<float> s_centre;
                        s_centre.clear();
                        for (uint32_t y = h * 35u / 100u; y < h * 70u / 100u; y += 2)
                            for (uint32_t x = w * 35u / 100u; x < w * 65u / 100u; x += 2)
                                if (z[size_t(y) * w + x] > 0.0f)
                                    s_centre.push_back(z[size_t(y) * w + x]);
                        if (!s_centre.empty())
                        {
                            std::nth_element(s_centre.begin(), s_centre.begin() + s_centre.size() / 2, s_centre.end());
                            sum = s_centre[s_centre.size() / 2];
                            count = 1;
                        }
                        {
                            static int s_logged = 0;
                            if (std::getenv("PS2X_POSTFX_SHOW") && (s_logged++ % 300) == 0)
                            {
                                float mn = 1e9f, mx = -1e9f;
                                size_t nz = 0;
                                for (size_t i = 0; i < size_t(w) * h; ++i)
                                {
                                    mn = std::min(mn, z[i]);
                                    mx = std::max(mx, z[i]);
                                    nz += z[i] > 0.0f;
                                }
                                std::fprintf(stderr, "[postfx] depth %ux%u min %g max %g nonzero %zu centre %u tex %u\n", w, h, mn, mx,
                                             nz, count, depthTex.id);
                            }
                        }
                        if (count > 0)
                        {
                            const float target = static_cast<float>(sum / count);
                            focusZ = focusZ > 0.0f ? focusZ + (target - focusZ) * 0.2f : target;
                        }
                    }
                    if (depthTex.id != 0)
                    {
                        aoValid = 1;
                        // The depth picture covers the frame texture's picture (same picture corner as uv / pictureUv).
                        // (bound after BeginShaderMode, below)
                    }
                }
                SetShaderValue(shader, uniformAoValid, &aoValid, SHADER_UNIFORM_INT);
                // The HUD mask (ps2x::hud::takeMask): cells of 4 x 4 frame pixels; the picture is the frame texture's
                // src rectangle, whose size in frame pixels is the depth picture's size x 2 (half resolution).
                int maskValid = 0;
                if (aoValid == 1)
                {
                    uint32_t mw = 0, mh = 0;
                    static std::vector<uint8_t> s_mask;
                    if (ps2x::hud::takeMask(maskSerial, s_mask, mw, mh))
                    {
                        for (uint8_t &v : s_mask)
                            v = v ? 255 : 0;
                        if (maskTex.id == 0)
                        {
                            Image img{s_mask.data(), static_cast<int>(mw), static_cast<int>(mh), 1, PIXELFORMAT_UNCOMPRESSED_GRAYSCALE};
                            maskTex = LoadTextureFromImage(img);
                            SetTextureFilter(maskTex, TEXTURE_FILTER_POINT);
                        }
                        else
                            UpdateTexture(maskTex, s_mask.data());
                    }
                    if (maskTex.id != 0 && depthTex.id != 0)
                    {
                        maskValid = 1;
                        const float scale[2] = {static_cast<float>(depthTex.width * 2) / (4.0f * maskTex.width),
                                                static_cast<float>(depthTex.height * 2) / (4.0f * maskTex.height)};
                        SetShaderValue(shader, uniformMaskScale, scale, SHADER_UNIFORM_VEC2);
                    }
                }
                SetShaderValue(shader, uniformMaskValid, &maskValid, SHADER_UNIFORM_INT);
                SetShaderValue(shader, uniformAoMode, &aoMode, SHADER_UNIFORM_INT);
                {
                    static const int s_debugView = []() {
                        const char *v = std::getenv("PS2X_POSTFX_SHOW");
                        const std::string m = v ? v : "";
                        return m == "depth" ? 1 : m == "ao" ? 2 : m == "dof" ? 3 : m == "hud" ? 4 : 0; }();
                    SetShaderValue(shader, uniformDebugView, &s_debugView, SHADER_UNIFORM_INT);
                }
                SetShaderValue(shader, uniformDof, &dof, SHADER_UNIFORM_FLOAT);
                SetShaderValue(shader, uniformFocus, &focusZ, SHADER_UNIFORM_FLOAT);
                // A LUT file (lutMode 4): lut.png next to the game, or PS2X_LUT_FILE; a strip of N tiles of N x N.
                if (lutMode == 4 && !lutTried)
                {
                    lutTried = true;
                    const char *env = std::getenv("PS2X_LUT_FILE");
                    const std::string path = env && *env ? env : (ps2x::settings::filePath().parent_path() / "lut.png").string();
                    lutTex = LoadTexture(path.c_str());
                    if (lutTex.id != 0 && lutTex.width != lutTex.height * lutTex.height)
                    {
                        std::cerr << "[video] " << path << " is not a LUT strip (width must be height x height)" << std::endl;
                        UnloadTexture(lutTex);
                        lutTex = Texture2D{};
                    }
                    else if (lutTex.id != 0)
                        SetTextureFilter(lutTex, TEXTURE_FILTER_BILINEAR);
                }
                const int lutUsed = (lutMode == 4 && lutTex.id == 0) ? 0 : lutMode;
                const float lutDims[2] = {static_cast<float>(lutTex.width), static_cast<float>(lutTex.height)};
                SetShaderValue(shader, uniformLutMode, &lutUsed, SHADER_UNIFORM_INT);
                SetShaderValue(shader, uniformLutStrength, &lutStrength, SHADER_UNIFORM_FLOAT);
                SetShaderValue(shader, uniformLutSize, lutDims, SHADER_UNIFORM_VEC2);

                BeginShaderMode(shader);
                // LOCAL PATCH: extra textures only after BeginShaderMode: switching shaders draws raylib's pending batch,
                // which forgets the extra texture units bound before (the depth picture never reached the shader).
                if (aoValid == 1)
                    SetShaderValueTexture(shader, uniformDepth, depthTex);
                if (maskValid == 1)
                    SetShaderValueTexture(shader, uniformMask, maskTex);
                if (lutTex.id != 0)
                    SetShaderValueTexture(shader, uniformLut, lutTex);
                DrawTexturePro(frameTex, src, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
                EndShaderMode();
                return;
            }
#endif
            DrawTexturePro(frameTex, src, dst, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        }

        // Game frames per second (display swaps), not the 60 Hz of the window.
        void drawFps(const Rectangle &picture)
        {
            const double now = GetTime();
            // (declared at file scope) // the game's own buffer swaps: this is the counter that ticks on every path
            const uint64_t frames = g_ps2SwapCount.load(std::memory_order_relaxed);
            if (now - fpsTime >= 0.5)
            {
                if (fpsTime > 0.0)
                    fps = static_cast<float>((frames - fpsFrames) / (now - fpsTime));
                fpsFrames = frames;
                fpsTime = now;
            }
            // LOCAL PATCH: statistics overlay. The time between game frames is kept for the last 600 frames (the 1% lows are the
            // average of the slowest 1% of them), the average counts from the first frame, CPU / RAM / VRAM are read once a second.
            if (frames != statFrames)
            {
                if (statFrames != 0 && now > statTime)
                {
                    const float gap = static_cast<float>((now - statTime) * 1000.0 / static_cast<double>(frames - statFrames));
                    if (gap < 1000.0f) // a pause (the F1 menu) is not a slow frame
                    {
                        if (gaps.size() < 600)
                            gaps.push_back(gap);
                        else
                            gaps[gapNext++ % 600] = gap;
                    }
                }
                if (avgFrames0 == 0)
                {
                    avgFrames0 = frames;
                    avgTime0 = now;
                }
                statFrames = frames;
                statTime = now;
            }
            if (now - sysTime >= 1.0)
            {
                sysTime = now;
                const std::string text = ps2x::sysstats::summary();
                int cpu = -1;
                float ram = -1.0f, vram = -1.0f;
                if (const size_t at = text.find("CPU "); at != std::string::npos)
                    std::sscanf(text.c_str() + at, "CPU %d", &cpu);
                if (const size_t at = text.find("| RAM "); at != std::string::npos)
                    std::sscanf(text.c_str() + at, "| RAM %f", &ram);
                if (const size_t at = text.find("| VRAM "); at != std::string::npos)
                    std::sscanf(text.c_str() + at, "| VRAM %f", &vram);
                cpuPercent = cpu;
                ramGb = ram;
                vramGb = vram;
            }
            const double avg = (avgFrames0 != 0 && now > avgTime0 + 1.0) ? static_cast<double>(frames - avgFrames0) / (now - avgTime0) : 0.0;
            float low = 0.0f;
            if (gaps.size() >= 60)
            {
                std::vector<float> sorted(gaps);
                std::sort(sorted.begin(), sorted.end(), std::greater<float>());
                const size_t worst = std::max<size_t>(1, sorted.size() / 100);
                float sum = 0.0f;
                for (size_t i = 0; i < worst; ++i)
                    sum += sorted[i];
                low = 1000.0f / (sum / static_cast<float>(worst));
            }
            // The statistics go into the window's title bar (see g_ps2StatsTitle), nothing is drawn over the game.
            char line[160];
            std::snprintf(line, sizeof(line), "FPS %.0f | AVG %s | 1%% LOW %s | CPU %s | RAM %s | VRAM %s", fps,
                          avg > 0.0 ? std::to_string(static_cast<int>(avg + 0.5)).c_str() : "--",
                          low > 0.0f ? std::to_string(static_cast<int>(low + 0.5f)).c_str() : "--",
                          cpuPercent >= 0 ? (std::to_string(cpuPercent) + "%").c_str() : "--",
                          ramGb >= 0.0f ? (std::to_string(static_cast<int>(ramGb * 10.0f + 0.5f) / 10) + "." + std::to_string(static_cast<int>(ramGb * 10.0f + 0.5f) % 10) + " GB").c_str() : "--",
                          vramGb >= 0.0f ? (std::to_string(static_cast<int>(vramGb * 10.0f + 0.5f) / 10) + "." + std::to_string(static_cast<int>(vramGb * 10.0f + 0.5f) % 10) + " GB").c_str() : "--");
            {
                std::lock_guard<std::mutex> lock(g_ps2StatsTitleMutex);
                g_ps2StatsTitle = line;
            }
        }
    };
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2StartSamplingProfilerFromEnv();
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    s_watchRdram = m_memory.getRDRAM();
    s_watchGs = &m_memory.gs();
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);
    PresentationSettings presentation;

    std::atomic<bool> gameThreadFinished{false};

    // LOCAL PATCH: studio intro (the Twilight Orchard opening, game/intro/studio_intro.mp4) before the game boots, so before
    // its own logos. The window loop below plays it; the game thread waits until it ends or is skipped (any key, controller
    // button or click). Settings [game] studio_intro / PS2X_STUDIO_INTRO (see ps2_intro_video.h).
    std::atomic<bool> introDone{true};
    std::unique_ptr<ps2x::intro::Video> intro;
    {
        const std::string introFile = ps2x::intro::configuredFile();
        if (!introFile.empty())
            intro = ps2x::intro::Video::open(introFile);
        if (intro)
            introDone.store(false, std::memory_order_release);
    }

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        ps2x::sysstats::startProfilerForCurrentThread("GameThread"); // only with PS2X_PROFILE
        ps2x::sysstats::raiseCurrentThreadPriority("GameThread");
        while (!introDone.load(std::memory_order_acquire) && !isStopRequested())
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        try
        {
            if (ps2x::pgs::replaying())
                ps2x::pgs::replayRun([this]() { return isStopRequested(); });
            else
            {
                m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
                m_eeScheduler->run();
            }
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
            if (!isStopRequested())
                g_ps2ExitCode.store(2);
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
            if (!isStopRequested())
                g_ps2ExitCode.store(2);
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    struct IntroPlayback
    {
        Texture2D texture{};
        Sound sound{};
        bool hasSound = false;
        bool started = false;
        bool shown = false;
        std::chrono::steady_clock::time_point start{};
        std::vector<uint8_t> rgba;
    } introPlayback;
    const auto finishIntro = [&]()
    {
        if (introPlayback.hasSound)
        {
            StopSound(introPlayback.sound);
            UnloadSound(introPlayback.sound);
        }
        if (introPlayback.started)
            UnloadTexture(introPlayback.texture);
        introPlayback = IntroPlayback{};
        intro.reset();
        introDone.store(true, std::memory_order_release);
    };

    uint64_t tick = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        if (!introDone.load(std::memory_order_acquire) && intro)
        {
            presentation.apply(frameTex); // window mode (fullscreen / borderless), vsync: as the game will have them
            IntroPlayback &ip = introPlayback;
            if (!ip.started)
            {
                Image black = GenImageColor(static_cast<int>(intro->width()), static_cast<int>(intro->height()), BLACK);
                ip.texture = LoadTextureFromImage(black);
                UnloadImage(black);
                SetTextureFilter(ip.texture, TEXTURE_FILTER_BILINEAR);
                if (!intro->audio().empty() && IsAudioDeviceReady())
                {
                    Wave wave{};
                    wave.frameCount = static_cast<unsigned int>(intro->audio().size() / 2u);
                    wave.sampleRate = 48000;
                    wave.sampleSize = 16;
                    wave.channels = 2;
                    wave.data = const_cast<int16_t *>(intro->audio().data()); // copied by LoadSoundFromWave
                    ip.sound = LoadSoundFromWave(wave);
                    ip.hasSound = true;
                    PlaySound(ip.sound);
                }
                ip.start = std::chrono::steady_clock::now();
                ip.started = true;
            }
            const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - ip.start).count();
            bool finished = false;
            if (intro->pictureAt(t, ip.rgba, finished) && ip.rgba.size() >= static_cast<size_t>(intro->width()) * intro->height() * 4u)
            {
                UpdateTexture(ip.texture, ip.rgba.data());
                ip.shown = true;
            }
            bool skip = GetKeyPressed() != 0 || IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
            for (int pad = 0; pad < 4 && !skip; ++pad)
                if (IsGamepadAvailable(pad))
                    for (int button = GAMEPAD_BUTTON_LEFT_FACE_UP; button <= GAMEPAD_BUTTON_RIGHT_THUMB && !skip; ++button)
                        skip = IsGamepadButtonPressed(pad, button);
            BeginDrawing();
            ClearBackground(BLACK);
            if (ip.shown)
            {
                // The whole video, as large as the window allows, centred (black bars where the shapes differ).
                const float sw = static_cast<float>(GetScreenWidth()), sh = static_cast<float>(GetScreenHeight());
                const float vw = static_cast<float>(intro->width()), vh = static_cast<float>(intro->height());
                const float scale = std::min(sw / vw, sh / vh);
                DrawTexturePro(ip.texture, Rectangle{0.0f, 0.0f, vw, vh},
                               Rectangle{(sw - vw * scale) * 0.5f, (sh - vh * scale) * 0.5f, vw * scale, vh * scale},
                               Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            }
            EndDrawing();
            if (skip || finished || t > intro->seconds() + 1.0 || WindowShouldClose())
            {
                std::fprintf(stderr, "[intro] %s after %.1f s\n", skip ? "skipped" : "finished", t);
                finishIntro();
            }
            continue;
        }
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

            }
        });
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        UploadFrame(frameTex, this, presentWidth, presentHeight);

        // LOCAL PATCH: Vulkan renderer: the window is drawn when a new picture came (or every 16 ms for the menu, the
        // statistics and a resize). It used to redraw the same picture up to 480 times a second, every post effect
        // included, and took that GPU time from the game.
        static uint64_t s_drawnPictures = ~0ull;
        static auto s_drawnAt = WindowSplit::clock::now();
        const auto drawStart = WindowSplit::clock::now();
        const bool redraw = !ps2x::pgs::active() || s_windowSplit.pictures != s_drawnPictures || IsWindowResized() ||
                            WindowSplit::ms(s_drawnAt, drawStart) >= 33.0 || ps2x::settings::inputBlocked() ||
                            IsKeyPressed(KEY_F1) || IsKeyPressed(KEY_F2) || // read while drawing (advanced menu, debug panel)
                            (ps2x::ingame::isOpen() && WindowSplit::ms(s_drawnAt, drawStart) >= 16.0);
        if (!redraw)
        {
            const auto waitStart = WindowSplit::clock::now();
            ps2x::pgs::waitFrame(2.0);
            if (WindowSplit::ms(waitStart, WindowSplit::clock::now()) < 0.3) // one is ready but paced for the next vblank
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            PollInputEvents(); // EndDrawing does it otherwise
        }
        else
        {
        s_drawnPictures = s_windowSplit.pictures;
        s_drawnAt = drawStart;
        presentation.apply(frameTex);
        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        // A PS2 picture fills a 4:3 TV whatever the size of its frame buffer.
        // 16:9 and 21:9 show the picture a game override widened (PS2X_WIDESCREEN) at that shape;
        // a 2D screen it did not widen (menu, map, movie) stays 4:3 when the HUD is laid out (ps2x::hud).
        float dstWidth = screenWidth;
        float dstHeight = screenHeight;
        // LOCAL PATCH: 32:9 and auto (ultrawide); the shape is the one the camera was widened to (ps2xWidescreenShape).
        const bool wide = (presentation.aspect == "16:9" || presentation.aspect == "21:9" || presentation.aspect == "32:9" ||
                           presentation.aspect == "auto") &&
                          !ps2x::hud::pillarbox();
        {
            // LOCAL PATCH: PS2X_WIDESCREEN_LOG=1 prints each change between the wide and the 4:3 picture.
            static const bool s_log = std::getenv("PS2X_WIDESCREEN_LOG") != nullptr;
            static int s_wide = -1;
            if (s_log && s_wide != static_cast<int>(wide))
                std::fprintf(stderr, "[widescreen] picture %s\n", wide ? "wide" : "4:3");
            s_wide = static_cast<int>(wide);
        }
        extern double ps2xWidescreenShape();
        const float shape = !wide && presentation.aspect != "stretch" ? 4.0f / 3.0f
                            : wide                                    ? static_cast<float>(ps2xWidescreenShape())
                                                                      : 0.0f;
        if (shape > 0.0f)
        {
            dstWidth = std::min(screenWidth, screenHeight * shape);
            dstHeight = dstWidth / shape;
        }
        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
        const Rectangle dstRect{
            (screenWidth - dstWidth) * 0.5f,
            (screenHeight - dstHeight) * 0.5f,
            dstWidth,
            dstHeight};
        presentation.drawFrame(frameTex, srcRect, dstRect);
        presentation.drawFps(dstRect);
        if (const float dim = ps2x::ingame::dimAmount(); dim > 0.0f) // the game dimmed behind the in-game menu
            DrawRectangle(0, 0, GetScreenWidth(), GetScreenHeight(), Fade(BLACK, dim));
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        // LOCAL DEBUG: PS2X_LIVE=<dir> (Kernel/Stubs/Pad.cpp): the window as shown, on request.
        {
            static const char *s_live = std::getenv("PS2X_LIVE");
            static uint32_t s_look = 0u;
            if (s_live && (++s_look & 7u) == 0u && std::remove((std::string(s_live) + "/shot.req").c_str()) == 0)
            {
                s_windowSplit.photo = true;
                Image shot = LoadImageFromScreen();
                ExportImage(shot, (std::string(s_live) + "/novo.png").c_str());
                UnloadImage(shot);
                std::rename((std::string(s_live) + "/novo.png").c_str(), (std::string(s_live) + "/shot.png").c_str());
            }
        }
        // LOCAL PATCH: PS2X_WINDOW_SHOT_DIR saves the window as shown (post effects included) at the vsyncs the frame
        // dump uses (PS2X_FRAME_DUMP_FROM / _INTERVAL / _MAX), as win_t<vsync>.png: the frame dumps are taken before the
        // window's shader.
        {
            static const char *s_shotDir = std::getenv("PS2X_WINDOW_SHOT_DIR");
            if (s_shotDir && *s_shotDir && m_eeScheduler)
            {
                static uint64_t s_next = []() { const char *v = std::getenv("PS2X_FRAME_DUMP_FROM"); return v ? std::strtoull(v, nullptr, 10) : 0ull; }();
                static const uint64_t s_step = []() { const char *v = std::getenv("PS2X_FRAME_DUMP_INTERVAL"); return std::max<uint64_t>(1, v ? std::strtoull(v, nullptr, 10) : 1ull); }();
                static int s_left = []() { const char *v = std::getenv("PS2X_FRAME_DUMP_MAX"); return v ? std::atoi(v) : 16; }();
                const uint64_t tick = m_eeScheduler->currentVSyncTick();
                if (s_left > 0 && tick >= s_next)
                {
                    Image shot = LoadImageFromScreen();
                    const std::string file = std::string(s_shotDir) + "/win_t" + std::to_string(s_next) + ".png";
                    ExportImage(shot, file.c_str());
                    UnloadImage(shot);
                    // PS2X_WINDOW_SHOT_EFFECTS=1: the same frame again with no effect (fx_t<vsync>_sem.png) and with one
                    // effect at a time (fx_t<vsync>_<effect>.png), 720 pixels high whatever the window, for the launcher's
                    // with/without pictures. Effects that need the depth picture (AO, depth of field) need one of them on
                    // in the settings so it is made.
                    static const bool s_effects = std::getenv("PS2X_WINDOW_SHOT_EFFECTS") != nullptr;
                    if (s_effects)
                    {
                        auto &p = presentation;
                        const auto saved = std::make_tuple(p.antialias, p.sharpen, p.bloom, p.rays, p.vibrance, p.ao, p.aoMode, p.dof,
                                                           p.lutMode, p.lutStrength);
                        // Each effect alone at 25 / 50 / 75 / 100 % of its setting (PS2X_WINDOW_SHOT_EFFECTS=1), plus none.
                        struct Effect
                        {
                            const char *name;
                            void (*set)(decltype(presentation) &, float);
                        };
                        static const Effect kEffects[] = {
                            {"gtao", [](decltype(presentation) &q, float v) { q.ao = v * q.kMaxAo; q.aoMode = 1; }},
                            {"bloom", [](decltype(presentation) &q, float v) { q.bloom = v * q.kMaxBloom; }},
                            {"sunrays", [](decltype(presentation) &q, float v) { q.rays = v * q.kMaxRays; }},
                            {"vibrance", [](decltype(presentation) &q, float v) { q.vibrance = v * q.kMaxVibrance; }},
                            {"dof", [](decltype(presentation) &q, float v) { q.dof = v * q.kMaxDof; }},
                            {"altimit", [](decltype(presentation) &q, float v) { q.lutMode = 1; q.lutStrength = v; }},
                            {"crepusculo", [](decltype(presentation) &q, float v) { q.lutMode = 2; q.lutStrength = v; }},
                            {"cinema", [](decltype(presentation) &q, float v) { q.lutMode = 3; q.lutStrength = v; }},
                            {"sharpen", [](decltype(presentation) &q, float v) { q.sharpen = v * q.kMaxSharpen; }},
                            {"fxaa", [](decltype(presentation) &q, float v) { q.antialias = v >= 1.0f; }},
                        };
                        static RenderTexture2D s_target{};
                        const float shape = dstRect.height > 0.0f ? dstRect.width / dstRect.height : 4.0f / 3.0f; // as presented
                        const int outW = static_cast<int>(720.0f * shape + 0.5f) & ~1;
                        if (s_target.id == 0 || s_target.texture.width != outW)
                        {
                            if (s_target.id != 0)
                                UnloadRenderTexture(s_target);
                            s_target = LoadRenderTexture(outW, 720);
                        }
                        const Rectangle outRect{0.0f, 0.0f, static_cast<float>(outW), 720.0f};
                        const auto shoot = [&](const std::string &name, const Effect *effect, float level)
                        {
                            p.antialias = false;
                            p.sharpen = p.bloom = p.rays = p.vibrance = p.ao = p.dof = p.lutStrength = 0.0f;
                            p.lutMode = 0;
                            if (effect)
                                effect->set(p, level);
                            BeginTextureMode(s_target);
                            ClearBackground(BLACK);
                            p.drawFrame(frameTex, srcRect, outRect);
                            EndTextureMode();
                            Image fx = LoadImageFromTexture(s_target.texture);
                            ImageFlipVertical(&fx);
                            ExportImage(fx, (std::string(s_shotDir) + "/fx_t" + std::to_string(s_next) + "_" + name + ".png").c_str());
                            UnloadImage(fx);
                        };
                        shoot("sem", nullptr, 0.0f);
                        for (const Effect &effect : kEffects)
                            for (int pct : {25, 50, 75, 100})
                                if (std::strcmp(effect.name, "fxaa") != 0 || pct == 100)
                                    shoot(std::string(effect.name) + "_" + std::to_string(pct), &effect, pct / 100.0f);
                        std::tie(p.antialias, p.sharpen, p.bloom, p.rays, p.vibrance, p.ao, p.aoMode, p.dof, p.lutMode, p.lutStrength) = saved;
                    }
                    s_next += s_step;
                    --s_left;
                }
            }
        }
        const auto swapStart = WindowSplit::clock::now();
        s_windowSplit.draw.add(WindowSplit::ms(drawStart, swapStart));
        EndDrawing();
        s_windowSplit.swap.add(WindowSplit::ms(swapStart, WindowSplit::clock::now()));
        s_windowSplit.loop();
        } // redraw
        ps2_stubs::padSampleHostInput(); // LOCAL PATCH: quick taps between the game's pad reads
        PollMarkHotkey(m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u);
        // LOCAL PATCH: Alt+Enter or F11 switches between the chosen full-screen mode (fullscreen / borderless) and a normal,
        // resizable window, at any time (presentation.apply does the switch next frame). In a window the usual minimise /
        // maximise / resize work. Not saved to the file unless the F1 menu saves. Alt+Enter never reaches the game as Start
        // (ps2_pad.cpp).
        {
            static std::string s_fullMode = "borderless";
            const bool alt = IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT);
            if ((alt && (IsKeyPressed(KEY_ENTER) || IsKeyPressed(KEY_KP_ENTER))) || IsKeyPressed(KEY_F11))
            {
                const std::string current = ps2x::settings::get("video", "window");
                if (current != "windowed")
                {
                    s_fullMode = current;
                    ps2x::settings::set("video", "window", "windowed");
                }
                else
                    ps2x::settings::set("video", "window", s_fullMode);
                std::fprintf(stderr, "[window] %s\n", ps2x::settings::get("video", "window").c_str());
            }
        }
        // LOCAL PATCH: the in-game menu (ps2_ingame_menu.h). F1 opens and closes it, Select+Start on a controller opens it
        // (the page closes it with Start / Circle / Resume). The game is paused while it is open.
        {
            void *hwnd = GetWindowHandle();
            bool combo = false;
            for (int pad = 0; pad < 4 && !combo; ++pad)
                if (IsGamepadAvailable(pad))
                    combo = (IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_MIDDLE_RIGHT) && IsGamepadButtonDown(pad, GAMEPAD_BUTTON_MIDDLE_LEFT)) ||
                            (IsGamepadButtonPressed(pad, GAMEPAD_BUTTON_MIDDLE_LEFT) && IsGamepadButtonDown(pad, GAMEPAD_BUTTON_MIDDLE_RIGHT));
            const bool shift = IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT);
            if (IsKeyPressed(KEY_F1) && !shift)
            {
                if (ps2x::ingame::isOpen())
                    ps2x::ingame::close();
                else
                    ps2x::ingame::open(hwnd);
            }
            else if (combo && !ps2x::ingame::isOpen())
                ps2x::ingame::open(hwnd);
            // Test aid: PS2X_MENU_TEST_OPEN=<n> opens the menu once, n presented frames after start.
            static const long s_menuTestOpen = []() { const char *v = std::getenv("PS2X_MENU_TEST_OPEN"); return v ? std::atol(v) : 0L; }();
            static long s_menuFrames = 0;
            if (s_menuTestOpen > 0 && ++s_menuFrames == s_menuTestOpen && !ps2x::ingame::isOpen())
                ps2x::ingame::open(hwnd);
            {
                static bool s_vu0SelfTestDone = false;
                if (!s_vu0SelfTestDone && std::getenv("PS2X_VU0_NATIVE_SELFTEST"))
                {
                    s_vu0SelfTestDone = true;
                    vu0NativeSelfTest(*this);
                }
            }
            // LOCAL PATCH: F9 read here too. CaptureOnHotkey runs where raylib's key state is not polled (the Vulkan
            // presenter), so F9 never reached it there; arming the trace tick is what PS2X_VU1_RECORD_ON_F9 waits for.
            if (IsKeyPressed(KEY_F9))
            {
                extern std::atomic<long long> g_ps2CaptureTraceTick;
                static long long s_f9Count = 0;
                g_ps2CaptureTraceTick.store(1000000000ll + (++s_f9Count), std::memory_order_relaxed);
                std::fprintf(stderr, "[F9] pressed (main loop)\n");
            }
            // LOCAL PATCH: mouse camera. While the window has the focus and the F1 menu is shut, the pointer is captured and
            // its movement becomes the pad's right stick (Pad.cpp adds it to I J K L). F10 switches it on and off; the
            // [input] mouse_look and mouse_sensitivity settings are the defaults.
            {
                static int s_override = -1; // -1: follow the setting, 0 / 1: F10 chose
                static bool s_captured = false;
                static float s_x = 0.0f, s_y = 0.0f;
                if (IsKeyPressed(KEY_F10))
                {
                    const bool now = s_override >= 0 ? s_override != 0 : ps2x::settings::get("input", "mouse_look") != "off";
                    s_override = now ? 0 : 1;
                    std::fprintf(stderr, "[input] mouse camera %s\n", s_override ? "on" : "off");
                }
                const bool enabled = s_override >= 0 ? s_override != 0 : ps2x::settings::get("input", "mouse_look") != "off";
                const bool want = enabled && IsWindowFocused() && !ps2x::ingame::isOpen();
                if (want != s_captured)
                {
                    if (want)
                        DisableCursor();
                    else
                        EnableCursor();
                    s_captured = want;
                }
                if (s_captured)
                {
                    const Vector2 delta = GetMouseDelta();
                    const float sensitivity = static_cast<float>(std::clamp(ps2x::settings::getNumber("input", "mouse_sensitivity"), 10, 400)) / 100.0f;
                    // About 18 pixels of movement per frame is a fully pushed stick at 100 %.
                    s_x = s_x * 0.5f + std::clamp(delta.x / 18.0f * sensitivity, -1.0f, 1.0f) * 0.5f;
                    s_y = s_y * 0.5f + std::clamp(delta.y / 18.0f * sensitivity, -1.0f, 1.0f) * 0.5f;
                }
                else
                {
                    s_x = 0.0f;
                    s_y = 0.0f;
                }
                g_ps2MouseStickX.store(s_x, std::memory_order_relaxed);
                g_ps2MouseStickY.store(s_y, std::memory_order_relaxed);
                g_ps2MouseLookActive.store(s_captured, std::memory_order_relaxed);
            }
            // LOCAL DEBUG: a frozen game leaves its reason in the log. When the game's own buffer swaps (sceGsSwapDBuff) stop
            // for 4 seconds outside the menu, every EE thread is listed once with its pc, ra and what it waits for, with the
            // semaphores and event flags, so the stuck wait can be named.
            {
                static uint64_t s_lastSwaps = ~0ull;
                static auto s_lastChange = std::chrono::steady_clock::now();
                static bool s_reported = false;
                const uint64_t swaps = g_ps2SwapCount.load(std::memory_order_relaxed);
                const auto now = std::chrono::steady_clock::now();
                if (swaps != s_lastSwaps || ps2x::ingame::isOpen())
                {
                    s_lastSwaps = swaps;
                    s_lastChange = now;
                    s_reported = false;
                }
                else if (!s_reported && m_eeScheduler && g_ps2StageDetected.load(std::memory_order_relaxed) &&
                         std::chrono::duration<double>(now - s_lastChange).count() > 4.0)
                {
                    s_reported = true;
                    const EeKernelSnapshot snapshot = m_eeScheduler->snapshot();
                    std::fprintf(stderr, "[freeze] no game frame for 4 s (swaps=%llu), EE thread %d running\n",
                                 static_cast<unsigned long long>(swaps), snapshot.runningThreadId);
                    static const char *const status[] = {"running", "ready", "waiting", "waiting+suspended", "suspended", "dormant"};
                    static const char *const reason[] = {"-", "sleep", "semaphore", "event flag", "vsync", "external", "mpeg"};
                    for (const EeThreadSnapshot &thread : snapshot.threads)
                    {
                        if (thread.status == EeThreadStatus::Dormant)
                            continue;
                        std::fprintf(stderr, "[freeze]   thread %d: %s on %s #%d, pc=0x%08x ra=0x%08x entry=0x%08x prio=%d\n", thread.id,
                                     status[static_cast<int>(thread.status)], reason[static_cast<int>(thread.waitReason)], thread.waitId,
                                     thread.pc, thread.ra, thread.entry, thread.currentPriority);
                    }
                    for (const EeSemaphoreSnapshot &sem : snapshot.semaphores)
                        if (sem.waiters)
                            std::fprintf(stderr, "[freeze]   semaphore %d: count %d/%d, %u waiting\n", sem.id, sem.count, sem.maxCount, sem.waiters);
                    for (const EeEventFlagSnapshot &flag : snapshot.eventFlags)
                        if (flag.waiters)
                            std::fprintf(stderr, "[freeze]   event flag %d: bits 0x%x, %u waiting\n", flag.id, flag.bits, flag.waiters);
                }
            }
            ps2x::ingame::update(hwnd);
            if (m_eeScheduler && m_eeScheduler->paused() != ps2x::ingame::pausesGame())
                m_eeScheduler->setPaused(ps2x::ingame::pausesGame());
            const ps2x::ingame::Request request = ps2x::ingame::takeRequest();
            if (request == ps2x::ingame::Request::Restart)
                ps2x::ingame::relaunchGame();
            if (request != ps2x::ingame::Request::None)
            {
                ps2x::ingame::close();
                if (m_eeScheduler)
                    m_eeScheduler->setPaused(false);
                std::fprintf(stderr, "[menu] %s\n", request == ps2x::ingame::Request::Restart ? "restart" : "quit");
                requestStop();
                break;
            }
        }

        if (WindowShouldClose())
        {
            RUNTIME_LOG("[run] window close requested, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    if (gameThread.joinable())
    {
        gameThread.join();
        // The game thread may have been waiting for the VIF1 thread until it stopped.
        m_memory.shutdownVif1();
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    UnloadTexture(frameTex);
    CloseWindow();

    RUNTIME_LOG("[run] exiting loop");
}
