/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "Callback.hpp"
#include "Replay/AsyncFileWriter.hpp"

#include <zlib.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace
{
std::mutex g_WarnMutex;
std::vector<std::string> g_Warnings;

void ClearWarnings()
{
    std::lock_guard<std::mutex> lock(g_WarnMutex);
    g_Warnings.clear();
}

std::vector<std::string> GetWarnings()
{
    std::lock_guard<std::mutex> lock(g_WarnMutex);
    return g_Warnings;
}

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

std::uint32_t ReadLe32(const std::uint8_t* p)
{
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::vector<std::uint8_t> ReadFileBytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::filesystem::path MakeTempDir(const std::string& tag)
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("rmgk_test_" + tag + "_" + std::to_string(now));
    std::filesystem::create_directories(dir);
    return dir;
}

void TestDetachAndReuse()
{
    using namespace rmgk::replay;

    // 1. EventBuffer::Detach leaves the buffer empty and safely reusable across slabs.
    EventBuffer buf;
    std::vector<std::uint8_t> data(EventBuffer::kSlabSize + 32u, 0x42u);
    CHECK(buf.Append(data.data(), data.size()));
    const auto detached = buf.Detach();
    CHECK(detached.size == data.size());
    CHECK(buf.Size() == 0u);
    CHECK(!buf.Failed());

    const std::array<std::uint8_t, 5> next = {1, 2, 3, 4, 5};
    CHECK(buf.Append(next.data(), next.size()));
    CHECK(buf.Size() == 5u);
    const auto flat = buf.CopyToVector();
    CHECK(flat.size() == 5u && std::memcmp(flat.data(), next.data(), 5u) == 0);

    // 2. Detaching a failed buffer returns empty and clears Failed().
    buf.MarkFailed();
    const auto emptyDetached = buf.Detach();
    CHECK(emptyDetached.size == 0u);
    CHECK(!buf.Failed());
    CHECK(buf.Append(next.data(), next.size()));

    // 3. RmgrWriter::Detach resets eventPayloadsWritten_ so the next match can write EventPayloads.
    RmgrWriter w;
    CHECK(w.WriteEventPayloads({}));
    CHECK(w.WriteMatchEnd({10, MatchEndReason::Normal}));
    const auto detachedMatch = w.Detach();
    CHECK(detachedMatch.size > 0u);
    CHECK(w.WriteEventPayloads({}));
    CHECK(!w.Failed());
}

void TestDeflateRoundTripAndDeferredSaves()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("roundtrip");
    ClearWarnings();

    // Build expected stream inline with SaveData between CheatCode and InputFrames.
    const RawSaveKind eeprom{SaveKind::Eeprom, std::vector<std::uint8_t>(512u, 0x5Au)};
    const RawSaveKind sram{SaveKind::Sram, {0x04, 0x03, 0x02, 0x01, 0x08, 0x07, 0x06, 0x05}};

    MatchStartData start;
    start.playerNames = {"Alice", "Bob", "", ""};
    start.slotType = {SlotType::Human, SlotType::Human, SlotType::Empty, SlotType::Empty};
    SessionSettingsData sess{1u, 0u, -1, 1u, 2u, 0u, 1u};
    CheatCodeData cheat{0, 0u, 0x80112233u, 0x00001234u};

    RmgrWriter expectedWriter;
    CHECK(expectedWriter.WriteEventPayloads({}));
    CHECK(expectedWriter.WriteMatchStart(start));
    CHECK(expectedWriter.WriteSessionSettings(sess));
    CHECK(expectedWriter.WriteCheatCode(cheat));
    CHECK(expectedWriter.WriteSaveData(eeprom, 0));
    CHECK(expectedWriter.WriteSaveData(sram, 0));
    // Write enough InputFrames to span past one 256 KiB slab (> 27,000 * 10 B).
    for (int f = 0; f < 28000; ++f)
    {
        CHECK(expectedWriter.WriteInputFrame({f, 0u, static_cast<std::uint16_t>(f & 0xFFFF), 10, -10}));
    }
    CHECK(expectedWriter.WriteMatchEnd({27999, MatchEndReason::Normal}));
    const std::vector<std::uint8_t> expectedStream = expectedWriter.CopyBytes();

    // Build the same match using deferred off-thread SaveData expansion.
    RmgrWriter deferredWriter;
    CHECK(deferredWriter.WriteEventPayloads({}));
    CHECK(deferredWriter.WriteMatchStart(start));
    CHECK(deferredWriter.WriteSessionSettings(sess));
    CHECK(deferredWriter.WriteCheatCode(cheat));
    const std::size_t saveOffset = deferredWriter.CopyBytes().size();
    for (int f = 0; f < 28000; ++f)
    {
        CHECK(deferredWriter.WriteInputFrame({f, 0u, static_cast<std::uint16_t>(f & 0xFFFF), 10, -10}));
    }
    CHECK(deferredWriter.WriteMatchEnd({27999, MatchEndReason::Normal}));

    WriteJob job;
    job.targetPath = dir / "sub" / "match.rmgr";
    job.header.familyVersion = 0;
    job.header.goodName = "Super Smash Bros. (U) [!]";
    job.header.clientName = "RMG-K test";
    job.header.recordedAtEpochMillis = 1796157856283ull;
    job.events = deferredWriter.Detach();
    job.deferredSaves = {eeprom, sram};
    job.deferredSavesOffset = saveOffset;
    job.deferredSavesFrame = 0;

    AsyncFileWriter writer;
    CHECK(writer.Enqueue(std::move(job)));
    CHECK(writer.Flush(std::chrono::seconds(10)));
    CHECK(GetWarnings().empty());

    const std::vector<std::uint8_t> fileBytes = ReadFileBytes(dir / "sub" / "match.rmgr");
    CHECK(fileBytes.size() > kHeaderSize);
    CHECK(std::memcmp(fileBytes.data(), "RMGR", 4) == 0);
    CHECK(fileBytes[0x04] == kContainerVersion);
    const std::uint32_t uncompLen = ReadLe32(fileBytes.data() + 0x80);
    const std::uint32_t compLen = ReadLe32(fileBytes.data() + 0x84);
    CHECK(uncompLen == expectedStream.size());
    CHECK(fileBytes.size() == kHeaderSize + compLen);

    std::vector<std::uint8_t> decompressed(uncompLen);
    uLongf destLen = uncompLen;
    CHECK(uncompress(decompressed.data(), &destLen,
                     fileBytes.data() + kHeaderSize, compLen) == Z_OK);
    CHECK(destLen == expectedStream.size());
    CHECK(decompressed == expectedStream);

    std::filesystem::remove_all(dir);
}

void TestCollisionAvoidanceAndDestructorDrain()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("collision");
    ClearWarnings();
    const std::filesystem::path preferred = dir / "20261211-010000.rmgr";

    {
        AsyncFileWriter writer;
        for (int i = 0; i < 3; ++i)
        {
            RmgrWriter w;
            CHECK(w.WriteEventPayloads({}));
            CHECK(w.WriteMatchEnd({i, MatchEndReason::Normal}));
            WriteJob job;
            job.targetPath = preferred;
            job.events = w.Detach();
            CHECK(writer.Enqueue(std::move(job)));
        }
        // Let ~AsyncFileWriter() drain all 3 jobs without calling Flush().
    }

    CHECK(GetWarnings().empty());
    CHECK(std::filesystem::exists(dir / "20261211-010000.rmgr"));
    CHECK(std::filesystem::exists(dir / "20261211-010000-2.rmgr"));
    CHECK(std::filesystem::exists(dir / "20261211-010000-3.rmgr"));
    CHECK(!std::filesystem::exists(dir / "20261211-010000.rmgr.tmp"));

    std::filesystem::remove_all(dir);
}

void TestQueueOverflowAndBadPathWarnings()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("errors");

    // 1. Uncreatable parent directory (parent path is a regular file) emits warning and leaves no file.
    ClearWarnings();
    const std::filesystem::path blocker = dir / "not_a_dir";
    {
        std::ofstream f(blocker, std::ios::binary);
        f << "x";
    }
    {
        AsyncFileWriter writer;
        RmgrWriter w;
        CHECK(w.WriteEventPayloads({}));
        WriteJob job;
        job.targetPath = blocker / "match.rmgr";
        job.events = w.Detach();
        CHECK(writer.Enqueue(std::move(job)));
        CHECK(writer.Flush(std::chrono::seconds(5)));
    }
    CHECK(!GetWarnings().empty());
    CHECK(!std::filesystem::exists(blocker / "match.rmgr"));

    // 2. Bounded queue overflow emits user-visible warning rather than dropping silently.
    ClearWarnings();
    {
        AsyncFileWriter smallWriter(1u);
        std::vector<std::uint8_t> noisy(EventBuffer::kSlabSize * 4u);
        std::uint32_t state = 0x12345678u;
        for (std::uint8_t& b : noisy)
        {
            state = state * 1664525u + 1013904223u;
            b = static_cast<std::uint8_t>(state >> 24);
        }

        int dropped = 0;
        for (int i = 0; i < 8; ++i)
        {
            EventBuffer eb;
            CHECK(eb.Append(noisy.data(), noisy.size()));
            WriteJob job;
            job.targetPath = dir / ("burst_" + std::to_string(i) + ".rmgr");
            job.events = eb.Detach();
            if (!smallWriter.Enqueue(std::move(job)))
            {
                ++dropped;
            }
        }
        CHECK(dropped > 0);
        CHECK(smallWriter.Flush(std::chrono::seconds(30)));
    }
    bool sawQueueFull = false;
    for (const std::string& msg : GetWarnings())
    {
        if (msg.find("write queue full") != std::string::npos)
        {
            sawQueueFull = true;
        }
    }
    CHECK(sawQueueFull);

    std::filesystem::remove_all(dir);
}
} // namespace

void CoreAddCallbackMessage(CoreDebugMessageType /*type*/, std::string message)
{
    std::lock_guard<std::mutex> lock(g_WarnMutex);
    g_Warnings.push_back(std::move(message));
}

int main()
{
    TestDetachAndReuse();
    TestDeflateRoundTripAndDeferredSaves();
    TestCollisionAvoidanceAndDestructorDrain();
    TestQueueOverflowAndBadPathWarnings();

    if (g_Failures != 0)
    {
        std::fprintf(stderr, "test_async_file_writer: %d check(s) failed\n", g_Failures);
        return EXIT_FAILURE;
    }

    std::printf("test_async_file_writer: all checks passed\n");
    return EXIT_SUCCESS;
}
