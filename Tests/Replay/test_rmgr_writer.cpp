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

#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace
{
int g_Failures = 0;

void Check(bool condition, const char* expr, int line)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++g_Failures;
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

std::uint16_t ReadLe16(const std::uint8_t* p)
{
    return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t ReadLe32(const std::uint8_t* p)
{
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::int32_t ReadLeS32(const std::uint8_t* p)
{
    return static_cast<std::int32_t>(ReadLe32(p));
}

std::uint64_t ReadLe64(const std::uint8_t* p)
{
    return static_cast<std::uint64_t>(ReadLe32(p)) |
           (static_cast<std::uint64_t>(ReadLe32(p + 4)) << 32);
}

void TestFileHeader()
{
    using namespace rmgk::replay;

    HeaderInfo info;
    info.familyVersion = 5;
    info.gameFamily = "smash64";
    info.goodName = "Super Smash Bros. (U) [!]";
    info.clientName = "RMG-K v0.9.16";
    info.recordedAtEpochMillis = 1796157856283ull;

    const auto hdr = SerializeHeader(info, 0x123456u, 0x00ABCDu);
    CHECK(hdr.size() == 136u);
    CHECK(std::memcmp(hdr.data(), "RMGR", 4) == 0);
    CHECK(hdr[0x04] == 6u);
    CHECK(ReadLe16(hdr.data() + 0x05) == 5u);
    CHECK(hdr[0x07] == 0u);
    CHECK(std::memcmp(hdr.data() + 0x08, "smash64\0\0\0\0\0\0\0\0\0", 16) == 0);
    CHECK(std::memcmp(hdr.data() + 0x18, "Super Smash Bros. (U) [!]", 25) == 0);
    CHECK(hdr[0x18 + 25] == 0u);
    CHECK(std::memcmp(hdr.data() + 0x58, "RMG-K v0.9.16", 13) == 0);
    CHECK(hdr[0x58 + 13] == 0u);
    CHECK(ReadLe64(hdr.data() + 0x78) == 1796157856283ull);
    CHECK(ReadLe32(hdr.data() + 0x80) == 0x123456u);
    CHECK(ReadLe32(hdr.data() + 0x84) == 0x00ABCDu);

    // Core-only recording: empty gameFamily forces familyVersion to 0 (§3.1/§3.2).
    HeaderInfo coreOnly;
    coreOnly.familyVersion = 5;
    coreOnly.gameFamily = "";
    const auto coreHdr = SerializeHeader(coreOnly, 100u, 50u);
    CHECK(ReadLe16(coreHdr.data() + 0x05) == 0u);
    for (std::size_t i = 0x08; i < 0x18; ++i)
    {
        CHECK(coreHdr[i] == 0u);
    }
}

void TestUtf8Sanitization()
{
    using namespace rmgk::replay;

    // 1-byte, 2-byte (é), 3-byte (日), 4-byte (🎮)
    const std::string valid = "A\xC3\xA9\xE6\x97\xA5\xF0\x9F\x8E\xAE";
    CHECK(ValidUtf8CharLength(valid, 0) == 1u);
    CHECK(ValidUtf8CharLength(valid, 1) == 2u);
    CHECK(ValidUtf8CharLength(valid, 3) == 3u);
    CHECK(ValidUtf8CharLength(valid, 6) == 4u);

    std::array<std::uint8_t, 12> full{};
    WriteFixedUtf8(full.data(), full.size(), valid);
    CHECK(std::memcmp(full.data(), valid.data(), valid.size()) == 0);
    CHECK(full[10] == 0u && full[11] == 0u);

    // Truncating at 8 bytes must stop before the 4-byte emoji at offset 6, not split it.
    std::array<std::uint8_t, 8> truncated{};
    WriteFixedUtf8(truncated.data(), truncated.size(), valid);
    CHECK(std::memcmp(truncated.data(), valid.data(), 6) == 0);
    CHECK(truncated[6] == 0u && truncated[7] == 0u);

    // Invalid sequences: bare continuation, overlong 2-byte, overlong 3-byte, surrogate, >U+10FFFF, truncated tail.
    const std::string bad("\x80\xC0\xAF\xE0\x80\xAF\xED\xA0\x80\xF4\x90\x80\x80\xC3", 14);
    std::array<std::uint8_t, 16> sanitized{};
    WriteFixedUtf8(sanitized.data(), sanitized.size(), bad);
    for (std::size_t i = 0; i < 14; ++i)
    {
        CHECK(sanitized[i] == static_cast<std::uint8_t>('_'));
    }
    CHECK(sanitized[14] == 0u && sanitized[15] == 0u);
}

void TestCoreEventsAndPayloads()
{
    using namespace rmgk::replay;

    RmgrWriter writer;
    const std::array<EventPayloadEntry, 2> ext = {{
        {0x04, 62},
        {0x08, 99},
    }};
    writer.WriteEventPayloads(ext);

    MatchStartData start;
    start.playerNames = {"P1", "P2", "", "CPU"};
    start.slotType = {0, 0, 2, 1};
    const std::size_t startOff = writer.WriteMatchStart(start);

    SessionSettingsData sess;
    sess.countPerOp = 1;
    sess.countPerOpDenomPot = 2;
    sess.siDmaDuration = -1;
    sess.expansionPak = 1;
    sess.saveType = 2;
    sess.randomizeInterrupt = 0;
    sess.saveSource = 1;
    const std::size_t sessOff = writer.WriteSessionSettings(sess);

    CheatCodeData cheat;
    cheat.frame = 0;
    cheat.cheatIndex = kCheatIndexNone;
    cheat.address = 0x80123456u;
    cheat.value = 0x0000ABCDu;
    const std::size_t cheatOff = writer.WriteCheatCode(cheat);

    InputFrameData input;
    input.frame = -392;
    input.port = 1;
    input.buttons = 0xA010u;
    input.stickX = -80;
    input.stickY = 79;
    const std::size_t inputOff = writer.WriteInputFrame(input);

    MatchEndData end;
    end.finalFrame = -1;
    end.endReason = 0;
    const std::size_t endOff = writer.WriteMatchEnd(end);

    const std::vector<std::uint8_t> stream = writer.Buffer().CopyToVector();

    // EventPayloads: 1 (code) + 1 (count=8) + 8*3 = 26 bytes.
    CHECK(stream[0] == static_cast<std::uint8_t>(CoreEventCode::EventPayloads));
    CHECK(stream[1] == 8u);
    CHECK(stream[2] == 0x02u && ReadLe16(stream.data() + 3) == 132u);
    CHECK(stream[5] == 0x03u && ReadLe16(stream.data() + 6) == 9u);
    CHECK(stream[8] == 0x05u && ReadLe16(stream.data() + 9) == 5u);
    CHECK(stream[11] == 0x0Au && ReadLe16(stream.data() + 12) == 16u);
    CHECK(stream[14] == 0x0Bu && ReadLe16(stream.data() + 15) == 14u);
    CHECK(stream[17] == 0x0Eu && ReadLe16(stream.data() + 18) == 272u);
    CHECK(stream[20] == 0x04u && ReadLe16(stream.data() + 21) == 62u);
    CHECK(stream[23] == 0x08u && ReadLe16(stream.data() + 24) == 99u);

    // MatchStart
    CHECK(startOff == 27u);
    CHECK(stream[startOff - 1] == 0x02u);
    CHECK(std::memcmp(stream.data() + startOff, "P1\0", 3) == 0);
    CHECK(std::memcmp(stream.data() + startOff + 32, "P2\0", 3) == 0);
    CHECK(stream[startOff + 64] == 0u);
    CHECK(std::memcmp(stream.data() + startOff + 96, "CPU\0", 4) == 0);
    CHECK(stream[startOff + 0x80] == 0u);
    CHECK(stream[startOff + 0x81] == 0u);
    CHECK(stream[startOff + 0x82] == 2u);
    CHECK(stream[startOff + 0x83] == 1u);

    // SessionSettings
    CHECK(stream[sessOff - 1] == 0x0Au);
    CHECK(ReadLe32(stream.data() + sessOff + 0x00) == 1u);
    CHECK(ReadLe32(stream.data() + sessOff + 0x04) == 2u);
    CHECK(ReadLeS32(stream.data() + sessOff + 0x08) == -1);
    CHECK(stream[sessOff + 0x0C] == 1u);
    CHECK(stream[sessOff + 0x0D] == 2u);
    CHECK(stream[sessOff + 0x0E] == 0u);
    CHECK(stream[sessOff + 0x0F] == 1u);

    // CheatCode
    CHECK(stream[cheatOff - 1] == 0x0Bu);
    CHECK(ReadLeS32(stream.data() + cheatOff + 0x00) == 0);
    CHECK(ReadLe16(stream.data() + cheatOff + 0x04) == 0xFFFFu);
    CHECK(ReadLe32(stream.data() + cheatOff + 0x06) == 0x80123456u);
    CHECK(ReadLe32(stream.data() + cheatOff + 0x0A) == 0x0000ABCDu);

    // InputFrame
    CHECK(stream[inputOff - 1] == 0x03u);
    CHECK(ReadLeS32(stream.data() + inputOff + 0x00) == -392);
    CHECK(stream[inputOff + 0x04] == 1u);
    CHECK(ReadLe16(stream.data() + inputOff + 0x05) == 0xA010u);
    CHECK(static_cast<std::int8_t>(stream[inputOff + 0x07]) == -80);
    CHECK(static_cast<std::int8_t>(stream[inputOff + 0x08]) == 79);

    // MatchEnd
    CHECK(stream[endOff - 1] == 0x05u);
    CHECK(ReadLeS32(stream.data() + endOff + 0x00) == -1);
    CHECK(stream[endOff + 0x04] == 0u);
}

void TestSaveDataChunkingAndUnswizzle()
{
    using namespace rmgk::replay;

    // 1. Empty save kind -> exactly one 273-byte event with totalSize=0, offset=0, all-zero data.
    RawSaveKind emptySave{0, false, {}};
    CHECK(ComputeSaveDataEncodedBytes({emptySave}) == 273u);
    RmgrWriter w;
    w.WriteSaveData(emptySave, 0);
    const auto emptyStream = w.Buffer().CopyToVector();
    CHECK(emptyStream.size() == 273u);
    CHECK(emptyStream[0] == 0x0Eu);
    CHECK(ReadLeS32(emptyStream.data() + 1) == 0);
    CHECK(emptyStream[5] == 0u);
    CHECK(ReadLe32(emptyStream.data() + 9) == 0u);
    CHECK(ReadLe32(emptyStream.data() + 13) == 0u);
    for (std::size_t i = 17; i < 273; ++i)
    {
        CHECK(emptyStream[i] == 0u);
    }

    // 2. EEPROM (unswizzle32=false), 512 bytes -> 2 chunks verbatim.
    RawSaveKind eeprom{0, false, std::vector<std::uint8_t>(512u)};
    for (std::size_t i = 0; i < 512u; ++i)
    {
        eeprom.bytes[i] = static_cast<std::uint8_t>((i * 7u + 3u) & 0xFFu);
    }
    w.Reset();
    w.WriteSaveData(eeprom, 12);
    const auto eepStream = w.Buffer().CopyToVector();
    CHECK(eepStream.size() == 2u * 273u);
    CHECK(ComputeSaveDataEncodedBytes({eeprom}) == eepStream.size());
    CHECK(ReadLeS32(eepStream.data() + 1) == 12);
    CHECK(ReadLe32(eepStream.data() + 9) == 512u);
    CHECK(ReadLe32(eepStream.data() + 13) == 0u);
    CHECK(std::memcmp(eepStream.data() + 17, eeprom.bytes.data(), 256u) == 0);
    CHECK(ReadLe32(eepStream.data() + 273 + 13) == 256u);
    CHECK(std::memcmp(eepStream.data() + 273 + 17, eeprom.bytes.data() + 256u, 256u) == 0);

    // 3. SRAM (unswizzle32=true), 300 bytes -> 2 chunks with ^3 word swap and trailing zero pad.
    RawSaveKind sram{1, true, std::vector<std::uint8_t>(300u)};
    for (std::size_t i = 0; i < 300u; ++i)
    {
        sram.bytes[i] = static_cast<std::uint8_t>((i + 1u) & 0xFFu);
    }
    w.Reset();
    w.WriteSaveData(sram, 0);
    const auto sramStream = w.Buffer().CopyToVector();
    CHECK(sramStream.size() == 2u * 273u);
    CHECK(sramStream[5] == 1u);
    CHECK(ReadLe32(sramStream.data() + 9) == 300u);
    for (std::size_t i = 0; i < 256u; ++i)
    {
        const std::size_t expectedIdx = (std::endian::native == std::endian::little) ? (i ^ 3u) : i;
        CHECK(sramStream[17 + i] == sram.bytes[expectedIdx]);
    }
    for (std::size_t i = 0; i < 44u; ++i)
    {
        const std::size_t absIdx = 256u + i;
        const std::size_t expectedIdx = (std::endian::native == std::endian::little) ? (absIdx ^ 3u) : absIdx;
        CHECK(sramStream[273 + 17 + i] == sram.bytes[expectedIdx]);
    }
    for (std::size_t i = 44u; i < 256u; ++i)
    {
        CHECK(sramStream[273 + 17 + i] == 0u);
    }
}

void TestSlabSpanTruncateAndPatch()
{
    using namespace rmgk::replay;

    EventBuffer buf;
    constexpr std::size_t kSlab = EventBuffer::kSlabSize;

    // Fill to 2 bytes before the first slab boundary, then write a 4-byte int32 straddling the boundary.
    std::vector<std::uint8_t> pad(kSlab - 2u, 0x5Au);
    buf.Append(pad.data(), pad.size());
    const std::size_t straddleOffset = buf.Size();
    const std::array<std::uint8_t, 4> placeholder = {0, 0, 0, 0};
    buf.Append(placeholder.data(), placeholder.size());

    // Push past a second slab boundary as well.
    std::vector<std::uint8_t> tail(kSlab + 100u, 0xA5u);
    buf.Append(tail.data(), tail.size());
    CHECK(buf.Size() == (kSlab - 2u) + 4u + kSlab + 100u);

    // Patch the straddling int32 across slab 0 and slab 1.
    buf.PatchS32At(straddleOffset, -42);

    // Verify sub-range ForEachSlice spanning slab 0 -> slab 1 -> slab 2.
    std::vector<std::uint8_t> sliceOut;
    buf.ForEachSlice(straddleOffset, straddleOffset + 8u,
                     [&](const std::uint8_t* p, std::size_t n) {
                         sliceOut.insert(sliceOut.end(), p, p + n);
                     });
    CHECK(sliceOut.size() == 8u);
    CHECK(ReadLeS32(sliceOut.data()) == -42);
    CHECK(sliceOut[4] == 0xA5u && sliceOut[7] == 0xA5u);

    // Truncate back across slab 1 -> slab 0, append fresh bytes, and verify integrity.
    buf.TruncateTo(kSlab - 10u);
    CHECK(buf.Size() == kSlab - 10u);
    const std::array<std::uint8_t, 16> fresh = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    buf.Append(fresh.data(), fresh.size());
    CHECK(buf.Size() == kSlab + 6u);

    const std::vector<std::uint8_t> flat = buf.CopyToVector();
    CHECK(flat.size() == kSlab + 6u);
    CHECK(flat[kSlab - 11u] == 0x5Au);
    for (std::size_t i = 0; i < fresh.size(); ++i)
    {
        CHECK(flat[kSlab - 10u + i] == fresh[i]);
    }
}
} // namespace

int main()
{
    TestFileHeader();
    TestUtf8Sanitization();
    TestCoreEventsAndPayloads();
    TestSaveDataChunkingAndUnswizzle();
    TestSlabSpanTruncateAndPatch();

    if (g_Failures != 0)
    {
        std::fprintf(stderr, "test_rmgr_writer: %d check(s) failed\n", g_Failures);
        return EXIT_FAILURE;
    }

    std::printf("test_rmgr_writer: all checks passed\n");
    return EXIT_SUCCESS;
}
