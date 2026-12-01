#include "qqpacket.h"

#include <algorithm>

namespace qq {

void BinaryWriter::writeU8(std::uint8_t value)
{
    data_.push_back(value);
}

void BinaryWriter::writeU16(std::uint16_t value)
{
    data_.push_back(static_cast<std::uint8_t>(value >> 8));
    data_.push_back(static_cast<std::uint8_t>(value));
}

void BinaryWriter::writeU32(std::uint32_t value)
{
    data_.push_back(static_cast<std::uint8_t>(value >> 24));
    data_.push_back(static_cast<std::uint8_t>(value >> 16));
    data_.push_back(static_cast<std::uint8_t>(value >> 8));
    data_.push_back(static_cast<std::uint8_t>(value));
}

void BinaryWriter::writeU64(std::uint64_t value)
{
    writeU32(static_cast<std::uint32_t>(value >> 32));
    writeU32(static_cast<std::uint32_t>(value));
}

void BinaryWriter::writeBytes(const std::vector<std::uint8_t> &value)
{
    data_.insert(data_.end(), value.begin(), value.end());
}

void BinaryWriter::writeString(const std::string &value)
{
    data_.insert(data_.end(), value.begin(), value.end());
}

void BinaryWriter::writeLengthPrefixedU8(const std::vector<std::uint8_t> &value)
{
    if (value.size() > 0xff) throw std::length_error("U8 prefix overflow");
    writeU8(static_cast<std::uint8_t>(value.size()));
    writeBytes(value);
}

void BinaryWriter::writeLengthPrefixedU16(const std::vector<std::uint8_t> &value)
{
    if (value.size() > 0xffff) throw std::length_error("U16 prefix overflow");
    writeU16(static_cast<std::uint16_t>(value.size()));
    writeBytes(value);
}

std::size_t BinaryWriter::reserveU16()
{
    const std::size_t offset = data_.size();
    writeU16(0);
    return offset;
}

void BinaryWriter::patchU16(std::size_t offset, std::uint16_t value)
{
    if (offset + 2 > data_.size()) throw std::out_of_range("U16 patch");
    data_[offset] = static_cast<std::uint8_t>(value >> 8);
    data_[offset + 1] = static_cast<std::uint8_t>(value);
}

std::size_t BinaryWriter::reserveU32()
{
    const std::size_t offset = data_.size();
    writeU32(0);
    return offset;
}

void BinaryWriter::patchU32(std::size_t offset, std::uint32_t value)
{
    if (offset + 4 > data_.size()) throw std::out_of_range("U32 patch");
    data_[offset] = static_cast<std::uint8_t>(value >> 24);
    data_[offset + 1] = static_cast<std::uint8_t>(value >> 16);
    data_[offset + 2] = static_cast<std::uint8_t>(value >> 8);
    data_[offset + 3] = static_cast<std::uint8_t>(value);
}

void BinaryWriter::skip(std::size_t count)
{
    data_.insert(data_.end(), count, 0);
}

const std::vector<std::uint8_t> &BinaryWriter::data() const
{
    return data_;
}

std::vector<std::uint8_t> BinaryWriter::take()
{
    return std::move(data_);
}

BinaryReader::BinaryReader(const std::vector<std::uint8_t> &data)
    : BinaryReader(data.data(), data.size())
{
}

BinaryReader::BinaryReader(const std::uint8_t *data, std::size_t size)
    : data_(data)
    , size_(size)
{
}

std::uint8_t BinaryReader::readU8()
{
    require(1);
    return data_[offset_++];
}

std::uint16_t BinaryReader::readU16()
{
    require(2);
    const std::uint16_t value =
        (static_cast<std::uint16_t>(data_[offset_]) << 8) | data_[offset_ + 1];
    offset_ += 2;
    return value;
}

std::uint32_t BinaryReader::readU32()
{
    require(4);
    const std::uint32_t value =
        (static_cast<std::uint32_t>(data_[offset_]) << 24)
        | (static_cast<std::uint32_t>(data_[offset_ + 1]) << 16)
        | (static_cast<std::uint32_t>(data_[offset_ + 2]) << 8)
        | data_[offset_ + 3];
    offset_ += 4;
    return value;
}

std::uint64_t BinaryReader::readU64()
{
    return (static_cast<std::uint64_t>(readU32()) << 32) | readU32();
}

std::vector<std::uint8_t> BinaryReader::readBytes(std::size_t count)
{
    require(count);
    std::vector<std::uint8_t> value(data_ + offset_, data_ + offset_ + count);
    offset_ += count;
    return value;
}

std::vector<std::uint8_t> BinaryReader::readLengthPrefixedU8()
{
    return readBytes(readU8());
}

std::vector<std::uint8_t> BinaryReader::readLengthPrefixedU16()
{
    return readBytes(readU16());
}

std::vector<std::uint8_t> BinaryReader::readLengthPrefixedU32()
{
    return readBytes(readU32());
}

std::string BinaryReader::readString(std::size_t count)
{
    const auto bytes = readBytes(count);
    return std::string(bytes.begin(), bytes.end());
}

void BinaryReader::skip(std::size_t count)
{
    require(count);
    offset_ += count;
}

std::size_t BinaryReader::remaining() const
{
    return size_ - offset_;
}

void BinaryReader::require(std::size_t count) const
{
    if (count > remaining()) throw std::out_of_range("truncated QQ packet");
}

} // namespace qq
