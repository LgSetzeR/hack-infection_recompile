#include "runtime/gs/gs_pgs.h"
#include "runtime/ps2_memory.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"

#include "context.hpp"
#include "device.hpp"
#include "gs_interface.hpp"
#include "thread_id.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

extern std::atomic<bool> g_ps2PostfxDepthWanted;                            // ps2_runtime.cpp
void ps2PostfxPutDepth(const float *depth, uint32_t width, uint32_t height); // ps2_runtime.cpp


// LOCAL: PS2X_RENDERER=pcsx2 hands every entry point below to the PCSX2 GS backend (gs_pcsx2.cpp).
namespace ps2x::pcsx2gs
{
    bool wanted();
    bool active();
    bool exclusive();
    void setRegisters(GSRegisters *regs);
    void gifTransfer(uint32_t path, const uint8_t *data, uint32_t sizeBytes);
    void vsync();
    bool takeFrame(std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height, bool &field);
    void frameStats(uint64_t &produced, uint64_t &dropped, uint64_t &waiting);
    bool readVram(uint8_t *dst, uint32_t sizeBytes);
    bool readLocalToHost(uint8_t *dst, uint32_t byteCount, uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg);
    void resetGs();
    void shutdown();
}
namespace ps2x::pgs
{
    bool readLocalToHost(uint8_t *dst, uint32_t byteCount, uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg)
    {
        return ps2x::pcsx2gs::wanted() && ps2x::pcsx2gs::readLocalToHost(dst, byteCount, bitbltbuf, trxpos, trxreg);
    }

    void resetGs()
    {
        if (ps2x::pcsx2gs::wanted())
            ps2x::pcsx2gs::resetGs();
    }

    namespace
    {
        using namespace Vulkan;
        using namespace ParallelGS;

        // The CPU backend parses the same stream and raises SIGNAL, FINISH and LABEL in CSR,
        // so the backend's own events are not forwarded to the guest.
        struct IgnoreSignals final : SignalInterface
        {
            bool on_signal(uint64_t) override { return false; }
            bool on_finish(uint64_t) override { return false; }
            bool on_label(uint64_t) override { return false; }
        };

        struct Readback
        {
            BufferHandle buffer;
            Fence fence;
            ImageHandle image;
            uint32_t width = 0;
            uint32_t height = 0;
            VkFormat format = VK_FORMAT_UNDEFINED;
            bool field = false;
            bool pending = false;
        };

        struct State
        {
            std::mutex mutex;
            bool started = false;
            bool failed = false;
            Context context;
            Device device;
            GSInterface gs;
            IgnoreSignals signals;
            GSRegisters *regs = nullptr;
            uint32_t scanoutShift = 0;
            uint32_t field = 0;
            Readback ring[3];
            uint32_t next = 0;
            std::vector<uint8_t> frame;
            uint32_t frameWidth = 0;
            uint32_t frameHeight = 0;
            bool frameField = false;
            bool frameFresh = false;
            // LOCAL PATCH: the Z buffer read for the window's ambient occlusion, in flight (readDepthLocked).
            struct DepthRead
            {
                bool pending = false;
                uint64_t timeline = 0;
                uint32_t zbp = 0, zpsm = 0, fbw = 0, width = 0, height = 0;
                size_t offset = 0, size = 0;
            } depthRead;
        };

        // Never destroyed: emulation threads may still send packets while the process exits.
        State &state()
        {
            static State *s = new State;
            return *s;
        }

        // -1 until the first packet starts the backend, then 1 (running) or 0 (failed).
        std::atomic<int> g_started{-1};

        bool wanted()
        {
            static const bool s_wanted = []()
            {
                // Vulkan (paraLLEl-GS) is opt-in: it currently shows green/noisy colours in Shinobi's movies.
                const char *value = std::getenv("PS2X_RENDERER");
                return value && std::strcmp(value, "vulkan") == 0;
            }();
            return s_wanted;
        }

        // PS2X_PGS_SCALE: the scanout is 1, 2 or 4 times the native size (paraLLEl-GS scans out
        // at power-of-two sizes); "aa" draws more samples per pixel at the same size, which
        // smooths edges. A 2x scanout needs 4 samples per pixel and a 4x one 16.
        struct Quality
        {
            SuperSampling samples;
            uint32_t scanoutShift;
            const char *name;
        };

        Quality internalQuality()
        {
            const char *value = std::getenv("PS2X_PGS_SCALE");
            const std::string scale = value ? value : "1";
            if (scale == "1aa")
                return {SuperSampling::X4, 0u, "1x with 4 samples per pixel"};
            if (scale == "2aa")
                return {SuperSampling::X8, 1u, "2x with 8 samples per pixel"};
            const int factor = std::atoi(scale.c_str());
            if (factor >= 4)
                return {SuperSampling::X16, 2u, "4x"};
            if (factor >= 2)
                return {SuperSampling::X4, 1u, "2x"};
            return {SuperSampling::X1, 0u, "1x"};
        }

        // Granite keys its command pools by a per-thread index. Every call is serialised by the
        // state mutex, so all the threads that feed the GS share index 0.
        void registerThread()
        {
            static thread_local bool s_registered = false;
            if (!s_registered)
            {
                Util::register_thread_index(0);
                s_registered = true;
            }
        }

        bool startLocked(State &s)
        {
            registerThread();
            if (s.started)
                return true;
            if (s.failed)
                return false;
            s.failed = true;
            const auto fail = [](const char *why)
            {
                std::fprintf(stderr, "[pgs] %s: the Vulkan renderer is unavailable, using the software renderer\n", why);
                g_started.store(0);
                return false;
            };
            if (!Context::init_loader(nullptr))
                return fail("Vulkan loader init failed");
            s.context.set_num_thread_indices(1);
            if (!s.context.init_instance_and_device(nullptr, 0, nullptr, 0,
                                                    CONTEXT_CREATION_ENABLE_PUSH_DESCRIPTOR_BIT |
                                                        CONTEXT_CREATION_ENABLE_DESCRIPTOR_HEAP_BIT |
                                                        CONTEXT_CREATION_ENABLE_DESCRIPTOR_BUFFER_BIT))
                return fail("Vulkan instance/device init failed");
            s.device.set_context(s.context);
            s.device.init_frame_contexts(4);

            const Quality quality = internalQuality();
            GSOptions options = {};
            options.vram_size = 4u * 1024u * 1024u;
            options.super_sampling = quality.samples;
            options.super_sampled_textures = true;
            s.scanoutShift = quality.scanoutShift;
            if (!s.gs.init(&s.device, options))
                return fail("GSInterface init failed");
            // LOCAL PATCH: settings video.sharp_textures (PS2X_PGS_SHARP_TEXTURES=1): always the finest texture level;
            // video.texture_upscale (PS2X_PGS_TEXTURE_UPSCALE=2/4): edge-directed texture magnification (patched paraLLEl-GS).
            {
                Hacks hacks = {};
                if (const char *sharp = std::getenv("PS2X_PGS_SHARP_TEXTURES"); sharp && sharp[0] == '1')
                {
                    hacks.disable_mipmaps = true;
                    std::fprintf(stderr, "[pgs] sharp textures (no mipmaps)\n");
                }
#ifdef PS2X_PGS_TEXTURE_UPSCALE_PATCH
                if (const char *up = std::getenv("PS2X_PGS_TEXTURE_UPSCALE"); up && (up[0] == '2' || up[0] == '4'))
                {
                    hacks.texture_upscale = static_cast<uint32_t>(up[0] - '0');
                    std::fprintf(stderr, "[pgs] HD texture filter %ux\n", hacks.texture_upscale);
                }
#endif
                s.gs.set_hacks(hacks);
            }
            s.gs.set_signal_interface(&s.signals);

            s.failed = false;
            s.started = true;
            g_started.store(1);
            std::fprintf(stderr, "[pgs] Vulkan renderer (paraLLEl-GS) on %s, internal resolution %s\n",
                         s.device.get_gpu_properties().deviceName, quality.name);
            return true;
        }

        // DISPLAY1/2 as the CRTC reads them. The runtime's sceGs display stubs write the frame
        // buffer's size: DW in pixels with MAGH 0, and DH in lines of the buffer. The CPU backend
        // reads them that way; the CRTC paraLLEl-GS emulates draws such a picture a fifth of a line
        // wide and, in field mode, half as tall. The console counts DW in video clocks (VCK, 2560
        // across an NTSC line) with MAGH+1 clocks per pixel, and in field mode (SMODE2 INT and
        // FFMD) DH in lines of the whole frame, each field showing half of them.
        uint64_t displayForCrtc(uint64_t display, uint64_t smode2)
        {
            constexpr uint32_t kLineClocks = 2560u;
            const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0xFu);
            const uint32_t width = static_cast<uint32_t>((display >> 32) & 0xFFFu) + 1u;
            if (magh == 0u && width <= kLineClocks / 2u)
            {
                // The magnification the console's library picks for that width.
                const uint32_t clocksPerPixel = std::max(1u, std::min(16u, kLineClocks / width));
                const uint64_t dw = static_cast<uint64_t>(width * clocksPerPixel - 1u);
                display &= ~((0xFull << 23) | (0xFFFull << 32));
                display |= (static_cast<uint64_t>(clocksPerPixel - 1u) << 23) | (dw << 32);
            }
            const bool fieldMode = (smode2 & 3u) == 3u;
            const uint32_t height = static_cast<uint32_t>((display >> 44) & 0x7FFu) + 1u;
            if (fieldMode && height <= 256u)
            {
                display &= ~(0x7FFull << 44);
                display |= static_cast<uint64_t>(height * 2u - 1u) << 44;
            }
            return display;
        }

        void copyPrivilegedLocked(State &s)
        {
            const GSRegisters *r = s.regs;
            if (!r)
                return;
            PrivRegisterState &p = s.gs.get_priv_register_state();
            const auto put = [](auto &dst, uint64_t value) { std::memcpy(&dst, &value, sizeof(value)); };
            // NTSC when the game never programmed the CRTC itself.
            constexpr uint64_t kNtscSmode1 = 0x0000000740814504ull;
            put(p.pmode, r->pmode);
            put(p.smode1, r->smode1 ? r->smode1 : kNtscSmode1);
            put(p.smode2, r->smode2);
            put(p.srfsh, r->srfsh);
            put(p.synch1, r->synch1);
            put(p.synch2, r->synch2);
            put(p.syncv, r->syncv);
            put(p.dispfb1, r->dispfb1);
            put(p.display1, displayForCrtc(r->display1, r->smode2));
            put(p.dispfb2, r->dispfb2);
            put(p.display2, displayForCrtc(r->display2, r->smode2));
            put(p.extbuf, r->extbuf);
            put(p.extdata, r->extdata);
            put(p.extwrite, r->extwrite);
            put(p.bgcolor, r->bgcolor);
            put(p.csr, r->csr.load(std::memory_order_relaxed));
            put(p.imr, r->imr);
            put(p.busdir, r->busdir);
            put(p.siglblid, r->siglblid);
        }

        void consumeLocked(State &s, Readback &slot)
        {
            const auto *src = static_cast<const uint32_t *>(s.device.map_host_buffer(*slot.buffer, MEMORY_ACCESS_READ_BIT));
            const size_t count = static_cast<size_t>(slot.width) * slot.height;
            s.frame.resize(count * 4u);
            uint32_t *dst = reinterpret_cast<uint32_t *>(s.frame.data());
            const bool bgra = slot.format == VK_FORMAT_B8G8R8A8_UNORM || slot.format == VK_FORMAT_B8G8R8A8_SRGB;
            // Two plain loops (no per-pixel branch) so the compiler vectorises them: 18 MB a frame at 4x.
            if (bgra)
            {
                for (size_t i = 0; i < count; ++i)
                {
                    const uint32_t pixel = src[i];
                    dst[i] = ((pixel >> 16) & 0xFFu) | (pixel & 0xFF00u) | ((pixel & 0xFFu) << 16) | 0xFF000000u;
                }
            }
            else
            {
                for (size_t i = 0; i < count; ++i)
                    dst[i] = src[i] | 0xFF000000u;
            }
            s.device.unmap_host_buffer(*slot.buffer, MEMORY_ACCESS_READ_BIT);
            s.frameWidth = slot.width;
            s.frameHeight = slot.height;
            s.frameField = slot.field;
            s.frameFresh = true;
            slot.pending = false;
            slot.image.reset();
            slot.fence.reset();
        }

        // Copies the scanout to a host buffer and takes whichever earlier copy has landed,
        // without waiting: a copy still in flight two swaps later drops this frame instead.
        void readbackLocked(State &s, const ScanoutResult &result, bool field)
        {
            for (uint32_t k = 1; k <= 2; ++k)
            {
                Readback &older = s.ring[(s.next + k) % 3u];
                if (older.pending && older.fence && older.fence->wait_timeout(0))
                    consumeLocked(s, older);
            }
            Readback &slot = s.ring[s.next];
            if (slot.pending)
            {
                if (slot.fence && slot.fence->wait_timeout(0))
                    consumeLocked(s, slot);
                else
                    return;
            }
            const uint32_t width = result.image->get_width();
            const uint32_t height = result.image->get_height();
            if (!slot.buffer || slot.width != width || slot.height != height)
            {
                BufferCreateInfo info = {};
                info.size = VkDeviceSize(width) * height * 4u;
                info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
                info.domain = BufferDomain::CachedHost;
                slot.buffer = s.device.create_buffer(info);
                slot.width = width;
                slot.height = height;
            }
            slot.format = result.image->get_format();
            slot.field = field;
            auto cmd = s.device.request_command_buffer();
            cmd->image_barrier(*result.image, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                               VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            cmd->copy_image_to_buffer(*slot.buffer, *result.image, 0, {}, {width, height, 1}, 0, 0,
                                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1});
            cmd->barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
            Fence fence;
            s.device.submit(cmd, &fence);
            slot.fence = std::move(fence);
            slot.image = result.image;
            slot.pending = true;
            s.next = (s.next + 1u) % 3u;
        }
    }

    // LOCAL PATCH: the GS Z buffer of the scanned-out picture for the window's ambient occlusion (settings
    // video.postfx_ssao): the Z buffer the game last set (ZBUF_1), over the displayed rectangle, as floats 0 (far) .. 1
    // (near). Reading VRAM waits for the GPU, so it is only done while the effect is on.
    // Decodes the Z buffer at zbp (32-bit, 24-bit or 16-bit) from a host copy of VRAM into depth floats for the window.
    void decodeDepth(const uint8_t *vram, uint32_t zbp, uint32_t zpsm, uint32_t fbw, uint32_t width, uint32_t height)
    {
        static constexpr uint8_t kBlockZ32[4][8] = {
            {24, 25, 28, 29, 8, 9, 12, 13}, {26, 27, 30, 31, 10, 11, 14, 15},
            {16, 17, 20, 21, 0, 1, 4, 5},   {18, 19, 22, 23, 2, 3, 6, 7}};
        // Half resolution is plenty for the window's ambient occlusion and costs this (VIF1) thread a quarter.
        const uint32_t outWidth = width / 2u, outHeight = height / 2u;
        thread_local std::vector<float> depth;
        depth.resize(size_t(outWidth) * outHeight);
        const uint32_t base = zbp * 32u; // in blocks
        for (uint32_t oy = 0; oy < outHeight; ++oy)
        {
            const uint32_t y = oy * 2u;
            for (uint32_t ox = 0; ox < outWidth; ++ox)
            {
                const uint32_t x = ox * 2u;
                float d = 0.0f;
                if (zpsm == 0x30u || zpsm == 0x31u)
                {
                    const uint32_t page = (base >> 5u) + (y >> 5u) * fbw + (x >> 6u);
                    const uint32_t block = (base & 0x1Fu) + kBlockZ32[(y >> 3u) & 3u][(x >> 3u) & 7u];
                    const uint32_t addr = ((page + (block >> 5u)) << 13u) + (block & 0x1Fu) * 256u +
                                          static_cast<uint32_t>(GSPSMCT32::columnTable32[y & 7u][x & 7u]) * 4u;
                    uint32_t z = 0;
                    std::memcpy(&z, vram + (addr & (4u * 1024u * 1024u - 4u)), 4);
                    d = zpsm == 0x31u ? static_cast<float>(z & 0xFFFFFFu) / 16777216.0f : static_cast<float>(z) / 4294967296.0f;
                }
                else
                {
                    const uint32_t addr = zpsm == 0x3Au ? GSPSMCT16::addrPSMZ16S(base, fbw, x, y)
                                                        : GSPSMCT16::addrPSMZ16(base, fbw, x, y);
                    uint16_t z = 0;
                    std::memcpy(&z, vram + (addr & (4u * 1024u * 1024u - 2u)), 2);
                    d = static_cast<float>(z) / 65536.0f;
                }
                depth[size_t(oy) * outWidth + ox] = d;
            }
        }
        ps2PostfxPutDepth(depth.data(), outWidth, outHeight);
    }

    // LOCAL PATCH: one depth decode at a time on its own thread; a frame that finds it busy is skipped.
    void decodeDepthAsync(const uint8_t *vram, size_t offset, size_t size, uint32_t zbp, uint32_t zpsm, uint32_t fbw,
                          uint32_t width, uint32_t height)
    {
        struct Decoder
        {
            std::mutex mutex;
            std::condition_variable cv;
            std::vector<uint8_t> vram = std::vector<uint8_t>(4u * 1024u * 1024u);
            bool busy = false;
            uint32_t zbp = 0, zpsm = 0, fbw = 0, width = 0, height = 0;
            Decoder()
            {
                std::thread([this]()
                {
                    for (;;)
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        cv.wait(lock, [this]() { return busy; });
                        const uint32_t z = zbp, psm = zpsm, w = fbw, wd = width, ht = height;
                        lock.unlock();
                        decodeDepth(vram.data(), z, psm, w, wd, ht);
                        lock.lock();
                        busy = false;
                    }
                }).detach();
            }
        };
        static Decoder *decoder = new Decoder(); // never destroyed: its thread runs until the process ends
        {
            std::lock_guard<std::mutex> lock(decoder->mutex);
            if (decoder->busy)
                return;
            offset = std::min<size_t>(offset, decoder->vram.size());
            size = std::min(size, decoder->vram.size() - offset);
            std::memcpy(decoder->vram.data() + offset, vram + offset, size);
            decoder->zbp = zbp;
            decoder->zpsm = zpsm;
            decoder->fbw = fbw;
            decoder->width = width;
            decoder->height = height;
            decoder->busy = true;
        }
        decoder->cv.notify_one();
    }

    void readDepthLocked(State &s)
    {
        const auto &regs = s.gs.get_register_state();
        const auto &zbuf = regs.ctx[0].zbuf.desc;
        const uint32_t fbw = std::max<uint32_t>(1u, regs.ctx[0].frame.desc.FBW);
        const uint32_t zpsm = zbuf.PSM | 0x30u;
        const uint64_t display = s.regs->display2 ? s.regs->display2 : s.regs->display1;
        uint32_t width = static_cast<uint32_t>((display >> 32) & 0xFFFu) + 1u;
        uint32_t height = static_cast<uint32_t>((display >> 44) & 0x7FFu) + 1u;
        width = std::min<uint32_t>(width, fbw * 64u);
        height = std::min<uint32_t>(height, 1024u);
#ifdef PS2X_PGS_TEXTURE_UPSCALE_PATCH
        // Without waiting for the GPU (that stalled this thread, and with it the game, every frame): ask for the copy now
        // and decode it a frame or two later, when the GPU got there. Ambient occlusion lags the picture by that much.
        State::DepthRead &read = s.depthRead;
        if (read.pending)
        {
            const uint8_t *vram = static_cast<const uint8_t *>(s.gs.map_vram_read_if_ready(read.timeline));
            if (!vram)
                return;
            read.pending = false;
            // The decode runs on a helper thread (it was 3-5% of this one): only the Z pages are copied here.
            decodeDepthAsync(vram, read.offset, read.size, read.zbp, read.zpsm, read.fbw, read.width, read.height);
        }
        if (width < 16u || height < 16u)
            return;
        // Only the Z buffer's pages: zbp counts 8 KiB pages, 32 lines per page row (64 for 16-bit Z).
        const size_t offset = size_t(zbuf.ZBP) * 8192u;
        const size_t pageRows = (height + 31u) / 32u;
        const size_t size = std::min<size_t>(pageRows * fbw * 8192u, 4u * 1024u * 1024u - std::min<size_t>(offset, 4u * 1024u * 1024u));
        if (size == 0u)
            return;
        read.timeline = s.gs.request_vram_read(offset, size);
        read.offset = offset;
        read.size = size;
        read.zbp = zbuf.ZBP;
        read.zpsm = zpsm;
        read.fbw = fbw;
        read.width = width;
        read.height = height;
        read.pending = true;
#else
        if (width < 16u || height < 16u)
            return;
        s.gs.flush();
        const uint8_t *vram = static_cast<const uint8_t *>(s.gs.map_vram_read(0, 4u * 1024u * 1024u));
        if (!vram)
            return;
        decodeDepth(vram, zbuf.ZBP, zpsm, fbw, width, height);
#endif
    }

    bool active()
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::active();
        const int started = g_started.load(std::memory_order_relaxed);
        return started < 0 ? wanted() : started == 1;
    }

    bool exclusive()
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::exclusive();
        static const bool s_dual = []()
        {
            const char *value = std::getenv("PS2X_PGS_DUAL");
            return value && value[0] == '1';
        }();
        return !s_dual && active();
    }

    void setRegisters(GSRegisters *regs)
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::setRegisters(regs);
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        s.regs = regs;
    }

    static uint64_t g_evBytes[4] = {}; // LOCAL DEBUG (PS2X_PGS_EV): bytes per GIF path since the last scanout


    // LOCAL DEBUG (PS2X_PGS_CHECK=1): follows the GIF tags of each path and reports register writes that make no sense
    // (a stream that lost its place), with the path and where in the transfer it happened.
    static void checkGifStream(uint32_t path, const uint8_t *data, uint32_t size, uint64_t tick)
    {
        struct St { uint32_t nloop = 0, nreg = 0, flg = 0, reg = 0; uint64_t regs = 0, tagLo = 0; bool eop = true; uint64_t bytes = 0; uint32_t lastSize = 0; };
        static St st[4];
        static int s_reports = 0;
        St &t = st[path & 3u];
        auto report = [&](const char *what, uint32_t off, uint64_t lo, uint64_t hi) {
            if (s_reports++ < 40)
                std::fprintf(stderr, "[pgs-check] t=%llu path=%u %s at +%u of %u (prev transfer %u) lo=%016llx hi=%016llx | tag=%016llx regs=%016llx nloop left=%u flg=%u\n",
                             (unsigned long long)tick, path, what, off, size, t.lastSize, (unsigned long long)lo, (unsigned long long)hi,
                             (unsigned long long)t.tagLo, (unsigned long long)t.regs, t.nloop, t.flg);
        };
        auto ad = [&](uint32_t off, uint64_t lo, uint64_t hi) {
            const uint32_t addr = (uint32_t)(hi & 0xFFu);
            if (addr > 0x62u) report("A+D bad address", off, lo, hi);
            else if (addr == 0x4Eu || addr == 0x4Fu) { const uint32_t psm = (uint32_t)((lo >> 24) & 0xFu); if (psm != 0u && psm != 1u && psm != 2u && psm != 10u) report("ZBUF bad psm", off, lo, hi); }
            else if (addr == 0x53u && (lo & 3u) == 1u) report("TRXDIR readback", off, lo, hi);
        };
        { static int s_dump = 0; if (path == 1u && size >= 80u && s_dump < 6) { ++s_dump; std::fprintf(stderr, "[pgs-check] path1 transfer size=%u nloopleft=%u:", size, t.nloop);
            for (uint32_t o = 0; o + 16u <= size; o += 16u) { if (o >= 112u && o + 48u < size) continue; uint64_t q[2]; std::memcpy(q, data + o, 16); std::fprintf(stderr, " [%u]%016llx_%016llx", o, (unsigned long long)q[1], (unsigned long long)q[0]); }
            std::fprintf(stderr, "\n"); } }
        uint32_t off = 0;
        while (off + 16u <= size)
        {
            uint64_t lo, hi;
            std::memcpy(&lo, data + off, 8); std::memcpy(&hi, data + off + 8, 8);
            if (t.nloop == 0u)
            {
                t.tagLo = lo; t.regs = hi; t.nloop = (uint32_t)(lo & 0x7FFFu); t.eop = ((lo >> 15) & 1u) != 0u;
                t.flg = (uint32_t)((lo >> 58) & 3u); t.nreg = (uint32_t)((lo >> 60) & 0xFu); if (t.nreg == 0u) t.nreg = 16u; t.reg = 0;
                if ((lo >> 16) & 0x3FFFFFFFull) { /* bits 16..45 are unused in a tag */ if (((lo >> 16) & 0x3FFFFFFFull) != 0ull && s_reports < 40) report("tag with unused bits set", off, lo, hi); }
                off += 16u;
                continue;
            }
            if (t.flg == 0u)
            {
                const uint32_t r = (uint32_t)((t.regs >> (t.reg * 4u)) & 0xFu);
                if (r == 0xEu) ad(off, lo, hi);
                if (++t.reg == t.nreg) { t.reg = 0; --t.nloop; }
                off += 16u;
            }
            else if (t.flg == 1u)
            {
                // REGLIST: 64-bit items, padded to a qword at the end.
                const uint32_t total = t.nloop * t.nreg;
                const uint32_t qw = (total + 1u) / 2u;
                const uint32_t take = std::min<uint32_t>(qw * 16u, size - off);
                off += take; t.nloop = take == qw * 16u ? 0u : t.nloop; if (take != qw * 16u) { report("REGLIST split across transfers", off, lo, hi); t.nloop = 0; }
            }
            else
            {
                const uint32_t take = std::min<uint32_t>(t.nloop * 16u, size - off);
                off += take; t.nloop -= take / 16u;
            }
        }
        t.lastSize = size;
    }

    void gifTransfer(uint32_t path, const uint8_t *data, uint32_t sizeBytes)
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::gifTransfer(path, data, sizeBytes);
        if (!data || sizeBytes < 16u || path > PathHost || !active())
            return;
        if (path == 1u) // PATH2 (VIF1 DIRECT)
        {
            // A DIRECT that continues a GIF IMAGE transfer comes with a tag the VIF1 interpreter made up for the CPU GS
            // (marked in the unused REGS half). paraLLEl-GS keeps the transfer state itself and already has the game's
            // tag: with ours it read the last qword of every texture as a GIF tag and lost its place in the stream.
            uint64_t regsHalf = 0u;
            std::memcpy(&regsHalf, data + 8u, sizeof(regsHalf));
            if (regsHalf == 0x53594E5449474154ull)
            {
                data += 16u;
                sizeBytes -= 16u;
                if (sizeBytes < 16u)
                    return;
            }
        }
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!startLocked(s))
            return;
        g_evBytes[path & 3u] += sizeBytes;
        { static const bool s_chk = std::getenv("PS2X_PGS_CHECK") != nullptr; if (s_chk) checkGifStream(path, data, sizeBytes & ~15u, s.regs ? s.regs->vsyncTick.load() : 0u); }
        {
            static const int s_evLevel = []() { const char *e = std::getenv("PS2X_PGS_EV"); return e ? std::atoi(e) : 0; }();
            const uint64_t tick = s.regs ? s.regs->vsyncTick.load() : 0u;
            if (s_evLevel >= 2 && tick >= 1400u && tick < 1404u)
            {
                uint64_t q[4] = {};
                std::memcpy(q, data, std::min<uint32_t>(sizeBytes, 32u));
                std::fprintf(stderr, "[pgs-ev]   t=%llu path=%u size=%u tag=%016llx %016llx | %016llx %016llx\n", (unsigned long long)tick, path,
                             sizeBytes, (unsigned long long)q[0], (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3]);
            }
        }
        s.gs.gif_transfer(path, data, sizeBytes & ~15u);
    }

    void vsync()
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::vsync();
        if (!active())
            return;
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!startLocked(s) || !s.regs)
            return;
        s.gs.flush();
        copyPrivilegedLocked(s);
        static const bool s_ev = std::getenv("PS2X_PGS_EV") != nullptr;
        if (s_ev)
        {
            std::fprintf(stderr, "[pgs-ev] scanout tick=%llu dispfb=%llx pmode=%llx smode2=%llx bytes vu1=%llu path2=%llu gif=%llu host=%llu\n",
                         (unsigned long long)s.regs->vsyncTick.load(), (unsigned long long)s.regs->dispfb2, (unsigned long long)s.regs->pmode,
                         (unsigned long long)s.regs->smode2, (unsigned long long)g_evBytes[0], (unsigned long long)g_evBytes[1],
                         (unsigned long long)g_evBytes[2], (unsigned long long)g_evBytes[3]);
            g_evBytes[0] = g_evBytes[1] = g_evBytes[2] = g_evBytes[3] = 0;
        }
        VSyncInfo info = {};
        info.phase = s.field ^= 1u;
        info.dst_layout = VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL;
        info.dst_stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        info.dst_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        info.force_progressive = true;
        info.anti_blur = true;
        info.overscan = false;
        info.crtc_offsets = false;
        info.adapt_to_internal_horizontal_resolution = false;
        info.raw_circuit_scanout = true;
        info.high_resolution_scanout = s.scanoutShift >= 1u;
        // LOCAL PATCH: upstream parallel-gs has no high_resolution_scanout_shift (the fork's author
        // appears to use a patched copy), so only the on/off high-res scanout is available here.
        // info.high_resolution_scanout_shift = s.scanoutShift >= 2u ? 2u : 1u;
        // Field mode: hand the field over as drawn and let the presentation weave it, which
        // finds the field order from the picture. paraLLEl-GS's own deinterlacer needs the
        // phase of each field, and a game running below 60 frames per second does not show
        // its fields in VSync order, so the picture bobs.
        const bool field = (s.regs->smode2 & 3u) == 3u;
        info.skip_deinterlace = field;
        const ScanoutResult result = s.gs.vsync(info);
        static const bool s_trace = std::getenv("PS2X_PGS_TRACE") != nullptr;
        static uint32_t s_swaps = 0;
        if (s_trace && (s_swaps++ % 300u) == 0u)
        {
            std::fprintf(stderr,
                         "[pgs] swap %u: pmode=%llx smode1=%llx smode2=%llx dispfb1=%llx display1=%llx dispfb2=%llx "
                         "display2=%llx -> image %ux%u internal %ux%u mode %ux%u\n",
                         s_swaps, (unsigned long long)s.regs->pmode, (unsigned long long)s.regs->smode1,
                         (unsigned long long)s.regs->smode2, (unsigned long long)s.regs->dispfb1,
                         (unsigned long long)s.regs->display1, (unsigned long long)s.regs->dispfb2,
                         (unsigned long long)s.regs->display2, result.image ? result.image->get_width() : 0u,
                         result.image ? result.image->get_height() : 0u, result.internal_width, result.internal_height,
                         result.mode_width, result.mode_height);
        }
        if (result.image)
            readbackLocked(s, result, field);
        if (g_ps2PostfxDepthWanted.load(std::memory_order_relaxed))
            readDepthLocked(s);
        // LOCAL DEBUG: PS2X_PGS_SYNC=1 waits for the GPU every frame (a software Vulkan driver falls behind and queues
        // work without bound otherwise).
        static const bool s_sync = std::getenv("PS2X_PGS_SYNC") != nullptr;
        if (s_sync)
            s.device.wait_idle();
    }

    void frameStats(uint64_t &produced, uint64_t &dropped, uint64_t &waiting)
    {
        produced = dropped = waiting = 0;
        if (ps2x::pcsx2gs::wanted())
            ps2x::pcsx2gs::frameStats(produced, dropped, waiting);
    }

    bool takeFrame(std::vector<uint8_t> &rgba, uint32_t &width, uint32_t &height, bool &field)
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::takeFrame(rgba, width, height, field);
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!s.frameFresh)
            return false;
        rgba.swap(s.frame);
        width = s.frameWidth;
        height = s.frameHeight;
        field = s.frameField;
        s.frameFresh = false;
        return true;
    }

    bool readVram(uint8_t *dst, uint32_t sizeBytes)
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::readVram(dst, sizeBytes);
        if (!dst || !active())
            return false;
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!startLocked(s))
            return false;
        s.gs.flush();
        const size_t size = std::min<size_t>(sizeBytes, 4u * 1024u * 1024u);
        const void *vram = s.gs.map_vram_read(0, size);
        if (!vram)
            return false;
        std::memcpy(dst, vram, size);
        return true;
    }

    void shutdown()
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::shutdown();
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.started)
            s.device.wait_idle();
    }
}
