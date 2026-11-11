#include "iop_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>


// LOCAL DEBUG: the last SPU2 transfer events (ATTR/ADMAS writes, DMA4/7 starts and completions). The sound driver's
// "VoisTrans Error" (sceSdVoiceTrans refusing because the core still looks busy) prints them with the state at that moment.
#include <cstdarg>
#include <mutex>
namespace
{
    std::mutex g_spuNoteMutex;
    char g_spuNotes[96][160];
    unsigned g_spuNoteNext = 0;
}
void ps2xIopSpuNote(const char *fmt, ...)
{
    std::lock_guard<std::mutex> lock(g_spuNoteMutex);
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(g_spuNotes[g_spuNoteNext % 96u], sizeof(g_spuNotes[0]), fmt, args);
    va_end(args);
    ++g_spuNoteNext;
}
static void ps2xIopSpuNotesDump()
{
    std::lock_guard<std::mutex> lock(g_spuNoteMutex);
    const unsigned count = g_spuNoteNext < 96u ? g_spuNoteNext : 96u;
    for (unsigned i = g_spuNoteNext - count; i < g_spuNoteNext; ++i)
        std::fprintf(stderr, "[spu-note] %s\n", g_spuNotes[i % 96u]);
}

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kDmaSpu0Chcr = 0x1F8010C8u;
        constexpr uint32_t kDmaSpu1Chcr = 0x1F801508u;
        constexpr uint32_t kDmaStart = 1u << 24u;
        constexpr int kDmaSpu0Irq = 0x24;
        constexpr int kDmaSpu1Irq = 0x28;

        uint32_t alignUp(uint32_t value, uint32_t alignment)
        {
            return (value + alignment - 1u) & ~(alignment - 1u);
        }
    }

    IopMemory::IopMemory()
        : m_ram(RamSize), m_owned(RamSize), m_scratch(ScratchSize)
    {
        reset();
    }

    void IopMemory::reset()
    {
        std::fill(m_ram.begin(), m_ram.end(), uint8_t{0});
        std::fill(m_owned.begin(), m_owned.end(), uint8_t{0});
        std::fill(m_scratch.begin(), m_scratch.end(), uint8_t{0});
        m_hardware.clear();
        m_allocations.clear();
        m_heapCursor = HeapBase;
        m_interruptStatus = 0;
        m_interruptMask = 0;
        m_interruptControl = 1;
        m_dmaStart.reset();
        m_spuAutoDma = {};
        attachSpu2();
        m_spu2.reset();
    }

    void IopMemory::attachSpu2()
    {
        // LOCAL PATCH: PCSX2's SPU2 core works on the DMA 4/7 registers directly (MADR, BCR, CHCR, TADR). The map's
        // nodes stay put until the next clear(), so it gets pointers to them after every reset.
        uint32_t *const dma4[4] = {&m_hardware[kDmaSpu0Chcr - 8u], &m_hardware[kDmaSpu0Chcr - 4u], &m_hardware[kDmaSpu0Chcr],
                                   &m_hardware[kDmaSpu0Chcr + 4u]};
        uint32_t *const dma7[4] = {&m_hardware[kDmaSpu1Chcr - 8u], &m_hardware[kDmaSpu1Chcr - 4u], &m_hardware[kDmaSpu1Chcr],
                                   &m_hardware[kDmaSpu1Chcr + 4u]};
        m_spu2.attachPcsx2(m_ram.data(), dma4, dma7, m_cycleCounter);
    }

    uint8_t IopMemory::read8Slow(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
            return m_ram[phys];
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
            return m_scratch[phys - ScratchBase];
        const uint32_t value = readHardware32(phys & ~3u);
        return static_cast<uint8_t>(value >> ((phys & 3u) * 8u));
    }

    uint16_t IopMemory::read16Slow(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            uint16_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        uint16_t spuValue = 0u;
        if (Spu2::isRegister(phys) && (phys & 1u) == 0u && m_spu2.read16(phys, spuValue))
            return spuValue;
        return static_cast<uint16_t>(read8(address) | (static_cast<uint16_t>(read8(address + 1u)) << 8u));
    }

    uint32_t IopMemory::read32Slow(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            uint32_t value;
            std::memcpy(&value, m_ram.data() + phys, sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            uint32_t value;
            std::memcpy(&value, m_scratch.data() + (phys - ScratchBase), sizeof(value));
            return value;
        }
        if ((phys & 3u) == 0u && isHardwareAddress(phys))
        {
            if (Spu2::isRegister(phys))
                return static_cast<uint32_t>(read16(phys)) | (static_cast<uint32_t>(read16(phys + 2u)) << 16u);
            return readHardware32(phys);
        }

        return static_cast<uint32_t>(read8(address)) |
               (static_cast<uint32_t>(read8(address + 1u)) << 8u) |
               (static_cast<uint32_t>(read8(address + 2u)) << 16u) |
               (static_cast<uint32_t>(read8(address + 3u)) << 24u);
    }

    void IopMemory::write8Slow(uint32_t address, uint8_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys < RamSize)
        {
            m_ram[phys] = value;
            markOwned(phys, sizeof(value));
            return;
        }
        if (phys >= ScratchBase && phys < ScratchBase + ScratchSize)
        {
            m_scratch[phys - ScratchBase] = value;
            return;
        }
        const uint32_t aligned = phys & ~3u;
        uint32_t current = readHardware32(aligned);
        const uint32_t shift = (phys & 3u) * 8u;
        current = (current & ~(0xFFu << shift)) | (static_cast<uint32_t>(value) << shift);
        writeHardware32(aligned, current);
    }

    void IopMemory::write16Slow(uint32_t address, uint16_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys + 1u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        if (Spu2::isRegister(phys) && (phys & 1u) == 0u)
        {
            if (m_cycleCounter)
                m_spu2.advanceTo(*m_cycleCounter);
            m_spu2.write16(phys, value);
            noteSpuWrite(phys, value);
        }
    }

    void IopMemory::write32Slow(uint32_t address, uint32_t value)
    {
        const uint32_t phys = physicalAddress(address);
        if ((phys & 3u) == 0u && phys + 3u < RamSize)
        {
            std::memcpy(m_ram.data() + phys, &value, sizeof(value));
            markOwned(phys, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u && phys >= ScratchBase && phys + 3u < ScratchBase + ScratchSize)
        {
            std::memcpy(m_scratch.data() + (phys - ScratchBase), &value, sizeof(value));
            return;
        }
        if ((phys & 3u) == 0u)
        {
            writeHardware32(phys, value);
            if (Spu2::isRegister(phys))
            {
                if (m_cycleCounter)
                    m_spu2.advanceTo(*m_cycleCounter);
                m_spu2.write16(phys, static_cast<uint16_t>(value));
                m_spu2.write16(phys + 2u, static_cast<uint16_t>(value >> 16u));
                noteSpuWrite(phys, static_cast<uint16_t>(value));
                noteSpuWrite(phys + 2u, static_cast<uint16_t>(value >> 16u));
            }
            return;
        }
        write8(address, static_cast<uint8_t>(value));
        write8(address + 1u, static_cast<uint8_t>(value >> 8u));
        write8(address + 2u, static_cast<uint8_t>(value >> 16u));
        write8(address + 3u, static_cast<uint8_t>(value >> 24u));
    }

    bool IopMemory::readRam(uint32_t address, void *destination, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if ((!destination && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
            std::memcpy(destination, m_ram.data() + phys, size);
        return true;
    }

    bool IopMemory::writeRam(uint32_t address, const void *source, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if ((!source && size != 0u) || phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            // LOCAL DEBUG (right-ear static, PS2X_IOP_WATCH=1): bulk writes (EE -> IOP transfers, host copies) that land in the
            // sound chip's AutoDMA stream blocks (IOP RAM 0x7b500..0x7c500), once a second, split left / right.
            if (phys < 0x7c500u && phys + size > 0x7b500u)
            {
                static const bool s_on = []() { const char *e = std::getenv("PS2X_IOP_WATCH"); return e && e[0] == '1'; }();
                if (s_on)
                {
                    static uint64_t s_calls[2] = {}, s_bytes[2] = {};
                    static uint32_t s_lastDst[2] = {}, s_lastSize[2] = {};
                    static auto s_start = std::chrono::steady_clock::now();
                    const int side = static_cast<int>((phys >> 9u) & 1u);
                    ++s_calls[side];
                    s_bytes[side] += size;
                    s_lastDst[side] = phys;
                    s_lastSize[side] = static_cast<uint32_t>(size);
                    const auto now = std::chrono::steady_clock::now();
                    if (std::chrono::duration<double>(now - s_start).count() >= 1.0)
                    {
                        s_start = now;
                        for (int sd = 0; sd < 2; ++sd)
                            std::fprintf(stderr, "[iop-ramwrite] %s stream blocks, last second: %llu bulk writes, %llu bytes (last dst 0x%x size %u)\n",
                                         sd ? "RIGHT" : "left", static_cast<unsigned long long>(s_calls[sd]),
                                         static_cast<unsigned long long>(s_bytes[sd]), s_lastDst[sd], s_lastSize[sd]);
                        s_calls[0] = s_calls[1] = s_bytes[0] = s_bytes[1] = 0;
                    }
                }
            }
            std::memcpy(m_ram.data() + phys, source, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::zeroRam(uint32_t address, size_t size)
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        if (size != 0u)
        {
            std::memset(m_ram.data() + phys, 0, size);
            markOwned(phys, size);
        }
        return true;
    }

    bool IopMemory::ownsRamRange(uint32_t address, size_t size) const
    {
        const uint32_t phys = physicalAddress(address);
        if (phys > RamSize || size > RamSize - phys)
            return false;
        // LOCAL PATCH: IOP DMA and SIF transfers reach all of IOP RAM on hardware. .hack's sound driver keeps buffers that
        // no allocation covers (static areas set up by its own code), and refusing them made reads and transfers fail
        // forever. PS2X_IOP_STRICT_OWNED=1 restores the ownership check for debugging.
        static const bool s_strict = []() { const char *e = std::getenv("PS2X_IOP_STRICT_OWNED"); return e && e[0] == '1'; }();
        if (!s_strict)
            return true;
        return std::all_of(m_owned.begin() + phys, m_owned.begin() + phys + size,
                           [](uint8_t value)
                           { return value != 0u; });
    }

    void IopMemory::markOwned(uint32_t address, size_t size)
    {
        if (address > RamSize || size > RamSize - address)
            return;
        std::fill(m_owned.begin() + address, m_owned.begin() + address + size, uint8_t{1});
    }

    bool IopMemory::isHardwareAddress(uint32_t address) const
    {
        const uint32_t phys = physicalAddress(address);
        return (phys >= HardwareBase && phys < HardwareEnd) ||
               (phys >= Spu2Base && phys < Spu2End) ||
               (phys >= SifBase && phys < SifEnd);
    }

    uint32_t IopMemory::readHardware32(uint32_t address) const
    {
        if ((address == kDmaSpu0Chcr - 8u || address == kDmaSpu1Chcr - 8u) && m_cycleCounter)
        {
            const uint32_t core = address == kDmaSpu1Chcr - 8u ? 1u : 0u;
            static const bool s_staticMadr = std::getenv("PS2X_SPU2_STATIC_MADR") != nullptr;
            if (m_spu2.pcsx2() && !s_staticMadr)
            {
                if (const uint32_t at = m_spu2.pcsx2AutoDmaReadAddress(core); at != 0u)
                    return at;
            }
            const SpuAutoDma &dma = m_spuAutoDma[core];
            if (dma.active)
            {
                const uint64_t consumed = std::min<uint64_t>(dma.bytes, (*m_cycleCounter - dma.startCycle) / 768u * 4u);
                return dma.madr + static_cast<uint32_t>(consumed);
            }
        }
        const auto value = m_hardware.find(address);
        if (value != m_hardware.end())
            return value->second;
        switch (address)
        {
        case 0x1F801070u:
            return m_interruptStatus;
        case 0x1F801074u:
            return m_interruptMask;
        case 0x1F801078u:
            return m_interruptControl;
        default:
            return 0u;
        }
    }

    void IopMemory::writeHardware32(uint32_t address, uint32_t value)
    {
        switch (address)
        {
        case 0x1F801070u:
            m_interruptStatus &= value;
            return;
        case 0x1F801074u:
            m_interruptMask = value;
            return;
        case 0x1F801078u:
            m_interruptControl = value & 1u;
            return;
        default:
            break;
        }

        m_hardware[address] = value;
        if ((address != kDmaSpu0Chcr && address != kDmaSpu1Chcr) || (value & kDmaStart) == 0u)
            return;

        const bool secondCore = address == kDmaSpu1Chcr;
        if (m_spu2.pcsx2())
        {
            // LOCAL PATCH: PCSX2's SPU2 core runs the transfer (psxDma4/psxDma7). CHCR keeps its busy bit until the core
            // says the transfer is done (spu2DMA4Irq/spu2DMA7Irq clear it and raise the DMA interrupt), and MADR moves
            // as the core reads, which is what the sound driver polls.
            const uint32_t madr = m_hardware[address - 8u];
            const uint32_t bcr = m_hardware[address - 4u];
            ps2xIopSpuNote("c=%llu dma%c start madr=%06x bcr=%08x chcr=%08x", m_cycleCounter ? static_cast<unsigned long long>(*m_cycleCounter) : 0ull,
                           secondCore ? '7' : '4', madr, bcr, value);
            m_spu2.pcsx2DmaStart(secondCore ? 1u : 0u, madr, bcr, value);
            return;
        }
        m_hardware[address] = value & ~kDmaStart;

        const uint32_t statusAddress = 0x1F900344u + (secondCore ? 0x400u : 0u);
        const uint32_t alignedStatus = statusAddress & ~3u;
        const uint32_t shift = (statusAddress & 2u) * 8u;
        uint32_t status = 0u;
        if (const auto current = m_hardware.find(alignedStatus); current != m_hardware.end())
            status = current->second;
        status |= 0x80u << shift;
        m_hardware[alignedStatus] = status;

        const uint32_t blockControlAddress = address - sizeof(uint32_t);
        uint32_t blockControl = 0u;
        if (const auto current = m_hardware.find(blockControlAddress); current != m_hardware.end())
            blockControl = current->second;
        const uint32_t wordsPerBlock = std::max<uint32_t>(blockControl & 0xFFFFu, 1u);
        const uint32_t blockCount = std::max<uint32_t>(blockControl >> 16u, 1u);
        const uint64_t transferWords = static_cast<uint64_t>(wordsPerBlock) * blockCount;
        uint64_t delayCycles = std::max<uint64_t>(transferWords * 2u, 64u);

        // AutoDMA (ADMAS set for this core) streams PCM that the SPU2 consumes at
        // 48 kHz: one 32-bit word (a 16-bit stereo sample pair) per 768 IOP
        // cycles. Drivers such as CRI ADX derive their playback clock from the
        // DMA position (MADR via sceSdBlockTransStatus), so pace it in real time.
        const uint32_t core = secondCore ? 1u : 0u;
        uint32_t admas = 0u;
        if (const auto current = m_hardware.find(0x1F9001B0u + core * 0x400u); current != m_hardware.end())
            admas = current->second & 0xFFFFu;
        m_spuAutoDma[core] = {};
        if ((value & 1u) != 0u)
        {
            // Memory -> SPU2: AutoDMA streams PCM, otherwise data lands at TSA.
            uint32_t source = 0u;
            if (const auto current = m_hardware.find(address - 8u); current != m_hardware.end())
                source = physicalAddress(current->second);
            const uint64_t bytes = std::min<uint64_t>(transferWords * 4u, source < RamSize ? RamSize - source : 0u);
            if (m_cycleCounter)
                m_spu2.advanceTo(*m_cycleCounter);
            m_spu2.dmaWrite(core, m_ram.data() + source, static_cast<uint32_t>(bytes), admas != 0u);
        }
        if (admas != 0u && m_cycleCounter)
        {
            constexpr uint64_t kIopCyclesPerSample = 768u;
            delayCycles = transferWords * kIopCyclesPerSample;
            uint32_t madr = 0u;
            if (const auto current = m_hardware.find(address - 8u); current != m_hardware.end())
                madr = current->second;
            m_spuAutoDma[core] = SpuAutoDma{true, madr, *m_cycleCounter, transferWords * 4u};
        }
        m_dmaStart = DmaStart{
            secondCore ? kDmaSpu1Irq : kDmaSpu0Irq,
            delayCycles,
        };
    }

    std::optional<IopMemory::DmaStart> IopMemory::takeDmaStart() noexcept
    {
        std::optional<DmaStart> result = m_dmaStart;
        m_dmaStart.reset();
        return result;
    }

    uint32_t IopMemory::allocate(uint32_t size, uint32_t alignment, std::optional<uint32_t> fixed)
    {
        size = alignUp(std::max(size, 1u), 16u);
        alignment = std::max<uint32_t>(alignment, 4u);
        if (fixed)
        {
            const uint32_t address = *fixed;
            if (address < HeapBase || address + size > HeapLimit)
                return 0u;
            for (const auto &block : m_allocations)
                if (address < block.address + block.size && block.address < address + size)
                    return 0u;
            m_allocations.push_back({address, size});
            markOwned(address, size);
            return address;
        }

        // First fit from the bottom of the heap. Starting at the highest address ever handed out never reused freed
        // blocks: the movie player allocates 0x28010 bytes for every movie, so after four movies the heap ran out and
        // sceSifAllocIopHeap returned 0 (the stream then played IOP address 0: no music or voices from then on).
        uint32_t candidate = alignUp(HeapBase, alignment);
        for (;;)
        {
            bool overlap = false;
            for (const auto &block : m_allocations)
            {
                if (candidate < block.address + block.size && block.address < candidate + size)
                {
                    candidate = alignUp(block.address + block.size, alignment);
                    overlap = true;
                    break;
                }
            }
            if (!overlap)
                break;
        }
        if (candidate > HeapLimit || size > HeapLimit - candidate)
            return 0u;
        m_allocations.push_back({candidate, size});
        markOwned(candidate, size);
        m_heapCursor = std::max(m_heapCursor, candidate + size);
        return candidate;
    }

    bool IopMemory::freeAllocation(uint32_t address)
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        { return candidate.address == address; });
        if (block == m_allocations.end())
            return false;
        std::fill(m_owned.begin() + block->address,
                  m_owned.begin() + block->address + block->size,
                  uint8_t{0});
        m_allocations.erase(block);
        return true;
    }

    uint32_t IopMemory::maxFreeMemory() const
    {
        // The largest gap between allocations (the heap is first fit, so freed blocks count again).
        std::vector<std::pair<uint32_t, uint32_t>> used;
        used.reserve(m_allocations.size());
        for (const auto &block : m_allocations)
            if (block.address + block.size > HeapBase && block.address < HeapLimit)
                used.emplace_back(block.address, block.address + block.size);
        std::sort(used.begin(), used.end());
        uint32_t best = 0u, cursor = HeapBase;
        for (const auto &range : used)
        {
            if (range.first > cursor)
                best = std::max(best, range.first - cursor);
            cursor = std::max(cursor, range.second);
        }
        if (HeapLimit > cursor)
            best = std::max(best, HeapLimit - cursor);
        return best;
    }

    std::optional<IopMemory::Allocation> IopMemory::allocationContaining(uint32_t address) const
    {
        const auto block = std::find_if(m_allocations.begin(), m_allocations.end(),
                                        [&](const Allocation &candidate)
                                        {
                                            return address >= candidate.address &&
                                                   address < candidate.address + candidate.size;
                                        });
        if (block == m_allocations.end())
            return std::nullopt;
        return *block;
    }

    std::string IopMemory::readString(uint32_t address, size_t limit) const
    {
        std::string result;
        result.reserve(std::min<size_t>(limit, 64u));
        for (size_t i = 0; i < limit; ++i)
        {
            const char ch = static_cast<char>(read8(address + static_cast<uint32_t>(i)));
            if (ch == '\0')
                break;
            result.push_back(ch);
        }
        return result;
    }

    void IopMemory::noteSpuWrite(uint32_t phys, uint16_t value)
    {
        const uint32_t reg = phys & 0x3FFu;
        if (phys >= 0x1F900760u || (reg != 0x19Au && reg != 0x1B0u))
            return;
        ps2xIopSpuNote("c=%llu core%u %s=%04x", m_cycleCounter ? static_cast<unsigned long long>(*m_cycleCounter) : 0ull,
                       (phys >> 10) & 1u, reg == 0x19Au ? "ATTR" : "ADMAS", value);
    }

    void IopMemory::dumpSpuTransferState()
    {
        ps2xIopSpuNotesDump();
        uint16_t attr0 = 0, attr1 = 0, admas0 = 0, admas1 = 0;
        (void)m_spu2.read16(0x1F90019Au, attr0);
        (void)m_spu2.read16(0x1F90059Au, attr1);
        (void)m_spu2.read16(0x1F9001B0u, admas0);
        (void)m_spu2.read16(0x1F9005B0u, admas1);
        std::fprintf(stderr, "[spu-note] now c=%llu: core0 ATTR=%04x ADMAS=%04x DMA4 CHCR=%08x | core1 ATTR=%04x ADMAS=%04x DMA7 CHCR=%08x\n",
                     m_cycleCounter ? static_cast<unsigned long long>(*m_cycleCounter) : 0ull, attr0, admas0,
                     readHardware32(kDmaSpu0Chcr), attr1, admas1, readHardware32(kDmaSpu1Chcr));
    }
}
