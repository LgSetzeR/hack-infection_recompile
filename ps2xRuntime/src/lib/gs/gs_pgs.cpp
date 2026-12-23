#include "runtime/gs/gs_pgs.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_settings.h"
#include "runtime/ps2_sysstats.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"

#include "context.hpp"
#include "device.hpp"
#include "gs_interface.hpp"
#include "thread_id.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <filesystem>
#include <iterator>
#include <fstream>
#include <mutex>
#include <thread>
#include <string>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // GetModuleFileNameW (shader_lists next to the program)
#endif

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
            std::atomic<bool> pending{false}; // from the copy's submit until its picture was handed over
            uint64_t born = 0; // when its VSync came (nanoseconds)
        };

        // LOCAL PATCH: the privileged registers as they were when a VSync was queued (the GS thread runs behind).
        struct Priv
        {
            uint64_t pmode = 0, smode1 = 0, smode2 = 0, srfsh = 0, synch1 = 0, synch2 = 0, syncv = 0;
            uint64_t dispfb1 = 0, display1 = 0, dispfb2 = 0, display2 = 0, extbuf = 0, extdata = 0, extwrite = 0;
            uint64_t bgcolor = 0, csr = 0, imr = 0, busdir = 0, siglblid = 0, vsyncTick = 0;
        };

        Priv snapshot(const GSRegisters &r)
        {
            Priv p;
            p.pmode = r.pmode; p.smode1 = r.smode1; p.smode2 = r.smode2; p.srfsh = r.srfsh;
            p.synch1 = r.synch1; p.synch2 = r.synch2; p.syncv = r.syncv;
            p.dispfb1 = r.dispfb1; p.display1 = r.display1; p.dispfb2 = r.dispfb2; p.display2 = r.display2;
            p.extbuf = r.extbuf; p.extdata = r.extdata; p.extwrite = r.extwrite; p.bgcolor = r.bgcolor;
            p.csr = r.csr.load(std::memory_order_relaxed); p.imr = r.imr; p.busdir = r.busdir; p.siglblid = r.siglblid;
            p.vsyncTick = r.vsyncTick.load();
            return p;
        }

        struct State
        {
            std::mutex mutex;
            bool started = false;
            // LOCAL PATCH: the Vulkan pipeline cache on disk (pipelineCachePath). Granite turns the driver's own cache off
            // when the driver supports pipeline binaries, so without this every run compiled the same ~30 shader variants
            // again, each a 0.15-0.6 s stall of the game.
            std::filesystem::path pipelineCacheFile;
            size_t pipelineCacheSaved = 0;
            uint32_t pipelineCacheVsyncs = 0;
            bool failed = false;
            Context context;
            Device device;
            GSInterface gs;
            IgnoreSignals signals;
            GSRegisters *regs = nullptr;
            uint32_t scanoutShift = 0;
            bool adaptive = false; // adaptSampling() may change the samples per pixel
            uint32_t field = 0;
            Readback ring[3];
            uint32_t next = 0;
            std::vector<uint8_t> scratch; // the picture being converted (GS thread)
            // LOCAL PATCH: the finished picture has a lock of its own, held only to swap buffers. With `mutex` (held by the
            // GS thread nearly all the time in a heavy scene, waits for the GPU included) the window got its turn once
            // every 0.3 - 1.5 s: the game ran at 50-60 fps while the player saw 3.
            std::mutex frameMutex;
            std::condition_variable frameReady; // waitFrame
            std::vector<uint8_t> frame;
            uint32_t frameWidth = 0;
            uint32_t frameHeight = 0;
            bool frameField = false;
            bool frameFresh = false;
            uint64_t frameBorn = 0;
            // LOCAL PATCH: the thread that waits for each picture's copy and hands it to the window at once. The GS thread
            // looked for it only at its next VSync: a whole frame late (PS2X_PGS_FAST_PICTURE=0 brings that back).
            std::mutex landMutex;
            std::condition_variable landWork;
            std::vector<uint32_t> landing; // ring slots, oldest first
            bool lander = false;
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
        // The privileged registers, read without the state mutex when a VSync is queued.
        std::atomic<GSRegisters *> g_regs{nullptr};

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
#if defined(_WIN32)
                // LOCAL PATCH: the player is told why the game is slow (PS2X_NO_DIALOGS=1 for automatic tests).
                if (!std::getenv("PS2X_NO_DIALOGS"))
                {
                    const bool english = ps2x::settings::get("interface", "language") == "en";
                    std::wstring text = english ? L"The graphics card could not start in Vulkan mode, so the game will run in a compatibility mode that is much slower and has no HD graphics.\n\n"
                                                  L"What usually fixes it: update the graphics driver (NVIDIA, AMD or Intel), then open the game again. The card must support Vulkan 1.3.\n\nTechnical detail: "
                                                : L"A placa de vídeo não iniciou no modo Vulkan, então o jogo vai rodar num modo de compatibilidade, muito mais lento e sem os gráficos HD.\n\n"
                                                  L"O que costuma resolver: atualizar o driver da placa de vídeo (NVIDIA, AMD ou Intel) e abrir o jogo de novo. A placa precisa aceitar Vulkan 1.3.\n\nDetalhe técnico: ";
                    for (const char *c = why; *c; ++c)
                        text += static_cast<wchar_t>(*c);
                    std::thread([text]() { MessageBoxW(nullptr, text.c_str(), L".hack//INFECTION", MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST); }).detach();
                }
#endif
                return false;
            };
            // PS2X_PGS_FAIL=1 (test aid): as on a PC without Vulkan.
            if (std::getenv("PS2X_PGS_FAIL") || !Context::init_loader(nullptr))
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
#ifdef PS2X_PGS_TEXTURE_UPSCALE_PATCH
            {
                const char *adaptive = std::getenv("PS2X_PGS_ADAPTIVE");
                const bool on = adaptive ? adaptive[0] != '0' && std::strcmp(adaptive, "false") != 0 : ps2x::settings::getBool("video", "adaptive_quality");
                s.adaptive = on && quality.samples == SuperSampling::X16;
                options.light_sampling = s.adaptive;
            }
#endif
            // LOCAL PATCH: settings game.hd_textures: the remastered textures from texturas_hd (next to the game folder, or
            // inside it) unless PS2X_HD_TEXTURES already names a folder (the renderer reads it when textures come in).
            if (!std::getenv("PS2X_HD_TEXTURES") && ps2x::settings::getBool("game", "hd_textures"))
            {
                std::error_code ec;
                const std::filesystem::path elfDir = ps2x::settings::filePath().parent_path();
                for (const std::filesystem::path &folder : {elfDir / ".." / "texturas_hd", elfDir / "texturas_hd"})
                {
                    if (!std::filesystem::is_directory(folder, ec))
                        continue;
                    const std::string path = std::filesystem::weakly_canonical(folder, ec).string();
#if defined(_WIN32)
                    _putenv_s("PS2X_HD_TEXTURES", path.c_str());
#else
                    setenv("PS2X_HD_TEXTURES", path.c_str(), 1);
#endif
                    std::fprintf(stderr, "[pgs] HD textures from %s\n", path.c_str());
                    break;
                }
            }
            {
                // Only on request (PS2X_PGS_PIPELINE_CACHE=<file>): measured on an RTX 3060 Ti, a cache loaded from disk
                // (~190 MB with every precompiled variant) made the draws' own compiles far slower (6 ms -> 250-390 ms,
                // 3 -> 20 stalls per session), while an empty cache plus the start-up precompile leaves only a few
                // ~6 ms ones. The variants the game uses are precompiled at start (with the anisotropic taps).
                const char *custom = std::getenv("PS2X_PGS_PIPELINE_CACHE");
                if (custom && *custom && std::strcmp(custom, "off") != 0)
                    s.pipelineCacheFile = custom;
                else
                {
                    std::error_code ec; // an old file from the builds that wrote one by default
                    std::filesystem::remove(ps2x::settings::filePath().parent_path() / "vulkan_cache.bin", ec);
                }
                // LOCAL PATCH: shader lists per graphics profile (iso/shaders/shaders_ss<rate>_af<taps>_<build>.bin): what
                // the game used with these settings is compiled before it starts (parallel-gs precompile_pipeline_list).
                // PS2X_PGS_SHADER_DIR=off disables them.
                {
                    const char *dirEnv = std::getenv("PS2X_PGS_SHADER_DIR");
                    if (!dirEnv || std::strcmp(dirEnv, "off") != 0)
                    {
                        std::error_code dirEc;
                        const std::filesystem::path dir = dirEnv && *dirEnv ? std::filesystem::path(dirEnv)
                                                                            : ps2x::settings::filePath().parent_path() / "shaders";
                        std::filesystem::create_directories(dir, dirEc);
                        const std::string dirStr = dir.string();
                        // The lists shipped with the game (src/shader_lists, copied next to the program).
                        std::filesystem::path seedDir = ps2x::settings::filePath().parent_path() / ".." / "shader_lists";
#if defined(_WIN32)
                        wchar_t exe[1024] = {};
                        if (GetModuleFileNameW(nullptr, exe, 1024) &&
                            std::filesystem::is_directory(std::filesystem::path(exe).parent_path() / "shader_lists", dirEc))
                            seedDir = std::filesystem::path(exe).parent_path() / "shader_lists";
#endif
                        const std::string seedStr = seedDir.string();
#if defined(_WIN32)
                        _putenv_s("PS2X_PGS_SHADER_DIR", dirStr.c_str());
                        if (!std::getenv("PS2X_PGS_SHADER_SEED_DIR"))
                            _putenv_s("PS2X_PGS_SHADER_SEED_DIR", seedStr.c_str());
#else
                        setenv("PS2X_PGS_SHADER_DIR", dirStr.c_str(), 1);
                        setenv("PS2X_PGS_SHADER_SEED_DIR", seedStr.c_str(), 0);
#endif
                    }
                    else
                    {
#if defined(_WIN32)
                        _putenv_s("PS2X_PGS_SHADER_DIR", "");
#else
                        unsetenv("PS2X_PGS_SHADER_DIR");
#endif
                    }
                }
                std::vector<uint8_t> blob;
                if (!s.pipelineCacheFile.empty())
                {
                    std::ifstream in(s.pipelineCacheFile, std::ios::binary);
                    if (in)
                        blob.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
                }
                const bool ok = s.device.init_pipeline_cache(blob.empty() ? nullptr : blob.data(), blob.size());
                s.pipelineCacheSaved = ok ? blob.size() : 0;
                if (!s.pipelineCacheFile.empty())
                    std::fprintf(stderr, "[pgs] shader cache %s: %zu KiB%s\n", s.pipelineCacheFile.string().c_str(),
                                 blob.size() / 1024, ok ? "" : " (not usable, starting a new one)");
            }
#ifdef PS2X_PGS_TEXTURE_UPSCALE_PATCH
            {
                // The anisotropic taps before init: the shader variants precompiled at start carry them (the set below
                // through the hacks only repeats it). Without this every variant was compiled on its first draw.
                const char *env = std::getenv("PS2X_PGS_ANISO");
                const int taps = std::atoi((env ? std::string(env) : ps2x::settings::get("video", "anisotropic")).c_str());
                options.anisotropic = taps >= 2 ? static_cast<uint32_t>(taps) : 1u;
            }
#endif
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
                // LOCAL PATCH: settings video.anisotropic (off/2/4/8/16; PS2X_PGS_ANISO overrides): anisotropic
                // filtering in the GS shader (patched paraLLEl-GS).
                {
                    const char *env = std::getenv("PS2X_PGS_ANISO");
                    const std::string aniso = env ? env : ps2x::settings::get("video", "anisotropic");
                    const int taps = std::atoi(aniso.c_str());
                    if (taps >= 2)
                    {
                        hacks.anisotropic = static_cast<uint32_t>(taps);
                        // PS2X_PGS_ANISO_SPLIT=1: only the right half filtered, for side-by-side comparisons.
                        if (const char *split = std::getenv("PS2X_PGS_ANISO_SPLIT"); split && split[0] == '1')
                            hacks.anisotropic_split = true;
                        std::fprintf(stderr, "[pgs] anisotropic filtering %dx\n", taps);
                    }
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

        void copyPrivilegedLocked(State &s, const Priv *r)
        {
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
            put(p.csr, r->csr);
            put(p.imr, r->imr);
            put(p.busdir, r->busdir);
            put(p.siglblid, r->siglblid);
        }

        void consumeLocked(State &s, Readback &slot)
        {
            const auto *src = static_cast<const uint32_t *>(s.device.map_host_buffer(*slot.buffer, MEMORY_ACCESS_READ_BIT));
            const size_t count = static_cast<size_t>(slot.width) * slot.height;
            s.scratch.resize(count * 4u);
            uint32_t *dst = reinterpret_cast<uint32_t *>(s.scratch.data());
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
            {
                std::lock_guard<std::mutex> lock(s.frameMutex);
                s.frame.swap(s.scratch);
                s.frameWidth = slot.width;
                s.frameHeight = slot.height;
                s.frameField = slot.field;
                s.frameFresh = true;
                s.frameBorn = slot.born;
            }
            s.frameReady.notify_one();
            slot.pending = false; // the image and the fence go when the slot is used again (GS thread)
        }

        bool fastPicture()
        {
            static const bool s_on = []() { const char *v = std::getenv("PS2X_PGS_FAST_PICTURE"); return !(v && v[0] == '0'); }();
            return s_on;
        }

        // Only this thread touches a pending slot; it only waits for the fence and reads mapped memory.
        void landLater(State &s, uint32_t index)
        {
            {
                std::lock_guard<std::mutex> lock(s.landMutex);
                s.landing.push_back(index);
            }
            s.landWork.notify_one();
            if (s.lander)
                return;
            s.lander = true;
            std::thread([&s]()
            {
                for (;;)
                {
                    std::unique_lock<std::mutex> lock(s.landMutex);
                    s.landWork.wait(lock, [&s]() { return !s.landing.empty(); });
                    Readback &slot = s.ring[s.landing.front()];
                    s.landing.erase(s.landing.begin());
                    lock.unlock();
                    slot.fence->wait();
                    consumeLocked(s, slot);
                }
            }).detach();
        }

        void waitLanded(State &s)
        {
            if (fastPicture())
                for (Readback &slot : s.ring)
                    for (int i = 0; slot.pending && i < 5000; ++i)
                        std::this_thread::sleep_for(std::chrono::microseconds(200));
        }

        // Copies the scanout to a host buffer and takes whichever earlier copy has landed,
        // without waiting: a copy still in flight two swaps later drops this frame instead.
        void readbackLocked(State &s, const ScanoutResult &result, bool field, uint64_t born)
        {
            for (uint32_t k = 1; k <= 2 && !fastPicture(); ++k)
            {
                Readback &older = s.ring[(s.next + k) % 3u];
                if (older.pending && older.fence && older.fence->wait_timeout(0))
                    consumeLocked(s, older);
            }
            Readback &slot = s.ring[s.next];
            if (slot.pending)
            {
                if (!fastPicture() && slot.fence && slot.fence->wait_timeout(0))
                    consumeLocked(s, slot);
                else
                    return;
            }
            slot.born = born;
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
            if (fastPicture())
                landLater(s, s.next);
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

    // Writes the pipeline cache when shaders were compiled since the last write (checked every 300 VSyncs, and at
    // shutdown). Written to a temporary file first, so a crash never leaves a broken cache.
    void savePipelineCacheLocked(State &s, bool now)
    {
        if (s.pipelineCacheFile.empty() || (!now && ++s.pipelineCacheVsyncs % 300u != 0u))
            return;
        size_t size = s.device.get_pipeline_cache_size();
        if (size == 0 || size == s.pipelineCacheSaved)
            return;
        // The precompile threads keep adding pipelines: when the cache grew between the size and the copy, the copy fails
        // as incomplete; asked again (the file must be exactly the copy, it carries a hash of it).
        std::vector<uint8_t> blob;
        bool copied = false;
        for (int attempt = 0; attempt < 4 && !copied; ++attempt)
        {
            if (attempt)
                size = s.device.get_pipeline_cache_size();
            blob.resize(size);
            copied = size != 0 && s.device.get_pipeline_cache_data(blob.data(), blob.size());
        }
        if (!copied)
            return;
        // The file is large (100-200 MB with every variant): written on a helper thread, never two at once. At shutdown
        // the write is waited for.
        static std::atomic<bool> s_writing{false};
        if (s_writing.exchange(true))
            return; // the next check writes it
        s.pipelineCacheSaved = size;
        std::thread writer([blob = std::move(blob), file = s.pipelineCacheFile]()
        {
            std::filesystem::path temporary = file;
            temporary += ".tmp";
            bool ok = false;
            {
                std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
                ok = out && out.write(reinterpret_cast<const char *>(blob.data()), std::streamsize(blob.size()));
            }
            std::error_code ec;
            if (ok)
                std::filesystem::rename(temporary, file, ec);
            s_writing.store(false);
        });
        if (now)
            writer.join();
        else
            writer.detach();
    }

    void readDepthLocked(State &s, const Priv &priv)
    {
        const auto &regs = s.gs.get_register_state();
        const auto &zbuf = regs.ctx[0].zbuf.desc;
        const uint32_t fbw = std::max<uint32_t>(1u, regs.ctx[0].frame.desc.FBW);
        const uint32_t zpsm = zbuf.PSM | 0x30u;
        const uint64_t display = priv.display2 ? priv.display2 : priv.display1;
        uint32_t width = static_cast<uint32_t>((display >> 32) & 0xFFFu) + 1u;
        uint32_t height = static_cast<uint32_t>((display >> 44) & 0x7FFu) + 1u;
        width = std::min<uint32_t>(width, fbw * 64u);
        height = std::min<uint32_t>(height, 1024u);
        {
            static int s_logged = 0;
            if (std::getenv("PS2X_POSTFX_SHOW") && (s_logged++ % 300) == 0)
                std::fprintf(stderr, "[postfx] zbuf0 zbp %u psm %x zmsk %u | zbuf1 zbp %u psm %x zmsk %u | frame0 fbp %u fbw %u | frame1 fbp %u | %ux%u\n",
                             unsigned(regs.ctx[0].zbuf.desc.ZBP), unsigned(regs.ctx[0].zbuf.desc.PSM), unsigned(regs.ctx[0].zbuf.desc.ZMSK),
                             unsigned(regs.ctx[1].zbuf.desc.ZBP), unsigned(regs.ctx[1].zbuf.desc.PSM), unsigned(regs.ctx[1].zbuf.desc.ZMSK),
                             unsigned(regs.ctx[0].frame.desc.FBP), unsigned(regs.ctx[0].frame.desc.FBW), unsigned(regs.ctx[1].frame.desc.FBP), width, height);
        }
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
        g_regs.store(regs, std::memory_order_release);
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

    static void gifTransferLocked(State &s, uint32_t path, const uint8_t *data, uint32_t sizeBytes)
    {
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

    // LOCAL PATCH: video.adaptive_quality. At 4x every pixel has 16 samples; a portal opening fills the screen with see-through
    // layers and the GPU needs 22 ms for a frame. For such moments: 4 samples per pixel (the picture keeps its size, edges
    // are less smooth), and back once 16 would fit again. The switch costs the GPU about a millisecond and waits for nothing.
    // PS2X_PGS_ADAPTIVE=0 turns it off, =flip switches every 40 VSyncs (test).
    static void adaptSampling(State &s)
    {
#ifdef PS2X_PGS_TEXTURE_UPSCALE_PATCH
        if (!s.adaptive)
            return;
        static const bool s_flip = []() { const char *v = std::getenv("PS2X_PGS_ADAPTIVE"); return v && std::strcmp(v, "flip") == 0; }();
        static bool s_started = false, s_light = false;
        static double s_last = 0.0, s_window[4] = {};
        static uint32_t s_n = 0, s_since = 0, s_calm = 0, s_hold = 20;
        if (!s_started)
        {
            s_started = true;
            s.gs.set_shading_timestamps(true);
        }
        const double total = s.gs.get_accumulated_timestamps(TimestampType::Shading) * 1000.0;
        s_window[s_n++ % 4u] = total - s_last; // known a frame or two late, some of them two at a time: averaged over 4
        s_last = total;
        ++s_since;
        const double ms = (s_window[0] + s_window[1] + s_window[2] + s_window[3]) / 4.0;
        constexpr double kTooHeavy = 11.0; // shading; the rest of a frame needs about 3 ms of the 16.7
        constexpr double kLightCost = 0.4; // 4 samples against 16, measured on heavy scenes
        bool light = s_light;
        if (s_flip)
            light = (s_n / 40u) & 1u;
        else if (!s_light)
        {
            if (ms > kTooHeavy && s_since >= 4u)
            {
                light = true;
                // Back at 16 and too heavy again soon: stay longer this time (up to 10 s).
                s_hold = s_since < 300u ? std::min(s_hold * 2u, 600u) : 20u;
            }
        }
        else
        {
            s_calm = ms < 8.5 * kLightCost ? s_calm + 1u : 0u;
            light = !(s_since >= s_hold && s_calm >= 8u);
        }
        if (light == s_light || !s.gs.set_light_sampling(light))
            return;
        s_light = light;
        static uint32_t s_logged = 0;
        if (s_logged++ < 200u)
            std::fprintf(stderr, "[pgs] adaptive quality: %s samples per pixel (shading %.1f ms) after %u VSyncs\n", light ? "4" : "16", ms, s_since);
        s_since = 0;
        s_calm = 0;
#else
        (void)s;
#endif
    }

    namespace { uint64_t nowNs(); std::atomic<uint64_t> g_takenBorn{0}; }
    static void vsyncLocked(State &s, const Priv &priv)
    {
        if (!startLocked(s))
            return;
        const uint64_t tStart = nowNs();
        s.gs.flush();
        copyPrivilegedLocked(s, &priv);
        static const bool s_ev = std::getenv("PS2X_PGS_EV") != nullptr;
        if (s_ev)
        {
            std::fprintf(stderr, "[pgs-ev] scanout tick=%llu dispfb=%llx pmode=%llx smode2=%llx bytes vu1=%llu path2=%llu gif=%llu host=%llu\n",
                         (unsigned long long)priv.vsyncTick, (unsigned long long)priv.dispfb2, (unsigned long long)priv.pmode,
                         (unsigned long long)priv.smode2, (unsigned long long)g_evBytes[0], (unsigned long long)g_evBytes[1],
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
        const bool field = (priv.smode2 & 3u) == 3u;
        info.skip_deinterlace = field;
        const uint64_t tSync = nowNs(); // (PS2X_GAP_LOG)
        const ScanoutResult result = s.gs.vsync(info);
        adaptSampling(s);
        const uint64_t tScan = nowNs();
        static const bool s_trace = std::getenv("PS2X_PGS_TRACE") != nullptr;
        static uint32_t s_swaps = 0;
        if (s_trace && (s_swaps++ % 300u) == 0u)
        {
            std::fprintf(stderr,
                         "[pgs] swap %u: pmode=%llx smode1=%llx smode2=%llx dispfb1=%llx display1=%llx dispfb2=%llx "
                         "display2=%llx -> image %ux%u internal %ux%u mode %ux%u\n",
                         s_swaps, (unsigned long long)priv.pmode, (unsigned long long)priv.smode1,
                         (unsigned long long)priv.smode2, (unsigned long long)priv.dispfb1,
                         (unsigned long long)priv.display1, (unsigned long long)priv.dispfb2,
                         (unsigned long long)priv.display2, result.image ? result.image->get_width() : 0u,
                         result.image ? result.image->get_height() : 0u, result.internal_width, result.internal_height,
                         result.mode_width, result.mode_height);
        }
        if (result.image)
            readbackLocked(s, result, field, tStart);
        // PS2X_GS_REPLAY_DUMP=<dir>: every 30th picture of a replay as <vsync>.ppm (waits for it: same file, same picture).
        static const char *s_dump = std::getenv("PS2X_GS_REPLAY_DUMP");
        if (s_dump && result.image && priv.vsyncTick % 30u == 0u)
        {
            Readback &slot = s.ring[(s.next + 2u) % 3u];
            if (slot.fence)
            {
                waitLanded(s);
                if (slot.pending)
                {
                    slot.fence->wait();
                    consumeLocked(s, slot);
                }
                std::lock_guard<std::mutex> lock(s.frameMutex);
                if (FILE *f = std::fopen((std::string(s_dump) + "/" + std::to_string(priv.vsyncTick) + ".ppm").c_str(), "wb"))
                {
                    std::fprintf(f, "P6 %u %u 255\n", s.frameWidth, s.frameHeight);
                    std::vector<uint8_t> rgb;
                    rgb.reserve(size_t(s.frameWidth) * s.frameHeight * 3u);
                    for (size_t i = 0; i + 3 < s.frame.size(); i += 4)
                        rgb.insert(rgb.end(), {s.frame[i], s.frame[i + 1], s.frame[i + 2]});
                    std::fwrite(rgb.data(), 1, rgb.size(), f);
                    std::fclose(f);
                }
            }
        }
        const uint64_t tBack = nowNs();
        if (g_ps2PostfxDepthWanted.load(std::memory_order_relaxed))
            readDepthLocked(s, priv);
        const uint64_t tDepth = nowNs();
        savePipelineCacheLocked(s, false);
        static const bool s_gapLog = std::getenv("PS2X_GAP_LOG") != nullptr;
        if (s_gapLog && nowNs() - tStart > 8000000ull)
            std::fprintf(stderr, "[gap-vsync] flush %.1f scanout %.1f readback %.1f depth %.1f cache %.1f\n", (tSync - tStart) / 1e6,
                         (tScan - tSync) / 1e6, (tBack - tScan) / 1e6, (tDepth - tBack) / 1e6, (nowNs() - tDepth) / 1e6);
        // LOCAL DEBUG: PS2X_PGS_GPU_TIMES=1: GPU time per kind of work, and how much was drawn, every 300 vsyncs.
        // A number above 1 is the count of vsyncs per line instead of 300.
        static const bool s_gpuTimes = std::getenv("PS2X_PGS_GPU_TIMES") != nullptr;
        static const uint32_t s_gpuEvery = []() { const char *v = std::getenv("PS2X_PGS_GPU_TIMES"); const int n = v ? std::atoi(v) : 0; return n > 1 ? uint32_t(n) : 300u; }();
        if (s_gpuTimes)
        {
            static uint32_t s_n = 0;
            static double s_last[int(TimestampType::Count)] = {};
            static uint64_t s_prims = 0, s_passes = 0, s_copies = 0;
            if (s_n == 0)
            {
                DebugMode mode = {};
                mode.timestamps = true;
                s.gs.set_debug_mode(mode);
            }
            const FlushStats stats = s.gs.consume_flush_stats();
            s_prims += stats.num_primitives;
            s_passes += stats.num_render_passes;
            s_copies += stats.num_copies;
            if (++s_n % s_gpuEvery == 0u)
            {
                static const char *kNames[] = {"host sync", "vram copy", "palette", "texture upload", "triangle setup", "binning",
                                               "shading", "readback", "vsync"};
                std::fprintf(stderr, "[gpu-times] ms/vsync:");
                for (int i = 0; i < int(TimestampType::Count); ++i)
                {
                    const double t = s.gs.get_accumulated_timestamps(TimestampType(i));
                    std::fprintf(stderr, " %s %.2f", kNames[i], (t - s_last[i]) * 1000.0 / s_gpuEvery);
                    s_last[i] = t;
                }
                std::fprintf(stderr, " | per vsync: %llu primitives, %llu passes, %llu copies\n", (unsigned long long)(s_prims / s_gpuEvery),
                             (unsigned long long)(s_passes / s_gpuEvery), (unsigned long long)(s_copies / s_gpuEvery));
                s_prims = s_passes = s_copies = 0;
            }
        }
        // LOCAL DEBUG: PS2X_PGS_SYNC=1 waits for the GPU every frame (a software Vulkan driver falls behind and queues
        // work without bound otherwise).
        static const bool s_sync = std::getenv("PS2X_PGS_SYNC") != nullptr;
        if (s_sync)
            s.device.wait_idle();
    }

    // LOCAL PATCH: paraLLEl-GS on its own thread (PS2X_PGS_THREAD=0 turns it off). The threads that feed the GS (VIF1+VU1,
    // GIF, the game's host writes, VSync markers) only copy each packet into one ordered queue; the GS thread replays it.
    // A VSync carries the privileged registers as they were when it was queued. Reads of the GS (readVram, shutdown)
    // wait for the queue to empty first. The producers wait when the GS thread is more than PS2X_PGS_THREAD_LAG VSyncs
    // (default 2) or 64 MiB behind.
    namespace
    {
        enum : uint32_t { RecGif = 1, RecVsync = 2, RecState = 3 };
        struct RecHeader
        {
            uint32_t kind, path, size, pad;
        };
        static_assert(sizeof(RecHeader) == 16, "records stay 16-byte aligned");

        struct GsQueue
        {
            std::mutex mutex;
            std::condition_variable work;  // the GS thread waits for records
            std::condition_variable space; // producers wait for room, drain() for an empty queue
            std::vector<uint8_t> pending;
            std::vector<uint8_t> spare;
            uint32_t queuedVsyncs = 0; // in pending and in the batch being replayed
            bool busy = false;
            bool sleeping = false; // the GS thread waits on work
            uint32_t maxVsyncs = 2;
            // Stats for the [pgs-thread] line.
            uint64_t waitNs = 0, waits = 0, batches = 0, replayNs = 0, peakBytes = 0, vsyncs = 0;
        };

        GsQueue &gsQueue()
        {
            static GsQueue *q = new GsQueue; // never destroyed, like State
            return *q;
        }

        uint64_t nowNs()
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count());
        }

        // PS2X_GS_RECORD / PS2X_GS_REPLAY (gs_pgs.h). The file: "GSREC2", the register state, 4 MiB of GS memory, then the
        // queue's records as they are.
        constexpr char kRecordMagic[8] = {'G', 'S', 'R', 'E', 'C', '2', 0, 0};
        constexpr size_t kVramBytes = 4u * 1024u * 1024u;
        static_assert(std::is_trivially_copyable_v<RegisterState>);
        std::vector<uint8_t> g_replayData; // the whole file
        constexpr size_t kReplayRecords = sizeof(kRecordMagic) + sizeof(RegisterState) + kVramBytes;

        // GS thread, before a record is played (and after it, for a VSync): writes it to the recording.
        void recordNote(State &s, const RecHeader &h, const uint8_t *payload, bool after)
        {
            static const char *s_path = std::getenv("PS2X_GS_RECORD");
            if (!s_path || !*s_path)
                return;
            static const auto number = [](const char *name, uint64_t fallback)
            { const char *v = std::getenv(name); return v ? std::strtoull(v, nullptr, 10) : fallback; };
            static const uint64_t s_from = number("PS2X_GS_RECORD_FROM", 0);
            static uint64_t s_left = number("PS2X_GS_RECORD_COUNT", 300);
            static FILE *s_file = nullptr;
            if (!s_left)
                return;
            // With PS2X_LIVE=<dir> the recording runs while <dir>/rec exists (looked at every 16 vsyncs).
            static const std::string s_live = []() { const char *v = std::getenv("PS2X_LIVE"); return v ? std::string(v) + "/rec" : std::string(); }();
            static uint32_t s_look = 0u;
            static bool s_liveOn = false;
            if (after && !s_live.empty() && (++s_look & 15u) == 0u)
                s_liveOn = std::filesystem::exists(s_live);
            if (!after)
            {
                if (s_file)
                {
                    std::fwrite(&h, sizeof(h), 1, s_file);
                    std::fwrite(payload, 1, (h.size + 15u) & ~15u, s_file);
                }
                return;
            }
            if (!s_file)
            {
                Priv priv;
                std::memcpy(&priv, payload, sizeof(priv));
                if (s_live.empty() ? priv.vsyncTick < s_from : !s_liveOn)
                    return;
                s_file = std::fopen(s_path, "wb");
                if (!s_file)
                {
                    s_left = 0;
                    return;
                }
                std::lock_guard<std::mutex> lock(s.mutex);
                s.gs.flush();
                std::fwrite(kRecordMagic, 1, sizeof(kRecordMagic), s_file);
                std::fwrite(&s.gs.get_register_state(), sizeof(RegisterState), 1, s_file);
                std::fwrite(s.gs.map_vram_read(0, kVramBytes), 1, kVramBytes, s_file);
                return;
            }
            if (--s_left == 0 || (!s_live.empty() && !s_liveOn))
            {
                s_left = 0;
                std::fclose(s_file);
                std::fprintf(stderr, "[gs-record] done: %s\n", s_path);
            }
        }

        void gsThreadMain()
        {
            ps2x::sysstats::startProfilerForCurrentThread("PGS thread"); // only with PS2X_PROFILE
            GsQueue &q = gsQueue();
            State &s = state();
            std::vector<uint8_t> batch;
            static const bool s_gapLog = std::getenv("PS2X_GAP_LOG") != nullptr;
            uint64_t gapVsync = 0;
            double gapBusy = 0.0, gapWorst = 0.0;
            for (;;)
            {
                {
                    std::unique_lock<std::mutex> lock(q.mutex);
                    q.sleeping = true;
                    q.work.wait(lock, [&q]() { return !q.pending.empty(); });
                    q.sleeping = false;
                    batch.swap(q.pending);
                    q.pending.swap(q.spare); // the spare keeps its capacity for the producers
                    q.busy = true;
                    ++q.batches;
                }
                q.space.notify_all();
                const uint64_t t0 = nowNs();
                size_t off = 0;
                while (off + sizeof(RecHeader) <= batch.size())
                {
                    RecHeader h;
                    std::memcpy(&h, batch.data() + off, sizeof(h));
                    const uint8_t *payload = batch.data() + off + sizeof(h);
                    off += sizeof(h) + ((h.size + 15u) & ~15u);
                    recordNote(s, h, payload, false);
                    const uint64_t recStart = s_gapLog ? nowNs() : 0;
                    if (h.kind == RecState)
                    {
                        std::lock_guard<std::mutex> lock(s.mutex);
                        if (startLocked(s))
                        {
                            const uint8_t *at = g_replayData.data() + sizeof(kRecordMagic);
                            s.gs.flush();
                            std::memcpy(&s.gs.get_register_state(), at, sizeof(RegisterState));
                            std::memcpy(s.gs.map_vram_write(0, kVramBytes), at + sizeof(RegisterState), kVramBytes);
                            s.gs.end_vram_write(0, kVramBytes);
                            s.gs.clobber_register_state();
                        }
                    }
                    else if (h.kind == RecGif)
                    {
                        std::lock_guard<std::mutex> lock(s.mutex);
                        gifTransferLocked(s, h.path, payload, h.size);
                    }
                    else if (h.kind == RecVsync)
                    {
                        Priv priv;
                        std::memcpy(&priv, payload, sizeof(priv));
                        {
                            std::lock_guard<std::mutex> lock(s.mutex);
                            vsyncLocked(s, priv);
                        }
                        {
                            std::lock_guard<std::mutex> lock(q.mutex);
                            --q.queuedVsyncs;
                        }
                        q.space.notify_all();
                        recordNote(s, h, payload, true);
                    }
                    // LOCAL DEBUG: PS2X_GAP_LOG=1: single packets that took long, and late vsyncs (same clock as [gap-win]).
                    if (s_gapLog)
                    {
                        const uint64_t recEnd = nowNs();
                        const double took = static_cast<double>(recEnd - recStart) / 1e6;
                        gapBusy += took;
                        gapWorst = std::max(gapWorst, took);
                        if (took > 8.0)
                            std::fprintf(stderr, "[gap-gs] at %.0f: one %s (path %u, %u bytes) took %.1f ms\n", recEnd / 1e6,
                                         h.kind == RecGif ? "packet" : h.kind == RecVsync ? "vsync" : "state", h.path, h.size, took);
                        if (h.kind == RecVsync)
                        {
                            if (gapVsync && recEnd - gapVsync > 25000000ull)
                                std::fprintf(stderr, "[gap-gs] at %.0f: vsync %.1f ms after the last one, busy %.1f of them, worst packet %.1f\n",
                                             recEnd / 1e6, (recEnd - gapVsync) / 1e6, gapBusy, gapWorst);
                            gapVsync = recEnd;
                            gapBusy = gapWorst = 0.0;
                        }
                    }
                }
                const uint64_t t1 = nowNs();
                batch.clear();
                {
                    std::lock_guard<std::mutex> lock(q.mutex);
                    if (q.spare.capacity() < batch.capacity())
                        q.spare.swap(batch);
                    q.busy = false;
                    q.replayNs += t1 - t0;
                }
                q.space.notify_all();
            }
        }

        bool threaded()
        {
            static const bool s_threaded = []()
            {
                const char *value = std::getenv("PS2X_PGS_THREAD");
                if (value && value[0] == '0')
                {
                    std::fprintf(stderr, "[pgs] GS thread off (PS2X_PGS_THREAD=0)\n");
                    return false;
                }
                if (const char *lag = std::getenv("PS2X_PGS_THREAD_LAG"))
                    gsQueue().maxVsyncs = static_cast<uint32_t>(std::max(1, std::atoi(lag)));
                std::thread(gsThreadMain).detach();
                std::fprintf(stderr, "[pgs] GS thread on, up to %u VSyncs behind\n", gsQueue().maxVsyncs);
                return true;
            }();
            return s_threaded;
        }

        void enqueue(uint32_t kind, uint32_t path, const void *data, uint32_t size)
        {
            constexpr size_t kMaxBytes = 64u * 1024u * 1024u;
            constexpr size_t kWakeBytes = 64u * 1024u;
            bool wake = false;
            GsQueue &q = gsQueue();
            const size_t bytes = sizeof(RecHeader) + ((size + 15u) & ~15u);
            {
                std::unique_lock<std::mutex> lock(q.mutex);
                const auto full = [&q, kind, bytes]()
                {
                    if (kind == RecVsync && q.queuedVsyncs >= q.maxVsyncs)
                        return true;
                    return !q.pending.empty() && q.pending.size() + bytes > kMaxBytes;
                };
                if (full())
                {
                    const uint64_t t0 = nowNs();
                    q.space.wait(lock, [&full]() { return !full(); });
                    q.waitNs += nowNs() - t0;
                    ++q.waits;
                }
                const size_t at = q.pending.size();
                // The GS thread is woken for a VSync or once 64 KiB wait (a wake-up per packet cost the VIF1 thread ~6%).
                q.pending.resize(at + bytes);
                RecHeader h{kind, path, size, 0u};
                std::memcpy(q.pending.data() + at, &h, sizeof(h));
                std::memcpy(q.pending.data() + at + sizeof(h), data, size);
                q.peakBytes = std::max<uint64_t>(q.peakBytes, q.pending.size());
                wake = q.sleeping && (kind == RecVsync || q.pending.size() >= kWakeBytes);
                if (kind == RecVsync)
                {
                    ++q.queuedVsyncs;
                    if (++q.vsyncs % 600u == 0u)
                    {
                        std::fprintf(stderr, "[pgs-thread] last 600 vsyncs: replay %.1f ms/vsync, producers waited %.1f ms in all (%llu times), "
                                             "%llu batches, peak %.2f MiB queued\n",
                                     q.replayNs / 1e6 / 600.0, q.waitNs / 1e6, (unsigned long long)q.waits,
                                     (unsigned long long)q.batches, q.peakBytes / (1024.0 * 1024.0));
                        q.replayNs = q.waitNs = q.waits = q.batches = q.peakBytes = 0;
                    }
                }
            }
            if (wake)
                q.work.notify_one();
        }

        // Waits until the GS thread replayed everything queued so far.
        void drain()
        {
            if (!threaded())
                return;
            GsQueue &q = gsQueue();
            std::unique_lock<std::mutex> lock(q.mutex);
            if (q.sleeping && !q.pending.empty())
                q.work.notify_one();
            q.space.wait(lock, [&q]() { return q.pending.empty() && !q.busy; });
        }
    }

    static std::atomic<uint64_t> g_replayTick{0};

    bool replaying()
    {
        static const bool s_replay = []() { const char *v = std::getenv("PS2X_GS_REPLAY"); return v && *v; }();
        return s_replay;
    }

    uint64_t replayTick() { return g_replayTick.load(std::memory_order_relaxed); }

    void replayRun(const std::function<bool()> &stop)
    {
        const char *path = std::getenv("PS2X_GS_REPLAY");
        {
            std::ifstream in(path, std::ios::binary | std::ios::ate);
            if (in)
            {
                g_replayData.resize(static_cast<size_t>(in.tellg()));
                in.seekg(0);
                in.read(reinterpret_cast<char *>(g_replayData.data()), static_cast<std::streamsize>(g_replayData.size()));
            }
        }
        if (g_replayData.size() <= kReplayRecords || std::memcmp(g_replayData.data(), kRecordMagic, sizeof(kRecordMagic)) != 0 ||
            !threaded())
        {
            std::fprintf(stderr, "[gs-replay] cannot play %s\n", path);
            return;
        }
        const char *secsEnv = std::getenv("PS2X_GS_REPLAY_SECS");
        const double secs = secsEnv ? std::atof(secsEnv) : 20.0;
        const bool fast = std::getenv("PS2X_GS_REPLAY_FAST") != nullptr;
        enqueue(RecState, 0u, g_replayData.data(), 0u);
        drain(); // the device starts here (shaders): not counted
        using clock = std::chrono::steady_clock;
        const auto start = clock::now();
        auto next = start;
        const auto period = std::chrono::nanoseconds(16683333);
        size_t off = kReplayRecords;
        // PS2X_GS_REPLAY_FAST=<n>: the first pass (textures loading) is not timed, then n whole passes are, so two runs
        // always compare the same work.
        const uint64_t wantedPasses = fast ? std::max<uint64_t>(1, std::strtoull(std::getenv("PS2X_GS_REPLAY_FAST"), nullptr, 10)) : 0;
        uint64_t passes = 0, passVsyncs = 0;
        auto passStart = start;
        uint64_t vsyncs = 0, late = 0;
        while (!stop() && std::chrono::duration<double>(clock::now() - start).count() < secs)
        {
            RecHeader h;
            if (off + sizeof(h) > g_replayData.size())
            {
                off = kReplayRecords;
                if (fast)
                {
                    drain();
                    if (passes == 0)
                    {
                        passStart = clock::now();
                        passVsyncs = vsyncs;
                    }
                    else if (passes == wantedPasses)
                    {
                        const double ms = std::chrono::duration<double, std::milli>(clock::now() - passStart).count();
                        std::fprintf(stderr, "[gs-replay] %.2f ms per vsync (%llu timed)\n", ms / double(vsyncs - passVsyncs),
                                     (unsigned long long)(vsyncs - passVsyncs));
                        break;
                    }
                    ++passes;
                }
                enqueue(RecState, 0u, g_replayData.data(), 0u);
            }
            std::memcpy(&h, g_replayData.data() + off, sizeof(h));
            const size_t bytes = sizeof(h) + ((h.size + 15u) & ~15u);
            if (off + bytes > g_replayData.size())
            {
                off = g_replayData.size();
                continue;
            }
            enqueue(h.kind, h.path, g_replayData.data() + off + sizeof(h), h.size);
            off += bytes;
            if (h.kind != RecVsync)
                continue;
            ++vsyncs;
            g_replayTick.fetch_add(1, std::memory_order_relaxed);
            if (fast)
                continue;
            next += period;
            const auto now = clock::now();
            if (now > next + period)
            {
                ++late; // behind: the game would run slow here
                next = now;
            }
            std::this_thread::sleep_until(next);
        }
        drain();
        const double took = std::chrono::duration<double>(clock::now() - start).count();
        std::fprintf(stderr, "[gs-replay] %llu vsyncs in %.1f s = %.1f per second, %llu late\n", (unsigned long long)vsyncs, took,
                     vsyncs / took, (unsigned long long)late);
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
        sizeBytes &= ~15u;
        if (threaded())
            return enqueue(RecGif, path, data, sizeBytes);
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        gifTransferLocked(s, path, data, sizeBytes);
    }

    void vsync()
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::vsync();
        if (!active())
            return;
        const GSRegisters *regs = g_regs.load(std::memory_order_acquire);
        if (!regs)
            return;
        const Priv priv = snapshot(*regs);
        if (threaded())
            return enqueue(RecVsync, 0u, &priv, sizeof(priv));
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        vsyncLocked(s, priv);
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
        std::lock_guard<std::mutex> lock(s.frameMutex); // never s.mutex: see State::frameMutex
        if (!s.frameFresh)
            return false;
        rgba.swap(s.frame);
        width = s.frameWidth;
        height = s.frameHeight;
        field = s.frameField;
        s.frameFresh = false;
        g_takenBorn.store(s.frameBorn, std::memory_order_relaxed);
        return true;
    }

    bool queuedPictures() { return ps2x::pcsx2gs::wanted(); }

    bool frameWaiting()
    {
        State &s = state();
        std::lock_guard<std::mutex> lock(s.frameMutex);
        return s.frameFresh;
    }

    double takenFrameAgeMs()
    {
        const uint64_t born = g_takenBorn.load(std::memory_order_relaxed);
        return born ? (nowNs() - born) / 1e6 : 0.0;
    }

    void waitFrame(double ms)
    {
        State &s = state();
        std::unique_lock<std::mutex> lock(s.frameMutex);
        s.frameReady.wait_for(lock, std::chrono::duration<double, std::milli>(ms), [&s]() { return s.frameFresh; });
    }

    bool readVram(uint8_t *dst, uint32_t sizeBytes)
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::readVram(dst, sizeBytes);
        if (!dst || !active())
            return false;
        drain();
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

    uint64_t hdTextureKey(uint32_t tbp0, uint32_t psm)
    {
        if (ps2x::pcsx2gs::wanted() || !active())
            return 0;
        drain();
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (!startLocked(s))
            return 0;
        return s.gs.hd_key_for(tbp0, psm);
    }

    void shutdown()
    {
        if (ps2x::pcsx2gs::wanted())
            return ps2x::pcsx2gs::shutdown();
        if (active())
            drain();
        State &s = state();
        std::lock_guard<std::mutex> lock(s.mutex);
        if (s.started)
        {
            waitLanded(s);
            s.device.wait_idle();
            savePipelineCacheLocked(s, true);
        }
    }
}
