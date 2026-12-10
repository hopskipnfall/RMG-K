/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "Replay/RmgrWriter.hpp"

#include <algorithm>
#include <cstring>

namespace rmgk::replay
{
namespace
{
constexpr std::uint32_t ByteSwap32(std::uint32_t v) noexcept
{
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8) | ((v & 0xFF000000u) >> 24);
}
} // namespace

std::size_t ValidUtf8CharLength(std::string_view text, std::size_t index) noexcept
{
    if (index >= text.size()) { return 0; }
    const unsigned char lead = static_cast<unsigned char>(text[index]);
    if (lead < 0x80u) { return 1; }

    std::size_t length = 0;
    if (lead >= 0xC2u && lead <= 0xDFu) { length = 2; }
    else if (lead >= 0xE0u && lead <= 0xEFu) { length = 3; }
    else if (lead >= 0xF0u && lead <= 0xF4u) { length = 4; }
    else { return 0; }

    if (index + length > text.size()) { return 0; }
    for (std::size_t j = 1; j < length; ++j)
    {
        if ((static_cast<unsigned char>(text[index + j]) & 0xC0u) != 0x80u) { return 0; }
    }
    if (length >= 3)
    {
        const unsigned char second = static_cast<unsigned char>(text[index + 1]);
        if ((lead == 0xE0u && second < 0xA0u) || (lead == 0xEDu && second > 0x9Fu) ||
            (lead == 0xF0u && second < 0x90u) || (lead == 0xF4u && second > 0x8Fu))
        {
            return 0;
        }
    }
    return length;
}

void WriteFixedUtf8(std::uint8_t* dest, std::size_t destSize, std::string_view text) noexcept
{
    std::memset(dest, 0, destSize);
    std::size_t written = 0;
    for (std::size_t i = 0; i < text.size();)
    {
        const std::size_t len = ValidUtf8CharLength(text, i);
        const std::size_t outLen = (len == 0) ? 1 : len;
        if (written + outLen > destSize) { break; }
        if (len == 0)
        {
            dest[written] = static_cast<std::uint8_t>('_');
            ++i;
        }
        else
        {
            std::memcpy(dest + written, text.data() + i, len);
            i += len;
        }
        written += outLen;
    }
}

std::array<std::uint8_t, kHeaderSize> SerializeHeader(
    const HeaderInfo& info,
    std::uint32_t uncompressedLength,
    std::uint32_t compressedLength) noexcept
{
    std::array<std::uint8_t, kHeaderSize> out{};
    ByteWriter w(out.data(), out.size());
    w.WriteBytes("RMGR", 4);
    w.WriteU8(kContainerVersion);
    w.WriteU16(info.gameFamily.empty() ? std::uint16_t{0} : info.familyVersion);
    w.WriteU8(0); // reserved
    w.WriteFixedUtf8Field(kGameFamilySize, info.gameFamily);
    w.WriteFixedUtf8Field(kGoodNameSize, info.goodName);
    w.WriteFixedUtf8Field(kClientNameSize, info.clientName);
    w.WriteU64(info.recordedAtEpochMillis);
    w.WriteU32(uncompressedLength);
    w.WriteU32(compressedLength);
    return out;
}

void EventBuffer::Append(const std::uint8_t* data, std::size_t len)
{
    while (len > 0)
    {
        const std::size_t slabIdx = this->size_ / kSlabSize;
        const std::size_t slabOff = this->size_ % kSlabSize;
        if (slabIdx >= this->slabs_.size())
        {
            this->slabs_.push_back(std::make_unique<Slab>());
        }
        const std::size_t chunk = std::min(len, kSlabSize - slabOff);
        std::memcpy(this->slabs_[slabIdx]->data() + slabOff, data, chunk);
        this->size_ += chunk;
        data += chunk;
        len -= chunk;
    }
}

void EventBuffer::TruncateTo(std::size_t newSize) noexcept
{
    if (newSize < this->size_) { this->size_ = newSize; }
}

void EventBuffer::PatchS32At(std::size_t byteOffset, std::int32_t value) noexcept
{
    if (byteOffset + 4u > this->size_) { return; }
    const std::uint32_t raw = static_cast<std::uint32_t>(value);
    for (std::size_t i = 0; i < 4u; ++i)
    {
        const std::size_t pos = byteOffset + i;
        (*this->slabs_[pos / kSlabSize])[pos % kSlabSize] =
            static_cast<std::uint8_t>((raw >> (i * 8u)) & 0xFFu);
    }
}

void EventBuffer::ForEachSlice(
    std::size_t begin, std::size_t end,
    const std::function<void(const std::uint8_t*, std::size_t)>& fn) const
{
    const std::size_t clampedEnd = std::min(end, this->size_);
    std::size_t pos = std::min(begin, clampedEnd);
    while (pos < clampedEnd)
    {
        const std::size_t slabIdx = pos / kSlabSize;
        const std::size_t slabOff = pos % kSlabSize;
        const std::size_t chunk = std::min(clampedEnd - pos, kSlabSize - slabOff);
        fn(this->slabs_[slabIdx]->data() + slabOff, chunk);
        pos += chunk;
    }
}

std::vector<std::uint8_t> EventBuffer::CopyToVector() const
{
    std::vector<std::uint8_t> out;
    out.reserve(this->size_);
    this->ForEachSlice(0, this->size_, [&](const std::uint8_t* ptr, std::size_t len) {
        out.insert(out.end(), ptr, ptr + len);
    });
    return out;
}

std::size_t ComputeSaveDataEncodedBytes(const std::vector<RawSaveKind>& saves) noexcept
{
    constexpr std::size_t kEventBytes = 1u + kSaveDataPayloadSize;
    std::size_t total = 0;
    for (const RawSaveKind& save : saves)
    {
        const std::size_t chunks = save.bytes.empty()
            ? 1u
            : (save.bytes.size() + kSaveDataChunkSize - 1u) / kSaveDataChunkSize;
        total += chunks * kEventBytes;
    }
    return total;
}

void EmitSaveDataEvents(const RawSaveKind& save, std::int32_t frame,
                        const std::function<void(const std::uint8_t*, std::size_t)>& emit)
{
    std::array<std::uint8_t, 1u + kSaveDataPayloadSize> eventBytes{};
    const auto writeHeader = [&](std::uint32_t totalSize, std::uint32_t offset) {
        eventBytes.fill(0);
        ByteWriter w(eventBytes.data(), 1u + 16u);
        w.WriteU8(static_cast<std::uint8_t>(CoreEventCode::SaveData));
        w.WriteS32(frame);
        w.WriteU8(save.kind);
        w.WriteZeros(3);
        w.WriteU32(totalSize);
        w.WriteU32(offset);
    };

    if (save.bytes.empty())
    {
        writeHeader(0, 0);
        emit(eventBytes.data(), eventBytes.size());
        return;
    }

    const std::uint32_t totalSize = static_cast<std::uint32_t>(save.bytes.size());
    for (std::size_t offset = 0; offset < save.bytes.size(); offset += kSaveDataChunkSize)
    {
        writeHeader(totalSize, static_cast<std::uint32_t>(offset));
        std::uint8_t* dst = eventBytes.data() + 1u + 16u;
        const std::size_t chunkLen = std::min(kSaveDataChunkSize, save.bytes.size() - offset);
        if (save.unswizzle32 && std::endian::native == std::endian::little)
        {
            std::size_t i = 0;
            // Fast 32-bit word swap matches mupen64plus-core's `^ 3` host word order.
            for (; i + 4u <= chunkLen; i += 4u)
            {
                std::uint32_t word = 0;
                std::memcpy(&word, save.bytes.data() + offset + i, 4u);
                word = ByteSwap32(word);
                std::memcpy(dst + i, &word, 4u);
            }
            for (; i < chunkLen; ++i)
            {
                const std::size_t srcIdx = (offset + i) ^ 3u;
                dst[i] = (srcIdx < save.bytes.size()) ? save.bytes[srcIdx] : 0u;
            }
        }
        else
        {
            std::memcpy(dst, save.bytes.data() + offset, chunkLen);
        }
        emit(eventBytes.data(), eventBytes.size());
    }
}

void RmgrWriter::WriteEventPayloads(std::span<const EventPayloadEntry> extensionEntries)
{
    static constexpr std::array<EventPayloadEntry, 6> kCoreEntries = {{
        {static_cast<std::uint8_t>(CoreEventCode::MatchStart), kMatchStartPayloadSize},
        {static_cast<std::uint8_t>(CoreEventCode::InputFrame), kInputFramePayloadSize},
        {static_cast<std::uint8_t>(CoreEventCode::MatchEnd), kMatchEndPayloadSize},
        {static_cast<std::uint8_t>(CoreEventCode::SessionSettings), kSessionSettingsPayloadSize},
        {static_cast<std::uint8_t>(CoreEventCode::CheatCode), kCheatCodePayloadSize},
        {static_cast<std::uint8_t>(CoreEventCode::SaveData), kSaveDataPayloadSize},
    }};
    const std::uint8_t count = static_cast<std::uint8_t>(kCoreEntries.size() + extensionEntries.size());
    std::array<std::uint8_t, 2> head = {static_cast<std::uint8_t>(CoreEventCode::EventPayloads), count};
    this->buffer_.Append(head.data(), head.size());

    auto writeEntries = [&](std::span<const EventPayloadEntry> entries) {
        for (const EventPayloadEntry& e : entries)
        {
            std::array<std::uint8_t, 3> raw{};
            ByteWriter w(raw.data(), raw.size());
            w.WriteU8(e.code);
            w.WriteU16(e.size);
            this->buffer_.Append(raw.data(), raw.size());
        }
    };
    writeEntries(kCoreEntries);
    writeEntries(extensionEntries);
}

std::size_t RmgrWriter::WriteMatchStart(const MatchStartData& data)
{
    std::array<std::uint8_t, kMatchStartPayloadSize> buf{};
    ByteWriter w(buf.data(), buf.size());
    for (const std::string& name : data.playerNames)
    {
        w.WriteFixedUtf8Field(kPlayerNameSize, name);
    }
    w.WriteBytes(data.slotType.data(), data.slotType.size());
    return this->WriteRawEvent(static_cast<std::uint8_t>(CoreEventCode::MatchStart), buf.data(), buf.size());
}

std::size_t RmgrWriter::WriteInputFrame(const InputFrameData& data)
{
    std::array<std::uint8_t, kInputFramePayloadSize> buf{};
    ByteWriter w(buf.data(), buf.size());
    w.WriteS32(data.frame);
    w.WriteU8(data.port);
    w.WriteU16(data.buttons);
    w.WriteS8(data.stickX);
    w.WriteS8(data.stickY);
    return this->WriteRawEvent(static_cast<std::uint8_t>(CoreEventCode::InputFrame), buf.data(), buf.size());
}

std::size_t RmgrWriter::WriteMatchEnd(const MatchEndData& data)
{
    std::array<std::uint8_t, kMatchEndPayloadSize> buf{};
    ByteWriter w(buf.data(), buf.size());
    w.WriteS32(data.finalFrame);
    w.WriteU8(data.endReason);
    return this->WriteRawEvent(static_cast<std::uint8_t>(CoreEventCode::MatchEnd), buf.data(), buf.size());
}

std::size_t RmgrWriter::WriteSessionSettings(const SessionSettingsData& data)
{
    std::array<std::uint8_t, kSessionSettingsPayloadSize> buf{};
    ByteWriter w(buf.data(), buf.size());
    w.WriteU32(data.countPerOp);
    w.WriteU32(data.countPerOpDenomPot);
    w.WriteS32(data.siDmaDuration);
    w.WriteU8(data.expansionPak);
    w.WriteU8(data.saveType);
    w.WriteU8(data.randomizeInterrupt);
    w.WriteU8(data.saveSource);
    return this->WriteRawEvent(static_cast<std::uint8_t>(CoreEventCode::SessionSettings), buf.data(), buf.size());
}

std::size_t RmgrWriter::WriteCheatCode(const CheatCodeData& data)
{
    std::array<std::uint8_t, kCheatCodePayloadSize> buf{};
    ByteWriter w(buf.data(), buf.size());
    w.WriteS32(data.frame);
    w.WriteU16(data.cheatIndex);
    w.WriteU32(data.address);
    w.WriteU32(data.value);
    return this->WriteRawEvent(static_cast<std::uint8_t>(CoreEventCode::CheatCode), buf.data(), buf.size());
}

void RmgrWriter::WriteSaveData(const RawSaveKind& save, std::int32_t frame)
{
    EmitSaveDataEvents(save, frame, [&](const std::uint8_t* bytes, std::size_t len) {
        this->buffer_.Append(bytes, len);
    });
}

std::size_t RmgrWriter::WriteRawEvent(std::uint8_t code, const std::uint8_t* payload, std::size_t size)
{
    this->buffer_.Append(&code, 1u);
    const std::size_t payloadOffset = this->buffer_.Size();
    this->buffer_.Append(payload, size);
    return payloadOffset;
}
} // namespace rmgk::replay
