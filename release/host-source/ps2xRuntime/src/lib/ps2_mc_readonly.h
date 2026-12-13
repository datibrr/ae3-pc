// Private research copy loader; original project code, GPL-3.0-or-later.
#pragma once
#include <filesystem>
#include <cstdint>
#include <vector>
#include <memory>
#include <span>
namespace ps2x::iop::detail {
    class WriteTestMemoryCard
    {
    public:
        explicit WriteTestMemoryCard(const std::filesystem::path &hostRoot);
        ~WriteTestMemoryCard();
        WriteTestMemoryCard(const WriteTestMemoryCard &) = delete;
        WriteTestMemoryCard &operator=(const WriteTestMemoryCard &) = delete;
        std::span<const uint8_t> image() const;
        void program(uint32_t address, std::span<const uint8_t> data);
        void erase(uint32_t address);
        void persist();
    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
    std::vector<uint8_t> loadReadOnlyMemoryCard(const std::filesystem::path &hostRoot);
}
