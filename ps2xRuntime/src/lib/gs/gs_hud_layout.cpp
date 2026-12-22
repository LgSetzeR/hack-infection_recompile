#include "runtime/gs/gs_hud_layout.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

namespace ps2x::hud
{
    namespace
    {
        enum class Layout
        {
            Off,
            Centre,
            Edges,
        };

        // Written once by enable() at start-up, before the game draws.
        Layout g_layout = Layout::Off;
        float g_factor = 1.0f;
        Rule g_rule{};

        // One vertex write inside the packet: where its X sits and the offset it is relative to.
        struct Vertex
        {
            uint32_t offset;
            uint16_t x;
            uint16_t ofx;
            int32_t sx; // screen position, 12.4 (the HUD mask marks each primitive's own box)
            int32_t sy;
        };

        // The vertices between two PRIM writes, decided together so a quad is never torn apart.
        struct Run
        {
            uint32_t first = 0;
            uint32_t count = 0;
            uint32_t width = 0;
            int32_t x0 = INT32_MAX;   // screen X range, 12.4
            int32_t x1 = INT32_MIN;
            int32_t y0 = INT32_MAX;   // screen Y range, 12.4 (for the trace)
            int32_t y1 = INT32_MIN;
            uint32_t fbp = 0;
            uint32_t tbp = 0;
            uint32_t z0 = UINT32_MAX; // depth range and primitive type (for the trace and the Rule)
            uint32_t z1 = 0;
            uint16_t scissor[4] = {0, 2047, 0, 2047}; // SCISSOR when the run began: what of it can reach the frame
            uint8_t prim = 0;
            bool tme = false;
            bool hud = true;
        };

        // A SCISSOR_1/2 write inside the packet (A+D): where its 64-bit value sits.
        struct ScissorWrite
        {
            uint32_t offset;
            uint64_t value;
            uint32_t fbp;
            uint32_t width;
        };

        struct Walker
        {
            GsState state;
            std::vector<Vertex> &vertices;
            std::vector<Run> &runs;
            std::vector<ScissorWrite> &scissors;
            bool open = false;

            void closeRun() { open = false; }

            uint16_t lastY = 0;
            uint8_t primType = 0;
            void vertex(uint32_t offset, uint16_t x, uint32_t z)
            {
                const uint32_t ctx = (state.prmodeCont ? state.primCtxt : state.prmodeCtxt) ? 1u : 0u;
                if (!open)
                {
                    Run run;
                    run.first = static_cast<uint32_t>(vertices.size());
                    run.width = state.width[ctx];
                    run.fbp = state.fbp[ctx];
                    run.tbp = state.tbp[ctx];
                    run.tme = state.prmodeCont ? state.primTme : state.prmodeTme;
                    run.prim = primType;
                    std::memcpy(run.scissor, state.scissor[ctx], sizeof(run.scissor));
                    run.hud = run.tme ? run.tbp >= g_rule.minTextureBase : g_rule.untexturedHud;
                    runs.push_back(run);
                    open = true;
                }
                Run &run = runs.back();
                const int32_t screenX = static_cast<int32_t>(x) - static_cast<int32_t>(state.ofx[ctx]);
                const int32_t screenY = static_cast<int32_t>(lastY) - static_cast<int32_t>(state.ofy[ctx]);
                run.x0 = std::min(run.x0, screenX);
                run.x1 = std::max(run.x1, screenX);
                run.y0 = std::min(run.y0, screenY);
                run.y1 = std::max(run.y1, screenY);
                run.z0 = std::min(run.z0, z);
                run.z1 = std::max(run.z1, z);
                if (z < g_rule.minZ || (g_rule.flatHud && run.z0 != run.z1))
                    run.hud = false;
                vertices.push_back({offset, x, state.ofx[ctx], screenX, screenY});
                ++run.count;
            }

            // A register written whole (A+D, REGLIST): `offset` is where its 64-bit value sits.
            void reg(uint8_t address, uint64_t value, uint32_t offset)
            {
                switch (address)
                {
                case 0x00:   // PRIM
                    state.primCtxt = ((value >> 9) & 1u) != 0;
                    state.primTme = ((value >> 4) & 1u) != 0;
                    primType = static_cast<uint8_t>(value & 7u);
                    closeRun();
                    break;
                case 0x06:   // TEX0_1
                case 0x07:   // TEX0_2
                    state.tbp[address - 0x06u] = static_cast<uint32_t>(value & 0x3FFFu);
                    break;
                case 0x04:   // XYZF2
                case 0x0C:   // XYZF3
                    lastY = static_cast<uint16_t>(value >> 16);
                    vertex(offset, static_cast<uint16_t>(value), static_cast<uint32_t>((value >> 32) & 0xFFFFFFu));
                    break;
                case 0x05:   // XYZ2
                case 0x0D:   // XYZ3
                    lastY = static_cast<uint16_t>(value >> 16);
                    vertex(offset, static_cast<uint16_t>(value), static_cast<uint32_t>(value >> 32));
                    break;
                case 0x40:   // SCISSOR_1
                case 0x41:   // SCISSOR_2
                    scissors.push_back({offset, value, state.fbp[address - 0x40u], state.width[address - 0x40u]});
                    state.scissor[address - 0x40u][0] = static_cast<uint16_t>(value & 0x7FFu);
                    state.scissor[address - 0x40u][1] = static_cast<uint16_t>((value >> 16) & 0x7FFu);
                    state.scissor[address - 0x40u][2] = static_cast<uint16_t>((value >> 32) & 0x7FFu);
                    state.scissor[address - 0x40u][3] = static_cast<uint16_t>((value >> 48) & 0x7FFu);
                    break;
                case 0x18:   // XYOFFSET_1
                case 0x19:   // XYOFFSET_2
                    state.ofx[address - 0x18u] = static_cast<uint16_t>(value);
                    state.ofy[address - 0x18u] = static_cast<uint16_t>(value >> 32);
                    break;
                case 0x1A:   // PRMODECONT
                    state.prmodeCont = (value & 1u) != 0;
                    break;
                case 0x1B:   // PRMODE
                    state.prmodeCtxt = ((value >> 9) & 1u) != 0;
                    state.prmodeTme = ((value >> 4) & 1u) != 0;
                    break;
                case 0x4C:   // FRAME_1
                case 0x4D:   // FRAME_2
                    state.width[address - 0x4Cu] = static_cast<uint32_t>((value >> 16) & 0x3Fu) * 64u;
                    state.fbp[address - 0x4Cu] = static_cast<uint32_t>(value & 0x1FFu);
                    break;
                default:
                    break;
                }
            }

            void packed(uint8_t desc, uint64_t lo, uint64_t hi, uint32_t offset)
            {
                switch (desc)
                {
                case 0x00:
                    reg(0x00, lo & 0x7FFu, offset);
                    break;
                case 0x04:   // XYZF2
                case 0x0C:   // XYZF3
                    lastY = static_cast<uint16_t>(lo >> 32);
                    vertex(offset, static_cast<uint16_t>(lo), static_cast<uint32_t>((hi >> 4) & 0xFFFFFFu));
                    break;
                case 0x05:   // XYZ2
                case 0x0D:   // XYZ3
                    lastY = static_cast<uint16_t>(lo >> 32);
                    vertex(offset, static_cast<uint16_t>(lo), static_cast<uint32_t>(hi));
                    break;
                case 0x0E:   // A+D
                    reg(static_cast<uint8_t>(hi & 0xFFu), lo, offset);
                    break;
                case 0x01:
                case 0x02:
                case 0x03:
                case 0x0A:
                case 0x0F:
                    break;
                default:
                    reg(desc, lo, offset);
                    break;
                }
            }

            void walk(const uint8_t *data, uint32_t sizeBytes)
            {
                const auto load64 = [data](uint32_t offset)
                {
                    uint64_t value;
                    std::memcpy(&value, data + offset, 8);
                    return value;
                };
                uint32_t offset = 0;
                while (offset + 16u <= sizeBytes)
                {
                    const uint64_t tagLo = load64(offset);
                    const uint64_t tagHi = load64(offset + 8u);
                    offset += 16u;
                    const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
                    const uint32_t flg = static_cast<uint32_t>((tagLo >> 58) & 3u);
                    uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
                    if (nreg == 0u)
                        nreg = 16u;
                    if ((tagLo >> 46) & 1u)
                        reg(0x00, (tagLo >> 47) & 0x7FFu, 0);
                    if (flg == 0u)
                    {
                        for (uint32_t loop = 0; loop < nloop; ++loop)
                            for (uint32_t r = 0; r < nreg; ++r)
                            {
                                if (offset + 16u > sizeBytes)
                                    return;
                                packed(static_cast<uint8_t>((tagHi >> (r * 4u)) & 0xFu), load64(offset),
                                       load64(offset + 8u), offset);
                                offset += 16u;
                            }
                    }
                    else if (flg == 1u)
                    {
                        for (uint32_t loop = 0; loop < nloop; ++loop)
                            for (uint32_t r = 0; r < nreg; ++r)
                            {
                                if (offset + 8u > sizeBytes)
                                    return;
                                reg(static_cast<uint8_t>((tagHi >> (r * 4u)) & 0xFu), load64(offset), offset);
                                offset += 8u;
                            }
                        if ((nloop * nreg) & 1u)
                            offset += 8u;
                    }
                    else
                    {
                        offset += std::min(nloop * 16u, sizeBytes - offset);
                    }
                }
            }
        };

        enum class Anchor
        {
            Left,
            Centre,
            Right,
        };

        // Where screen X (pixels, frame of width w) goes in the squeezed HUD.
        float mapX(float x, float w, Anchor anchor)
        {
            const float k = g_factor;
            switch (anchor)
            {
            case Anchor::Left:
                return x * k;
            case Anchor::Right:
                return w - (w - x) * k;
            default:
                return w * 0.5f + (x - w * 0.5f) * k;
            }
        }

        // Per frame buffer (FBP), the last vsync + 1 with a scene packet drawing into it (0 = never).
        // The HUD over it is squeezed, and the frame is shown wide, only while it has a scene.
        constexpr uint64_t kSceneTicks = 4;
        std::array<std::atomic<uint64_t>, 512> g_sceneTick{};
        std::atomic<bool> g_sceneShown{true};

        bool sceneRecent(uint32_t fbp, uint64_t tick)
        {
            const uint64_t mark = g_sceneTick[fbp & 511u].load(std::memory_order_relaxed);
            return mark != 0 && tick + 1 - mark <= kSceneTicks;
        }

        // Last vsync with a menu-sized panel on the HUD path: the edges layout centres everything
        // for a few vsyncs after one, so a menu is never split between the two sides.
        uint64_t g_lastPanelTick = 0;
        bool g_seenPanel = false;
        constexpr uint64_t kPanelHoldTicks = 4;

        // LOCAL PATCH: 2D screens (forceNarrow: title menus, desktop). PS2X_WIDESCREEN_2D picks how they fill 16:9:
        // "ui" (default): shown wide, the background stretched and the UI kept in proportion (pieces left of the middle
        // pinned to the left edge, the others to the right; everything centred while a panel is up); "pillarbox": 4:3
        // between bars; "stretch": everything stretched.
        enum class Screen2D
        {
            Ui,
            Pillarbox,
            Stretch,
        };
        Screen2D g_screen2d = Screen2D::Ui;
        std::atomic<bool> g_forceNarrowFlag{false};
        std::atomic<bool> g_desktopFlag{false};
        std::atomic<bool> g_loginFlag{false};
        // The World login (frame 512 x 448): the copyright line under it (the (c) mark and the text are separate
        // pieces either side of the middle) stays together in the middle; "ver." at its right end stays right.
        constexpr int32_t kLoginFooterTop = 410 * 16;
        constexpr float kLoginFooterRight = 0.8f;
        // The desktop (frame 512 x 448): its left column of icons ends at x 67, the page title sits above y 64 and the
        // taskbar below y 425. Those pieces go to the left edge; the rest is centred.
        constexpr float kDesktopColumnRight = 72.0f / 512.0f;
        constexpr int32_t kDesktopHeaderBottom = 64 * 16;
        constexpr int32_t kDesktopFooterTop = 425 * 16;
        std::atomic<uint64_t> g_movieTick{0}; // vsync + 1 of the last movie frame decoded (0 = none)
        std::atomic<uint64_t> g_swapTick{0};  // vsync of the last display swap
        constexpr uint64_t kMovieTicks = 20;
        std::atomic<uint64_t> g_centredTick{0}; // vsync + 1 of the last noteCentredScreen (0 = none)
        bool centredRecent(uint64_t tick)
        {
            const uint64_t mark = g_centredTick.load(std::memory_order_relaxed);
            return mark != 0 && tick + 1 - std::min(mark, tick + 1) <= 4;
        }
        bool movieRecent(uint64_t tick)
        {
            const uint64_t mark = g_movieTick.load(std::memory_order_relaxed);
            return mark != 0 && tick + 1 - std::min(mark, tick + 1) <= kMovieTicks;
        }
        // A textured piece at least this wide (fraction of the frame) is background: it stretches with the picture
        // (title: the rock bands and scan strips span the frame; the logo is 0.63 and the DATALOAD panel 0.76 wide).
        constexpr float kBackgroundWidth = 0.8f;
        // A piece of UI at least panelWidth wide whose middle is this close to the frame's middle is a panel (DATALOAD
        // list): while one is up, all the UI is centred as one 4:3 block. A wide piece off to one side (the title
        // logo) keeps the edges layout.
        constexpr float kPanelCentreSlack = 0.08f;
    }

    namespace
    {
        // HUD mask (post effects): cells of 4 x 4 pixels over a frame up to 1024 x 512, per frame buffer being drawn.
        constexpr uint32_t kMaskCell = 4, kMaskW = 256, kMaskH = 128;
        Rule g_maskRule{};
        bool g_maskRuleSet = false;
        std::atomic<bool> g_maskWanted{false};
        std::mutex g_maskMutex;
        struct MaskBuffer
        {
            uint32_t fbp = UINT32_MAX;
            uint32_t width = 0, height = 0; // frame pixels the HUD reached
            std::vector<uint8_t> cells = std::vector<uint8_t>(size_t(kMaskW) * kMaskH);
        };
        std::array<MaskBuffer, 4> g_maskBuffers;
        std::vector<uint8_t> g_maskShown;
        uint32_t g_maskShownW = 0, g_maskShownH = 0, g_maskSerial = 0;
    }

    void setMaskRule(const Rule &rule)
    {
        g_maskRule = rule;
        g_maskRuleSet = true;
    }

    void setMaskWanted(bool wanted)
    {
        g_maskWanted.store(wanted, std::memory_order_relaxed);
    }

    bool maskWanted()
    {
        return g_maskRuleSet && g_maskWanted.load(std::memory_order_relaxed);
    }

    void collectMask(uint8_t path, const uint8_t *data, uint32_t sizeBytes, const GsState &state)
    {
        if (!maskWanted() || path > 7u)
            return;
        if ((g_maskRule.scenePathMask >> path) & 1u)
        {
            const bool ctx = state.prmodeCont ? state.primCtxt : state.prmodeCtxt;
            g_sceneTick[state.fbp[ctx ? 1 : 0] & 511u].store(state.tick + 1, std::memory_order_relaxed);
            return;
        }
        if (!((g_maskRule.pathMask >> path) & 1u))
            return;
        thread_local std::vector<Vertex> vertices;
        thread_local std::vector<Run> runs;
        thread_local std::vector<ScissorWrite> scissors;
        vertices.clear();
        runs.clear();
        scissors.clear();
        const Rule saved = g_rule; // the walker reads g_rule (minZ, texture base) while it classifies
        g_rule = g_maskRule;
        Walker walker{state, vertices, runs, scissors};
        walker.walk(data, sizeBytes);
        g_rule = saved;
        std::lock_guard<std::mutex> lock(g_maskMutex);
        for (const Run &run : runs)
        {
            if (!run.hud || run.count == 0u || run.width == 0u || !sceneRecent(run.fbp, state.tick))
                continue;
            const int32_t w16 = static_cast<int32_t>(run.width) * 16;
            if (run.x0 <= 4 * 16 && run.x1 >= w16 - 4 * 16)
                continue; // a fade or a band across the whole frame is not HUD
            MaskBuffer *buffer = nullptr;
            for (MaskBuffer &b : g_maskBuffers)
                if (b.fbp == run.fbp)
                    buffer = &b;
            if (!buffer)
            {
                buffer = &g_maskBuffers[0];
                for (MaskBuffer &b : g_maskBuffers)
                    if (b.fbp == UINT32_MAX)
                    {
                        buffer = &b;
                        break;
                    }
                buffer->fbp = run.fbp;
                std::fill(buffer->cells.begin(), buffer->cells.end(), 0);
            }
            buffer->width = std::max(buffer->width, run.width);
            // Each primitive marks its own box (a run of sprites can be labels spread over the whole frame: the run's
            // box turned the post effects off over half of it), and only what the SCISSOR lets through (the field
            // minimap draws tiles far wider than its window and lets the scissor cut them).
            const auto mark = [&](int32_t ax0, int32_t ax1, int32_t ay0, int32_t ay1)
            {
                const int32_t x0 = std::max({ax0 / 16, 0, static_cast<int32_t>(run.scissor[0])});
                const int32_t x1 = std::min({ax1 / 16, static_cast<int32_t>(kMaskW * kMaskCell) - 1, static_cast<int32_t>(run.scissor[1])});
                const int32_t y0 = std::max({ay0 / 16, 0, static_cast<int32_t>(run.scissor[2])});
                const int32_t y1 = std::min({ay1 / 16, static_cast<int32_t>(kMaskH * kMaskCell) - 1, static_cast<int32_t>(run.scissor[3])});
                if (x0 > x1 || y0 > y1)
                    return;
                for (int32_t cy = y0 / static_cast<int32_t>(kMaskCell); cy <= y1 / static_cast<int32_t>(kMaskCell); ++cy)
                    for (int32_t cx = x0 / static_cast<int32_t>(kMaskCell); cx <= x1 / static_cast<int32_t>(kMaskCell); ++cx)
                        buffer->cells[size_t(cy) * kMaskW + cx] = 1;
                buffer->height = std::max<uint32_t>(buffer->height, static_cast<uint32_t>(y1 + 1));
            };
            const auto markVertices = [&](std::initializer_list<uint32_t> indices)
            {
                int32_t ax0 = INT32_MAX, ax1 = INT32_MIN, ay0 = INT32_MAX, ay1 = INT32_MIN;
                for (uint32_t index : indices)
                {
                    const Vertex &v = vertices[run.first + index];
                    ax0 = std::min(ax0, v.sx);
                    ax1 = std::max(ax1, v.sx);
                    ay0 = std::min(ay0, v.sy);
                    ay1 = std::max(ay1, v.sy);
                }
                mark(ax0, ax1, ay0, ay1);
            };
            const uint32_t n = run.count;
            switch (run.prim)
            {
            case 0: // points
                for (uint32_t i = 0; i < n; ++i)
                    markVertices({i});
                break;
            case 1: // lines
            case 6: // sprites
                for (uint32_t i = 0; i + 1u < n; i += 2u)
                    markVertices({i, i + 1u});
                break;
            case 2: // line strip
                for (uint32_t i = 0; i + 1u < n; ++i)
                    markVertices({i, i + 1u});
                break;
            case 3: // triangles
                for (uint32_t i = 0; i + 2u < n; i += 3u)
                    markVertices({i, i + 1u, i + 2u});
                break;
            case 4: // triangle strip
                for (uint32_t i = 0; i + 2u < n; ++i)
                    markVertices({i, i + 1u, i + 2u});
                break;
            case 5: // triangle fan
                for (uint32_t i = 1; i + 1u < n; ++i)
                    markVertices({0u, i, i + 1u});
                break;
            default:
                mark(run.x0, run.x1, run.y0, run.y1);
                break;
            }
        }
    }

    bool takeMask(uint32_t &serial, std::vector<uint8_t> &out, uint32_t &width, uint32_t &height)
    {
        std::lock_guard<std::mutex> lock(g_maskMutex);
        if (serial == g_maskSerial || g_maskShown.empty())
            return false;
        serial = g_maskSerial;
        out = g_maskShown;
        width = g_maskShownW;
        height = g_maskShownH;
        return true;
    }

    void enable(float factor, const Rule &rule)
    {
        const char *value = std::getenv("PS2X_WIDESCREEN_HUD");
        const std::string mode = value ? value : "";
        g_rule = rule;
        g_factor = factor;
        g_layout = (mode == "stretch" || mode == "off" || !(factor > 0.0f && factor < 1.0f)) ? Layout::Off
                   : mode == "edges"                                                         ? Layout::Edges
                                                                                             : Layout::Centre;
        const char *v2d = std::getenv("PS2X_WIDESCREEN_2D");
        const std::string mode2d = v2d ? v2d : "";
        g_screen2d = mode2d == "pillarbox" ? Screen2D::Pillarbox : mode2d == "stretch" ? Screen2D::Stretch : Screen2D::Ui;
        std::fprintf(stderr, "[hud] widescreen 2D screens: %s\n",
                     g_screen2d == Screen2D::Ui ? "background stretched, UI in proportion" : mode2d.c_str());
        std::fprintf(stderr, "[hud] widescreen HUD: %s, x%.3f\n",
                     g_layout == Layout::Off ? "stretched" : g_layout == Layout::Edges ? "edges" : "centred", factor);
    }

    bool active()
    {
        return g_layout != Layout::Off || (g_factor > 0.0f && g_factor < 1.0f);
    }

    void noteCentredScreen(uint64_t tick)
    {
        g_centredTick.store(tick + 1, std::memory_order_relaxed);
    }

    void noteMovieFrame(uint64_t tick)
    {
        g_movieTick.store(tick + 1, std::memory_order_relaxed);
    }

    void noteSwap(uint32_t displayFbp, uint64_t tick)
    {
        if (maskWanted())
        {
            // The HUD drawn into the buffer now shown is the mask (the whole mask grid: the window maps it over the
            // frame's width in cells); that buffer starts empty for its next frame.
            std::lock_guard<std::mutex> lock(g_maskMutex);
            g_maskShownW = kMaskW;
            g_maskShownH = kMaskH;
            g_maskShown.assign(size_t(kMaskW) * kMaskH, 0);
            for (MaskBuffer &b : g_maskBuffers)
                if (b.fbp == displayFbp)
                {
                    g_maskShown = b.cells;
                    std::fill(b.cells.begin(), b.cells.end(), 0);
                    b.width = b.height = 0;
                }
            ++g_maskSerial;
        }
        if (g_layout == Layout::Off)
            return;
        g_swapTick.store(tick, std::memory_order_relaxed);
        // LOCAL PATCH: also a scene drawn into this buffer at any time since the previous swap (a game running at
        // 15 fps or less takes more than kSceneTicks vsyncs per frame, and its 3D frames flickered to 4:3).
        static uint64_t s_prevSwapTick = 0;
        const uint64_t mark = g_sceneTick[displayFbp & 511u].load(std::memory_order_relaxed);
        const bool scene = sceneRecent(displayFbp, tick) || (mark != 0 && mark > s_prevSwapTick);
        s_prevSwapTick = tick;
        static const bool s_trace = std::getenv("PS2X_WIDESCREEN_HUD_TRACE") != nullptr;
        if (s_trace && scene != g_sceneShown.load(std::memory_order_relaxed))
            std::fprintf(stderr, "[hud] t=%llu shown at %s (fbp %u)\n", static_cast<unsigned long long>(tick),
                         scene ? "wide" : "4:3", displayFbp);
        g_sceneShown.store(scene, std::memory_order_relaxed);
    }

    void forceNarrow(bool narrow)
    {
        g_forceNarrowFlag.store(narrow, std::memory_order_relaxed);
    }

    namespace
    {
        std::atomic<bool> g_flatScreenFlag{false};
    }
    void flatScreen(bool flat)
    {
        g_flatScreenFlag.store(flat, std::memory_order_relaxed);
    }
    bool flatPicture()
    {
        if (g_flatScreenFlag.load(std::memory_order_relaxed))
            return true;
        return g_layout != Layout::Off && g_forceNarrowFlag.load(std::memory_order_relaxed) &&
               !g_sceneShown.load(std::memory_order_relaxed);
    }

    void desktopLayout(bool desktop)
    {
        g_desktopFlag.store(desktop, std::memory_order_relaxed);
    }

    void loginLayout(bool login)
    {
        g_loginFlag.store(login, std::memory_order_relaxed);
    }

    bool pillarbox()
    {
        if (g_layout == Layout::Off)
            return false;
        if (g_forceNarrowFlag.load(std::memory_order_relaxed))
            return g_screen2d == Screen2D::Pillarbox || movieRecent(g_swapTick.load(std::memory_order_relaxed));
        return !g_sceneShown.load(std::memory_order_relaxed);
    }

    // A flat plane facing the camera that fills the 4:3 picture exactly (the mist over the opening's scene, a tint over a
    // cutscene) is part of the 3D scene, so the wider camera left it short of the sides, with a seam on each: widened to
    // fill the picture again. Such planes come alone in a small packet.
    constexpr uint32_t kPlanePacket = 1200u;
    const uint8_t *widenPlanes(const uint8_t *data, uint32_t sizeBytes, const GsState &state, std::vector<uint8_t> &scratch)
    {
        thread_local std::vector<Vertex> vertices;
        thread_local std::vector<Run> runs;
        thread_local std::vector<ScissorWrite> scissors;
        vertices.clear();
        runs.clear();
        scissors.clear();
        Walker walker{state, vertices, runs, scissors};
        walker.walk(data, sizeBytes);
        bool copied = false;
        for (const Run &run : runs)
        {
            const int32_t w16 = static_cast<int32_t>(run.width) * 16, slack = 4 * 16;
            const int32_t h16 = (static_cast<int32_t>(run.scissor[3]) + 1) * 16;
            if (run.count < 4u || w16 == 0 || run.scissor[2] != 0 || h16 < 400 * 16 || run.z1 - run.z0 > 0x100u + (run.z1 >> 10) ||
                run.y0 > slack || run.y1 < h16 - slack || (run.x0 <= slack && run.x1 >= w16 - slack))
                continue;
            const auto widened = [&](int32_t x) { return w16 * 0.5f + (static_cast<float>(x) - w16 * 0.5f) / g_factor; };
            if (widened(run.x0) > slack || widened(run.x1) < w16 - slack)
                continue;
            if (!copied)
            {
                scratch.assign(data, data + sizeBytes);
                copied = true;
            }
            for (uint32_t i = 0; i < run.count; ++i)
            {
                const Vertex &v = vertices[run.first + i];
                const float x = widened(static_cast<int32_t>(v.x) - static_cast<int32_t>(v.ofx)) + static_cast<float>(v.ofx);
                const uint16_t nx = static_cast<uint16_t>(std::clamp(std::round(x), 0.0f, 65535.0f));
                std::memcpy(scratch.data() + v.offset, &nx, 2);
            }
        }
        return copied ? scratch.data() : data;
    }

    const uint8_t *apply(uint8_t path, const uint8_t *data, uint32_t sizeBytes, const GsState &state,
                         std::vector<uint8_t> &scratch)
    {
        const bool plane = path == 1u && sizeBytes <= kPlanePacket && g_factor > 0.0f && g_factor < 1.0f;
        if (g_layout == Layout::Off)
            return plane ? widenPlanes(data, sizeBytes, state, scratch) : data;
        if (path > 7u)
            return data;
        const bool screen2d = g_forceNarrowFlag.load(std::memory_order_relaxed) && g_screen2d != Screen2D::Pillarbox &&
                              !movieRecent(state.tick);
        if (screen2d && g_screen2d == Screen2D::Stretch)
            return data;
        if ((g_rule.scenePathMask >> path) & 1u)
        {
            const bool ctx = state.prmodeCont ? state.primCtxt : state.prmodeCtxt;
            g_sceneTick[state.fbp[ctx ? 1 : 0] & 511u].store(state.tick + 1, std::memory_order_relaxed);
        }
        // PS2X_WIDESCREEN_HUD_TRACE=<first vsync>:<count>[,...]: the runs of each packet in those windows.

        static const auto s_trace = []()

        {

            std::vector<std::pair<uint64_t, uint64_t>> windows;

            const char *value = std::getenv("PS2X_WIDESCREEN_HUD_TRACE");

            while (value && *value)

            {

                unsigned long long first = 0, count = 0;

                if (std::sscanf(value, "%llu:%llu", &first, &count) == 2)

                    windows.emplace_back(first, first + count);

                value = std::strchr(value, ',');

                if (value)

                    ++value;

            }

            return windows;

        }();

        bool traced = false;
        for (const auto &window : s_trace)
            traced = traced || (state.tick >= window.first && state.tick < window.second);
        const bool layoutPath = screen2d || ((g_rule.pathMask >> path) & 1u);
        if (!layoutPath && !traced)
            return plane ? widenPlanes(data, sizeBytes, state, scratch) : data;
        thread_local std::vector<Vertex> vertices;
        thread_local std::vector<Run> runs;
        thread_local std::vector<ScissorWrite> scissors;
        vertices.clear();
        runs.clear();
        scissors.clear();
        Walker walker{state, vertices, runs, scissors};
        walker.walk(data, sizeBytes);
        // Runs that span the whole frame (a fade, a band behind the text) keep covering it.
        const auto fullWidth = [](const Run &run)
        {
            const int32_t width16 = static_cast<int32_t>(run.width) * 16;
            return run.x0 <= 4 * 16 && run.x1 >= width16 - 4 * 16;
        };
        if (screen2d) // a 2D screen: every piece narrower than the background is UI, kept in proportion
            for (Run &run : runs)
                run.hud = !(fullWidth(run) || (run.tme && run.width &&
                                               run.x1 - run.x0 >= static_cast<int32_t>(kBackgroundWidth * static_cast<float>(run.width) * 16.0f)));

        for (const auto &window : s_trace)
        {
            if (state.tick < window.first || state.tick >= window.second || (runs.empty() && scissors.empty()))
                continue;
            std::fprintf(stderr, "[hud] t=%llu path=%u size=%u runs=%zu:", static_cast<unsigned long long>(state.tick),
                         static_cast<uint32_t>(path), sizeBytes, runs.size());
            for (const Run &run : runs)
                std::fprintf(stderr, " %c%u[%.0f..%.0f y%.0f..%.0f f%u t%d w%u p%u z%x..%x]", run.hud ? 'H' : '-', run.count, run.x0 / 16.0f,
                             run.x1 / 16.0f, run.y0 / 16.0f, run.y1 / 16.0f, run.fbp, run.tme ? static_cast<int>(run.tbp) : -1, run.width,
                             static_cast<unsigned>(run.prim), run.z0, run.z1);
            for (const ScissorWrite &sc : scissors)
                std::fprintf(stderr, " S[%u..%u y%u..%u f%u]", unsigned(sc.value & 0x7FFu), unsigned((sc.value >> 16) & 0x7FFu),
                             unsigned((sc.value >> 32) & 0x7FFu), unsigned((sc.value >> 48) & 0x7FFu), sc.fbp);
            std::fprintf(stderr, "\n");
        }
        if (!layoutPath)
            return data; // traced only

        if (screen2d)
        {
            for (const Run &run : runs)
            {
                const float w16 = static_cast<float>(run.width) * 16.0f;
                const float middle = 0.5f * static_cast<float>(run.x0 + run.x1);
                if (run.hud && run.width && run.x1 - run.x0 >= static_cast<int32_t>(g_rule.panelWidth * w16) &&
                    std::fabs(middle - 0.5f * w16) <= kPanelCentreSlack * w16)
                {
                    g_lastPanelTick = state.tick;
                    g_seenPanel = true;
                }
            }
        }
        bool centreAll = !screen2d && g_layout == Layout::Centre;
        const bool centred = screen2d && centredRecent(state.tick);
        const bool desktop = screen2d && !centred && g_desktopFlag.load(std::memory_order_relaxed);
        if (screen2d)
            centreAll = centred || (g_seenPanel && state.tick - g_lastPanelTick <= kPanelHoldTicks);
        else if (!centreAll)
        {
            for (const Run &run : runs)
                if (run.hud && run.width && !fullWidth(run) && sceneRecent(run.fbp, state.tick) &&
                    run.x1 - run.x0 >= static_cast<int32_t>(g_rule.panelWidth * static_cast<float>(run.width) * 16.0f))
                {
                    g_lastPanelTick = state.tick;
                    g_seenPanel = true;
                }
            centreAll = g_seenPanel && state.tick - g_lastPanelTick <= kPanelHoldTicks;
        }

        bool copied = false;
        for (const Run &run : runs)
        {
            if (!run.hud || run.count == 0u || run.width == 0u || fullWidth(run) || (!screen2d && !sceneRecent(run.fbp, state.tick)))
                continue;
            if (!copied)
            {
                scratch.assign(data, data + sizeBytes);
                copied = true;
            }
            const float w = static_cast<float>(run.width);
            // A piece of HUD moves whole to its side of the screen.
            const float centre = (static_cast<float>(run.x0) + static_cast<float>(run.x1)) / 32.0f;
            Anchor anchor = centreAll ? Anchor::Centre : centre < g_rule.edgeSplit * w ? Anchor::Left : Anchor::Right;
            if (screen2d && g_loginFlag.load(std::memory_order_relaxed) && run.y0 >= kLoginFooterTop &&
                static_cast<float>(run.x1) <= kLoginFooterRight * w * 16.0f)
                anchor = Anchor::Centre;
            if (desktop) // fixed: the column, the title and the taskbar left, the rest centred (no panel guessing)
            {
                const bool leftHalf = centre < 0.5f * w;
                // A piece that starts in the column and stays in the left third (an icon, its NEW badge, the cursor).
                const bool column = static_cast<float>(run.x0) <= kDesktopColumnRight * w * 16.0f &&
                                    static_cast<float>(run.x1) <= 0.3f * w * 16.0f;
                const bool title = leftHalf && run.y1 <= kDesktopHeaderBottom;
                const bool taskbar = leftHalf && run.y0 >= kDesktopFooterTop;
                anchor = (column || title || taskbar) ? Anchor::Left : Anchor::Centre;
            }
            for (uint32_t i = 0; i < run.count; ++i)
            {
                const Vertex &v = vertices[run.first + i];
                const float x = (static_cast<float>(v.x) - static_cast<float>(v.ofx)) / 16.0f;
                const float mapped = std::round(mapX(x, w, anchor) * 16.0f) + static_cast<float>(v.ofx);
                const uint16_t nx = static_cast<uint16_t>(std::clamp(mapped, 0.0f, 65535.0f));
                std::memcpy(scratch.data() + v.offset, &nx, 2);
            }
        }
        // A clipping rectangle (SCISSOR) over the scene follows the HUD it clips. The field minimap sets one to its window
        // and then draws map tiles wider than it: with the tiles and the "Default Map" label moved but the rectangle left
        // at its 4:3 place, the label was cut on one side and the tiles spilled past the frame on the other.
        if (!screen2d)
        {
            for (const ScissorWrite &sc : scissors)
            {
                const uint32_t x0 = static_cast<uint32_t>(sc.value & 0x7FFu);
                const uint32_t x1 = static_cast<uint32_t>((sc.value >> 16) & 0x7FFu);
                const uint32_t y0 = static_cast<uint32_t>((sc.value >> 32) & 0x7FFu);
                // Only a window inside the picture: a rectangle from a corner or an edge is a screen effect's work area
                // (a reduced copy of the frame drawn in its top-left corner), which must stay where the effect reads it.
                if (sc.width == 0u || x1 < x0 || x0 <= 4u || y0 <= 4u || x1 + 5u >= sc.width ||
                    !sceneRecent(sc.fbp, state.tick))
                    continue;
                if (!copied)
                {
                    scratch.assign(data, data + sizeBytes);
                    copied = true;
                }
                const float w = static_cast<float>(sc.width);
                const float centre = 0.5f * static_cast<float>(x0 + x1 + 1u);
                const Anchor anchor = centreAll ? Anchor::Centre : centre < g_rule.edgeSplit * w ? Anchor::Left : Anchor::Right;
                const auto map = [&](float x) { return static_cast<uint64_t>(std::clamp(std::lround(mapX(x, w, anchor)), 0L, 2047L)); };
                const uint64_t nx0 = map(static_cast<float>(x0));
                const uint64_t nx1 = std::max<uint64_t>(nx0, map(static_cast<float>(x1 + 1u)) - 1u); // x1 is inclusive
                const uint64_t value = (sc.value & ~0x07FF07FFull) | nx0 | (nx1 << 16);
                std::memcpy(scratch.data() + sc.offset, &value, 8);
            }
        }
        return copied ? scratch.data() : data;
    }
}
