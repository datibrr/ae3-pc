#pragma once

#include <cstdint>
#include <cstring>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace ps2x::research
{
// Canonical comparison records, never raw C++ objects. Values are little-endian
// 64-bit words; byte records carry their exact length. Names identify fields for
// a useful first-difference report. No floating-point arithmetic or host locale.
class ObservationWriter
{
public:
    explicit ObservationWriter(std::ostream &output) : m_output(output)
    {
        m_output.write("AE3OBS1\0", 8);
        check();
    }

    void value(std::string_view name, uint64_t word)
    {
        key('v', name);
        littleEndian(word, 8);
        check();
    }

    void bytes(std::string_view name, const void *data, size_t size)
    {
        if ((size != 0 && data == nullptr) ||
            size > static_cast<uint64_t>(std::numeric_limits<std::streamsize>::max()))
            throw std::invalid_argument("Invalid observation byte range");
        key('b', name);
        littleEndian(size, 8);
        if (size != 0)
            m_output.write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
        check();
    }

    // Use only actual scalar fields. Arrays/SIMD registers need explicit lane
    // iteration or a verified byte range without padding. Pointers are rejected.
    template <typename T>
    void scalar(std::string_view name, const T &field)
    {
        static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>, "Observation requires a scalar field");
        static_assert(sizeof(T) <= sizeof(uint64_t), "Serialize wider registers by lane");
        if constexpr (std::is_floating_point_v<T>)
        {
            if constexpr (sizeof(T) == sizeof(uint32_t))
            {
                uint32_t bits;
                std::memcpy(&bits, &field, sizeof(bits));
                value(name, bits);
            }
            else
            {
                static_assert(sizeof(T) == sizeof(uint64_t), "Unsupported floating-point width");
                uint64_t bits;
                std::memcpy(&bits, &field, sizeof(bits));
                value(name, bits);
            }
        }
        else
            value(name, static_cast<uint64_t>(field));
    }

private:
    void littleEndian(uint64_t value, size_t width)
    {
        char bytes[8];
        for (size_t index = 0; index < width; ++index)
            bytes[index] = static_cast<char>((value >> (index * 8)) & 0xff);
        m_output.write(bytes, static_cast<std::streamsize>(width));
    }

    void key(char type, std::string_view name)
    {
        if (name.empty() || name.size() > std::numeric_limits<uint32_t>::max())
            throw std::invalid_argument("Invalid observation field name");
        m_output.put(type);
        littleEndian(name.size(), 4);
        m_output.write(name.data(), static_cast<std::streamsize>(name.size()));
    }

    void check()
    {
        if (!m_output)
            throw std::runtime_error("Cannot write research observation");
    }

    std::ostream &m_output;
};
} // namespace ps2x::research
