#include "iop_ioman.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../services/iop_rpc.h"

#include <algorithm>

namespace ps2x::iop::detail
{
    IopIoman::IopIoman(IopMemory &memory) noexcept
        : m_memory(memory)
    {
    }

    void IopIoman::reset()
    {
        m_devices.clear();
        m_romMetadataDescriptors = {};
        m_romMetadataKnown = {};
    }

    bool IopIoman::dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor)
    {
        constexpr size_t kMaxDevices = 16u;
        const uint32_t a0 = cpu.gpr[4];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        switch (ordinal)
        {
        case 4: // Exact EESYNC/FILEIO read-only ROM metadata clients.
        {
            const std::string path = m_memory.readString(a0, 64u);
            if ((path != "rom0:SECRMAN" && path != "rom0:ROMVER") || cpu.gpr[5] != 1u ||
                !m_memory.ownsRamRange(a0, path.size() + 1u))
                return false;
            for (size_t fd = 0u; fd < m_romMetadataDescriptors.size(); ++fd)
            {
                if (!m_romMetadataDescriptors[fd])
                {
                    // The third Open argument is dynamic and unused for these
                    // read-only ROM clients; do not require a guessed zero.
                    const auto kind = path == "rom0:ROMVER" ? RomMetadataKind::Romver : RomMetadataKind::Secrman;
                    m_romMetadataDescriptors[fd] = RomMetadataDescriptor{kind, 0u};
                    m_romMetadataKnown[fd] = true;
                    setV0(static_cast<uint32_t>(fd));
                    return true;
                }
            }
            setV0(static_cast<uint32_t>(-12)); // Original ROMDRV eight-open limit.
            return true;
        }
        case 5:
        {
            if (a0 >= m_romMetadataDescriptors.size() || !m_romMetadataKnown[a0])
                return false;
            if (!m_romMetadataDescriptors[a0])
                setV0(static_cast<uint32_t>(-9));
            else
            {
                m_romMetadataDescriptors[a0].reset();
                setV0(a0); // Original IOMAN close wrapper returns fd on driver success.
            }
            return true;
        }
        case 6:
        {
            if (a0 >= m_romMetadataDescriptors.size() || !m_romMetadataKnown[a0] ||
                !m_romMetadataDescriptors[a0])
                return false;
            auto &descriptor = *m_romMetadataDescriptors[a0];
            // Only the source-proven Read14 at position zero is supported.
            // This known extent does not assert a file size or EOF contract.
            static constexpr std::array<uint8_t, 14> romverRead{
                0x30u, 0x32u, 0x30u, 0x30u, 0x45u, 0x43u, 0x32u, 0x30u, 0x30u, 0x34u, 0x30u, 0x36u, 0x31u, 0x34u};
            if (descriptor.kind != RomMetadataKind::Romver || descriptor.position != 0u ||
                cpu.gpr[6] != romverRead.size() ||
                !m_memory.ownsRamRange(cpu.gpr[5], romverRead.size()))
                return false;
            if (!m_memory.writeRam(cpu.gpr[5], romverRead.data(), romverRead.size()))
                return false;
            descriptor.position += static_cast<uint32_t>(romverRead.size());
            setV0(static_cast<uint32_t>(romverRead.size()));
            return true;
        }
        case 8:
        {
            if (a0 >= m_romMetadataDescriptors.size() || !m_romMetadataKnown[a0])
                return false;
            if (!m_romMetadataDescriptors[a0])
            {
                setV0(static_cast<uint32_t>(-9));
                return true;
            }
            auto &descriptor = *m_romMetadataDescriptors[a0];
            if (descriptor.kind != RomMetadataKind::Secrman)
                return false; // No ROMVER seek/size contract is established.
            const uint32_t mode = cpu.gpr[6];
            if (mode > 2u)
            {
                setV0(static_cast<uint32_t>(-22));
                return true;
            }
            // Pinned PAL native platform profile, ROMDIR52 size17633. Only file
            // metadata is exposed; payload read/security imports remain strict.
            constexpr uint32_t bytes = 17633u;
            const uint32_t base = mode == 2u ? bytes : mode == 1u ? descriptor.position : 0u;
            const uint32_t candidate = base + cpu.gpr[5];
            // Preserve original ROMDRV unsigned addition/clamp, including wrap.
            descriptor.position = std::min(candidate, bytes);
            setV0(descriptor.position);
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
