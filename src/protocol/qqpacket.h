#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace qq {

class BinaryWriter
{
public:
    void writeU8(std::uint8_t value);
    void writeU16(std::uint16_t value);
    void writeU32(std::uint32_t value);
    void writeU64(std::uint64_t value);
    void writeBytes(const std::vector<std::uint8_t> &value);
    void writeString(const std::string &value);
    void writeLengthPrefixedU8(const std::vector<std::uint8_t> &value);
    void writeLengthPrefixedU16(const std::vector<std::uint8_t> &value);
    std::size_t reserveU16();
    void patchU16(std::size_t offset, std::uint16_t value);
    std::size_t reserveU32();
    void patchU32(std::size_t offset, std::uint32_t value);
    void skip(std::size_t count);

    const std::vector<std::uint8_t> &data() const;
    std::vector<std::uint8_t> take();

private:
    std::vector<std::uint8_t> data_;
};

class BinaryReader
{
public:
    explicit BinaryReader(const std::vector<std::uint8_t> &data);
    BinaryReader(const std::uint8_t *data, std::size_t size);

    std::uint8_t readU8();
    std::uint16_t readU16();
    std::uint32_t readU32();
    std::uint64_t readU64();
    std::vector<std::uint8_t> readBytes(std::size_t count);
    std::vector<std::uint8_t> readLengthPrefixedU8();
    std::vector<std::uint8_t> readLengthPrefixedU16();
    std::vector<std::uint8_t> readLengthPrefixedU32();
    std::string readString(std::size_t count);
    void skip(std::size_t count);
    std::size_t remaining() const;

private:
    void require(std::size_t count) const;

    const std::uint8_t *data_;
    std::size_t size_;
    std::size_t offset_ = 0;
};

} // namespace qq
