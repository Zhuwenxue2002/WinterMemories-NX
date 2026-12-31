#pragma once

#include <bit>
#include <cstdint>
#include <cstring>

namespace winter::endian {

static_assert(std::endian::native == std::endian::little ||
                  std::endian::native == std::endian::big,
              "winter::endian requires a little-endian or big-endian host");

[[nodiscard]] inline std::uint16_t read_le16(const std::uint8_t* p) noexcept {
    std::uint16_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native != std::endian::little) {
        v = std::byteswap(v);
    }
    return v;
}

[[nodiscard]] inline std::uint32_t read_le24(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8u) |
           (static_cast<std::uint32_t>(p[2]) << 16u);
}

[[nodiscard]] inline std::uint32_t read_le32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native != std::endian::little) {
        v = std::byteswap(v);
    }
    return v;
}

[[nodiscard]] inline std::int32_t read_le_i32(const std::uint8_t* p) noexcept {
    return std::bit_cast<std::int32_t>(read_le32(p));
}

[[nodiscard]] inline std::uint64_t read_le64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native != std::endian::little) {
        v = std::byteswap(v);
    }
    return v;
}

[[nodiscard]] inline std::uint16_t read_be16(const std::uint8_t* p) noexcept {
    std::uint16_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native != std::endian::big) {
        v = std::byteswap(v);
    }
    return v;
}

[[nodiscard]] inline std::uint32_t read_be24(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 16u) | (static_cast<std::uint32_t>(p[1]) << 8u) |
           static_cast<std::uint32_t>(p[2]);
}

[[nodiscard]] inline std::uint32_t read_be32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native != std::endian::big) {
        v = std::byteswap(v);
    }
    return v;
}

[[nodiscard]] inline std::int32_t read_be_i32(const std::uint8_t* p) noexcept {
    return std::bit_cast<std::int32_t>(read_be32(p));
}

[[nodiscard]] inline std::uint64_t read_be64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0u;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native != std::endian::big) {
        v = std::byteswap(v);
    }
    return v;
}

inline void write_le16(std::uint8_t* p, std::uint16_t v) noexcept {
    if constexpr (std::endian::native != std::endian::little) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

inline void write_le32(std::uint8_t* p, std::uint32_t v) noexcept {
    if constexpr (std::endian::native != std::endian::little) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

inline void write_le64(std::uint8_t* p, std::uint64_t v) noexcept {
    if constexpr (std::endian::native != std::endian::little) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

inline void write_be16(std::uint8_t* p, std::uint16_t v) noexcept {
    if constexpr (std::endian::native != std::endian::big) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

inline void write_be32(std::uint8_t* p, std::uint32_t v) noexcept {
    if constexpr (std::endian::native != std::endian::big) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

inline void write_be64(std::uint8_t* p, std::uint64_t v) noexcept {
    if constexpr (std::endian::native != std::endian::big) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

} // namespace winter::endian
