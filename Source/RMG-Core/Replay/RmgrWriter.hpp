/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_REPLAY_RMGRWRITER_HPP
#define CORE_REPLAY_RMGRWRITER_HPP

#include "Replay/RmgrFormat.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace rmgk::replay
{
// Append-only slab buffer avoiding multi-megabyte reallocations during matches,
// while supporting O(1) rollback truncation and cross-slab int32 patching.
class EventBuffer
{
  public:
    static constexpr std::size_t kSlabSize = 256u * 1024u;

    // Returns the number of bytes currently stored.
    std::size_t Size() const noexcept { return this->size_; }

    // Appends raw bytes across slab boundaries.
    void Append(const std::uint8_t* data, std::size_t len);

    // Rewinds the logical length to newSize in O(1), keeping slabs allocated for reuse.
    void TruncateTo(std::size_t newSize) noexcept;

    // Resets logical length to 0 while retaining existing slab storage.
    void Clear() noexcept { this->size_ = 0; }

    // Overwrites a little-endian int32_t at byteOffset (used to renumber countdown frames at GO).
    void PatchS32At(std::size_t byteOffset, std::int32_t value) noexcept;

    // Invokes fn(ptr, len) for each contiguous slice covering [begin, end).
    void ForEachSlice(std::size_t begin, std::size_t end,
                      const std::function<void(const std::uint8_t*, std::size_t)>& fn) const;

    // Copies the full buffer contents into a flat vector.
    std::vector<std::uint8_t> CopyToVector() const;

  private:
    using Slab = std::array<std::uint8_t, kSlabSize>;
    std::vector<std::unique_ptr<Slab>> slabs_;
    std::size_t size_ = 0;
};

// Returns the encoded stream byte length (command byte + 272-byte payload per chunk) for raw saves.
std::size_t ComputeSaveDataEncodedBytes(const std::vector<RawSaveKind>& saves) noexcept;

// Encodes one RawSaveKind into 273-byte SaveData events (§4.6) and passes each event to emit.
void EmitSaveDataEvents(const RawSaveKind& save, std::int32_t frame,
                        const std::function<void(const std::uint8_t*, std::size_t)>& emit);

// Serializes container v6 core events and arbitrary family extension events into an EventBuffer.
class RmgrWriter
{
  public:
    // Resets the event buffer for a new match.
    void Reset() noexcept { this->buffer_.Clear(); }

    // Writes the mandatory EventPayloads (0x01) table: the 6 core events plus any family extensions.
    void WriteEventPayloads(std::span<const EventPayloadEntry> extensionEntries);

    // Writes a MatchStart (0x02) event; returns payload byte offset in the buffer.
    std::size_t WriteMatchStart(const MatchStartData& data);

    // Writes an InputFrame (0x03) event; returns payload byte offset in the buffer.
    std::size_t WriteInputFrame(const InputFrameData& data);

    // Writes a MatchEnd (0x05) event; returns payload byte offset in the buffer.
    std::size_t WriteMatchEnd(const MatchEndData& data);

    // Writes a SessionSettings (0x0A) event; returns payload byte offset in the buffer.
    std::size_t WriteSessionSettings(const SessionSettingsData& data);

    // Writes a CheatCode (0x0B) event; returns payload byte offset in the buffer.
    std::size_t WriteCheatCode(const CheatCodeData& data);

    // Writes SaveData (0x0E) chunks into the event buffer.
    void WriteSaveData(const RawSaveKind& save, std::int32_t frame = 0);

    // Appends an arbitrary 1-byte event code + payload; returns payload byte offset in the buffer.
    std::size_t WriteRawEvent(std::uint8_t code, const std::uint8_t* payload, std::size_t size);

    // Returns the current event buffer byte length (checkpoint cursor for rollback).
    std::size_t BufferSize() const noexcept { return this->buffer_.Size(); }

    // Truncates the event buffer back to a prior checkpoint size in O(1).
    void TruncateTo(std::size_t size) noexcept { this->buffer_.TruncateTo(size); }

    // Patches a little-endian int32_t at byteOffset inside the event buffer.
    void PatchS32At(std::size_t byteOffset, std::int32_t value) noexcept
    {
        this->buffer_.PatchS32At(byteOffset, value);
    }

    // Returns read-only access to the underlying EventBuffer.
    const EventBuffer& Buffer() const noexcept { return this->buffer_; }

    // Moves out the EventBuffer for background compression and writing.
    EventBuffer TakeBuffer() noexcept { return std::move(this->buffer_); }

  private:
    EventBuffer buffer_;
};
} // namespace rmgk::replay

#endif // CORE_REPLAY_RMGRWRITER_HPP
