/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_REPLAY_RMGRFORMAT_HPP
#define CORE_REPLAY_RMGRFORMAT_HPP

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace rmgk::replay
{
// Container v6 wire sizes and constants (docs/RMGR_SPEC.md §§3-4).
inline constexpr std::uint8_t kContainerVersion = 6;
inline constexpr std::size_t kHeaderSize = 136;
inline constexpr std::size_t kGameFamilySize = 16;
inline constexpr std::size_t kGoodNameSize = 64;
inline constexpr std::size_t kClientNameSize = 32;
inline constexpr std::size_t kPlayerNameSize = 32;
inline constexpr std::size_t kSaveDataChunkSize = 256;
inline constexpr std::uint16_t kCheatIndexNone = 0xFFFFu;

inline constexpr std::uint16_t kMatchStartPayloadSize = 132;
inline constexpr std::uint16_t kInputFramePayloadSize = 9;
inline constexpr std::uint16_t kMatchEndPayloadSize = 5;
inline constexpr std::uint16_t kSessionSettingsPayloadSize = 16;
inline constexpr std::uint16_t kCheatCodePayloadSize = 14;
inline constexpr std::uint16_t kSaveDataPayloadSize = 272;

// Core event codes present in every .rmgr v6 file (docs/RMGR_SPEC.md §§4, 5.0).
enum class CoreEventCode : std::uint8_t
{
    EventPayloads   = 0x01,
    MatchStart      = 0x02,
    InputFrame      = 0x03,
    MatchEnd        = 0x05,
    SessionSettings = 0x0A,
    CheatCode       = 0x0B,
    SaveData        = 0x0E,
};

struct EventPayloadEntry
{
    std::uint8_t code = 0;
    std::uint16_t size = 0;
};

struct HeaderInfo
{
    std::uint16_t familyVersion = 0;
    std::string gameFamily;
    std::string goodName;
    std::string clientName;
    std::uint64_t recordedAtEpochMillis = 0;
};

struct MatchStartData
{
    std::array<std::string, 4> playerNames;
    std::array<std::uint8_t, 4> slotType = {2, 2, 2, 2};
};

struct InputFrameData
{
    std::int32_t frame = 0;
    std::uint8_t port = 0;
    std::uint16_t buttons = 0;
    std::int8_t stickX = 0;
    std::int8_t stickY = 0;
};

struct MatchEndData
{
    std::int32_t finalFrame = 0;
    std::uint8_t endReason = 0;
};

struct SessionSettingsData
{
    std::uint32_t countPerOp = 0;
    std::uint32_t countPerOpDenomPot = 0;
    std::int32_t siDmaDuration = 0;
    std::uint8_t expansionPak = 0;
    std::uint8_t saveType = 0;
    std::uint8_t randomizeInterrupt = 0;
    std::uint8_t saveSource = 0;
};

struct CheatCodeData
{
    std::int32_t frame = 0;
    std::uint16_t cheatIndex = 0;
    std::uint32_t address = 0;
    std::uint32_t value = 0;
};

// Raw save memory captured from the core; SRAM/FlashRAM require 32-bit word
// unswizzling on little-endian hosts to reach cartridge byte order (§4.6).
struct RawSaveKind
{
    std::uint8_t kind = 0;
    bool unswizzle32 = false;
    std::vector<std::uint8_t> bytes;
};

// Returns the byte length of the valid UTF-8 code point at text[index], or 0 if malformed.
std::size_t ValidUtf8CharLength(std::string_view text, std::size_t index) noexcept;

// Copies sanitized UTF-8 into a NUL-padded fixed-width field, truncating on character boundaries (§7).
void WriteFixedUtf8(std::uint8_t* dest, std::size_t destSize, std::string_view text) noexcept;

// Endian-independent little-endian writer over a caller-owned byte buffer.
class ByteWriter
{
  public:
    // Constructs a writer targeting [data, data + capacity).
    ByteWriter(std::uint8_t* data, std::size_t capacity) noexcept
        : data_(data), capacity_(capacity) {}

    // Returns the number of bytes written so far.
    std::size_t Written() const noexcept { return this->pos_; }

    // Appends an unsigned or signed byte, little-endian integer, or IEEE-754 float.
    void WriteU8(std::uint8_t v) noexcept { if (this->pos_ < this->capacity_) { this->data_[this->pos_++] = v; } }
    void WriteS8(std::int8_t v) noexcept { this->WriteU8(static_cast<std::uint8_t>(v)); }
    void WriteU16(std::uint16_t v) noexcept { this->WriteLe(v); }
    void WriteU32(std::uint32_t v) noexcept { this->WriteLe(v); }
    void WriteS32(std::int32_t v) noexcept { this->WriteLe(static_cast<std::uint32_t>(v)); }
    void WriteU64(std::uint64_t v) noexcept { this->WriteLe(v); }
    void WriteF32(float v) noexcept { this->WriteLe(std::bit_cast<std::uint32_t>(v)); }

    // Appends raw bytes if they fit within remaining capacity.
    void WriteBytes(const void* src, std::size_t len) noexcept
    {
        if (len == 0 || this->pos_ + len > this->capacity_) { return; }
        std::memcpy(this->data_ + this->pos_, src, len);
        this->pos_ += len;
    }

    // Appends count zero bytes if they fit within remaining capacity.
    void WriteZeros(std::size_t count) noexcept
    {
        if (count == 0 || this->pos_ + count > this->capacity_) { return; }
        std::memset(this->data_ + this->pos_, 0, count);
        this->pos_ += count;
    }

    // Appends a NUL-padded, sanitized UTF-8 string field of exactly fieldSize bytes.
    void WriteFixedUtf8Field(std::size_t fieldSize, std::string_view text) noexcept
    {
        if (this->pos_ + fieldSize > this->capacity_) { return; }
        WriteFixedUtf8(this->data_ + this->pos_, fieldSize, text);
        this->pos_ += fieldSize;
    }

  private:
    template <typename Unsigned>
    void WriteLe(Unsigned v) noexcept
    {
        if (this->pos_ + sizeof(Unsigned) > this->capacity_) { return; }
        for (std::size_t i = 0; i < sizeof(Unsigned); ++i)
        {
            this->data_[this->pos_++] = static_cast<std::uint8_t>((v >> (i * 8u)) & 0xFFu);
        }
    }

    std::uint8_t* data_ = nullptr;
    std::size_t capacity_ = 0;
    std::size_t pos_ = 0;
};

// Serializes the uncompressed 136-byte container v6 file header (§3.1).
std::array<std::uint8_t, kHeaderSize> SerializeHeader(
    const HeaderInfo& info,
    std::uint32_t uncompressedLength,
    std::uint32_t compressedLength) noexcept;
} // namespace rmgk::replay

#endif // CORE_REPLAY_RMGRFORMAT_HPP
