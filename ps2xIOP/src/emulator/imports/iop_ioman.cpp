#include "iop_ioman.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../services/iop_rpc.h"
#include "ps2x/iop/iop_host.h"

#include <cstdio>
#include <cstdlib>

#include <algorithm>

namespace ps2x::iop::detail
{
    IopIoman::IopIoman(IopHost &host, IopMemory &memory) noexcept
        : m_host(host), m_memory(memory)
    {
    }

    void IopIoman::reset()
    {
        m_devices.clear();
        for (OpenFile &file : m_files)
        {
            if (file.used && file.handle != 0u)
                m_host.closeHostFile(file.handle);
        }
        m_files.clear();
    }

    bool IopIoman::dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor)
    {
        constexpr size_t kMaxDevices = 16u;
        const uint32_t a0 = cpu.gpr[4];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        static const bool s_trace = std::getenv("PS2X_IOP_IOMAN_TRACE") != nullptr;
        const auto fileAt = [&](uint32_t fd) -> OpenFile *
        {
            const uint32_t index = fd - 1u;
            return (fd != 0u && index < m_files.size() && m_files[index].used) ? &m_files[index] : nullptr;
        };

        switch (ordinal)
        {
        case 4: // open(name, flags): files on the CD / host, read-only (the .hack BGM driver SEWORDS streams with it).
        {
            const std::string guestPath = m_memory.readString(a0, 256u);
            const std::string hostPath = m_host.translateGuestPath(guestPath);
            const uint64_t handle = hostPath.empty() ? 0u : m_host.openHostFile(hostPath);
            if (handle == 0u)
            {
                if (s_trace)
                    std::fprintf(stderr, "[iop:ioman] open '%s' failed\n", guestPath.c_str());
                setV0(0xFFFFFFFEu); // -ENOENT
                return true;
            }
            OpenFile file;
            file.handle = handle;
            file.used = true;
            (void)m_host.hostFileSize(handle, file.size);
            size_t slot = 0u;
            while (slot < m_files.size() && m_files[slot].used)
                ++slot;
            if (slot == m_files.size())
                m_files.push_back(file);
            else
                m_files[slot] = file;
            if (s_trace)
                std::fprintf(stderr, "[iop:ioman] open '%s' -> fd %zu size %llu\n", guestPath.c_str(), slot + 1u,
                             static_cast<unsigned long long>(file.size));
            setV0(static_cast<uint32_t>(slot + 1u));
            return true;
        }
        case 5: // close(fd)
        {
            if (OpenFile *file = fileAt(a0))
            {
                m_host.closeHostFile(file->handle);
                *file = OpenFile{};
                setV0(0u);
            }
            else
            {
                setV0(0xFFFFFFF7u); // -EBADF
            }
            return true;
        }
        case 6: // read(fd, buffer, size)
        {
            OpenFile *file = fileAt(a0);
            if (!file)
            {
                setV0(0xFFFFFFF7u);
                return true;
            }
            const uint32_t buffer = cpu.gpr[5];
            const uint32_t size = cpu.gpr[6];
            const uint64_t available = file->position < file->size ? file->size - file->position : 0u;
            const size_t wanted = static_cast<size_t>(std::min<uint64_t>(size, available));
            std::vector<uint8_t> data(wanted);
            size_t got = 0u;
            if (wanted != 0u && !m_host.readHostFile(file->handle, file->position, data.data(), wanted, got))
                got = 0u;
            if (got != 0u && !m_memory.writeRam(buffer, data.data(), got))
            {
                setV0(0xFFFFFFFBu); // -EIO
                return true;
            }
            file->position += got;
            if (s_trace)
                std::fprintf(stderr, "[iop:ioman] read fd %u -> %zu/%u at %08x\n", a0, got, size, buffer);
            setV0(static_cast<uint32_t>(got));
            return true;
        }
        case 7: // write: the CD is read-only
            setV0(0xFFFFFFFBu);
            return true;
        case 8: // lseek(fd, offset, whence)
        {
            OpenFile *file = fileAt(a0);
            if (!file)
            {
                setV0(0xFFFFFFF7u);
                return true;
            }
            const int64_t offset = static_cast<int32_t>(cpu.gpr[5]);
            const uint32_t whence = cpu.gpr[6];
            int64_t base = 0;
            if (whence == 1u)
                base = static_cast<int64_t>(file->position);
            else if (whence == 2u)
                base = static_cast<int64_t>(file->size);
            const int64_t target = base + offset;
            if (target < 0)
            {
                setV0(0xFFFFFFEAu); // -EINVAL
                return true;
            }
            file->position = static_cast<uint64_t>(target);
            setV0(static_cast<uint32_t>(file->position));
            return true;
        }
        case 31: // devctl(name, cmd, arg, arglen, buf, buflen): SEWORDS asks "cdrom0:" for the error code (0x4320,
                 // CDIOC_GETERROR) after every read; answer "no error" by zero-filling the output buffer.
        {
            const uint32_t sp = cpu.gpr[29];
            const uint32_t buf = m_memory.read32(sp + 0x10u);
            const uint32_t buflen = m_memory.read32(sp + 0x14u);
            if (buf != 0u && buflen != 0u && buflen <= 256u)
            {
                for (uint32_t i = 0u; i < buflen; ++i)
                    m_memory.write8(buf + i, 0u);
                if (cpu.gpr[5] == 0x4325u && buflen >= 4u) // CDIOC_DISKRDY: SCECdComplete (drive ready)
                    m_memory.write32(buf, 2u);
            }
            if (s_trace)
                std::fprintf(stderr, "[iop:ioman] devctl cmd=%x buf=%08x len=%u\n", cpu.gpr[5], buf, buflen);
            setV0(0u);
            return true;
        }
        case 20: // AddDrv
        {
            if (a0 == 0u || m_devices.size() >= kMaxDevices)
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            const uint32_t nameAddress = m_memory.read32(a0);
            const uint32_t operations = m_memory.read32(a0 + 16u);
            const std::string name = m_memory.readString(nameAddress, 64u);
            if (nameAddress == 0u || operations == 0u || name.empty())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            m_devices.push_back({a0, cpu.gpr[28], name});
            const uint32_t init = m_memory.read32(operations);
            if (init != 0u)
            {
                const int32_t result = static_cast<int32_t>(
                    executor.executeGuestFunction(init, a0, 0u, 0u, 0u, cpu.gpr[28]));
                if (result < 0)
                {
                    m_devices.pop_back();
                    setV0(0xFFFFFFFFu);
                    return true;
                }
            }

            setV0(0u);
            return true;
        }
        case 21: // DelDrv
        {
            const std::string name = m_memory.readString(a0, 64u);
            const auto device = std::find_if(
                m_devices.begin(), m_devices.end(),
                [&](const Device &candidate)
                { return candidate.name == name; });
            if (device == m_devices.end())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            const uint32_t operations = m_memory.read32(device->address + 16u);
            const uint32_t deinit = operations != 0u ? m_memory.read32(operations + 4u) : 0u;
            if (deinit != 0u)
                (void)executor.executeGuestFunction(deinit, device->address, 0u, 0u, 0u, device->gp);
            m_devices.erase(device);
            setV0(0u);
            return true;
        }
        default:
            return false;
        }
    }
}
