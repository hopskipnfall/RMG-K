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
#include "Replay/RmgrWriter.hpp"

#include <zlib.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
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

bool HasWarningContaining(const char* needle)
{
    for (const std::string& msg : GetWarnings())
    {
        if (msg.find(needle) != std::string::npos) { return true; }
    }
    return false;
}

std::atomic<int> g_Failures{0};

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

std::int32_t ReadLeS32(const std::uint8_t* p)
{
    return static_cast<std::int32_t>(ReadLe32(p));
}

std::vector<std::uint8_t> ReadFileBytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<std::uint8_t>(
        std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

bool DecompressRmgrFile(const std::filesystem::path& path, std::vector<std::uint8_t>& outStream)
{
    const auto fileBytes = ReadFileBytes(path);
    if (fileBytes.size() < rmgk::replay::kHeaderSize) { return false; }
    if (std::memcmp(fileBytes.data(), "RMGR", 4) != 0) { return false; }
    if (fileBytes[0x04] != rmgk::replay::kContainerVersion) { return false; }
    const std::uint32_t uncompLen = ReadLe32(fileBytes.data() + 0x80);
    const std::uint32_t compLen = ReadLe32(fileBytes.data() + 0x84);
    if (fileBytes.size() != rmgk::replay::kHeaderSize + compLen) { return false; }
    outStream.resize(uncompLen);
    uLongf destLen = uncompLen;
    return uncompress(outStream.data(), &destLen,
                      fileBytes.data() + rmgk::replay::kHeaderSize, compLen) == Z_OK &&
           destLen == uncompLen;
}

std::filesystem::path MakeTempDir(const std::string& tag)
{
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path dir =
        std::filesystem::temp_directory_path() / ("rmgk_test_" + tag + "_" + std::to_string(now));
    std::filesystem::create_directories(dir);
    return dir;
}

std::vector<std::uint8_t> MakeIncompressiblePayload(std::size_t bytes, std::uint32_t seed)
{
    std::vector<std::uint8_t> out(bytes);
    std::uint32_t state = seed;
    for (std::uint8_t& b : out)
    {
        state = state * 1664525u + 1013904223u;
        b = static_cast<std::uint8_t>(state >> 24);
    }
    return out;
}

void TestDetachAndReuse()
{
    using namespace rmgk::replay;

    EventBuffer buf;
    std::vector<std::uint8_t> data(EventBuffer::kSlabSize + 32u, 0x42u);
    CHECK(buf.Append(data.data(), data.size()));
    const auto detached = buf.Detach();
    CHECK(!detached.failed && detached.size == data.size());
    CHECK(buf.Size() == 0u && !buf.Failed());

    const std::array<std::uint8_t, 5> next = {1, 2, 3, 4, 5};
    CHECK(buf.Append(next.data(), next.size()));
    const auto flat = buf.CopyToVector();
    CHECK(flat.size() == 5u && std::memcmp(flat.data(), next.data(), 5u) == 0);

    // Detach() must NOT clear Failed(); only Clear()/Reset() clears it.
    buf.MarkFailed();
    const auto failedDetached = buf.Detach();
    CHECK(failedDetached.failed && failedDetached.size == 0u);
    CHECK(buf.Failed());
    CHECK(!buf.Append(next.data(), next.size()));
    buf.Clear();
    CHECK(!buf.Failed() && buf.Append(next.data(), next.size()));

    RmgrWriter w;
    CHECK(w.WriteEventPayloads({}));
    CHECK(w.WriteMatchEnd({10, MatchEndReason::Normal}));
    const auto detachedMatch = w.Detach();
    CHECK(!detachedMatch.failed && detachedMatch.size > 0u);
    CHECK(w.WriteEventPayloads({}) && !w.Failed());

    // Failed RmgrWriter stays failed across Detach() until Reset().
    CHECK(!w.WriteInputFrame({0, 99u, 0u, 0, 0}));
    CHECK(w.Failed());
    const auto failedMatch = w.Detach();
    CHECK(failedMatch.failed && failedMatch.size == 0u);
    CHECK(w.Failed());
    CHECK(!w.WriteEventPayloads({}));
    w.Reset();
    CHECK(!w.Failed() && w.WriteEventPayloads({}));
}

void TestDeflateRoundTrip()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("roundtrip");
    ClearWarnings();

    RmgrWriter w;
    CHECK(w.WriteEventPayloads({}));
    MatchStartData start;
    start.playerNames = {"Alice", "Bob", "", ""};
    start.slotType = {SlotType::Human, SlotType::Human, SlotType::Empty, SlotType::Empty};
    CHECK(w.WriteMatchStart(start));
    CHECK(w.WriteSessionSettings({1u, 0u, -1, 1u, 2u, 0u, 1u}));
    CHECK(w.WriteCheatCode({0, 0u, 0x80112233u, 0x00001234u}));
    CHECK(w.WriteSaveData({SaveKind::Eeprom, std::vector<std::uint8_t>(512u, 0x5Au)}, 0));
    CHECK(w.WriteSaveData({SaveKind::Sram, {0x04, 0x03, 0x02, 0x01, 0x08, 0x07, 0x06, 0x05}}, 0));
    for (int f = 0; f < 28000; ++f)
    {
        CHECK(w.WriteInputFrame({f, 0u, static_cast<std::uint16_t>(f & 0xFFFF), 10, -10}));
    }
    CHECK(w.WriteMatchEnd({27999, MatchEndReason::Normal}));
    const std::vector<std::uint8_t> expectedStream = w.CopyBytes();

    WriteJob job;
    job.targetPath = dir / "sub" / "match.rmgr";
    job.header.goodName = "Super Smash Bros. (U) [!]";
    job.header.clientName = "RMG-K test";
    job.header.recordedAtEpochMillis = 1796157856283ull;
    job.events = w.Detach();

    AsyncFileWriter writer;
    CHECK(writer.Start());
    CHECK(writer.Enqueue(std::move(job)));
    CHECK(writer.Flush(std::chrono::seconds(10)));
    CHECK(GetWarnings().empty());

    std::vector<std::uint8_t> decompressed;
    CHECK(DecompressRmgrFile(dir / "sub" / "match.rmgr", decompressed));
    CHECK(decompressed == expectedStream);

    std::filesystem::remove_all(dir);
}

void TestValidationLifecycleAndConcurrentShutdown()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("lifecycle");

    // 1. Enqueue before Start() warns and rejects.
    ClearWarnings();
    {
        AsyncFileWriter writer;
        RmgrWriter w;
        CHECK(w.WriteEventPayloads({}));
        CHECK(!writer.Enqueue({dir / "early.rmgr", {}, w.Detach()}));
        CHECK(HasWarningContaining("not started"));
    }

    // 2. Empty and failed streams rejected with warning.
    ClearWarnings();
    {
        AsyncFileWriter writer;
        CHECK(writer.Start());
        CHECK(!writer.Enqueue({dir / "empty.rmgr", {}, {}}));
        CHECK(HasWarningContaining("empty event stream"));

        ClearWarnings();
        RmgrWriter bad;
        CHECK(!bad.WriteInputFrame({0, 99u, 0u, 0, 0}));
        CHECK(!writer.Enqueue({dir / "failed.rmgr", {}, bad.Detach()}));
        CHECK(HasWarningContaining("failed event stream"));

        // 3. Concurrent Shutdown() calls both wait for the in-flight job to complete.
        const auto noisy = MakeIncompressiblePayload(EventBuffer::kSlabSize * 4u, 0x1111u);
        EventBuffer eb;
        CHECK(eb.Append(noisy.data(), noisy.size()));
        const std::filesystem::path target = dir / "concurrent_shutdown.rmgr";
        CHECK(writer.Enqueue({target, {}, eb.Detach()}));

        bool t1SawFile = false;
        bool t2SawFile = false;
        std::thread t1([&]() {
            writer.Shutdown(std::chrono::seconds(10));
            t1SawFile = std::filesystem::exists(target);
        });
        std::thread t2([&]() {
            writer.Shutdown(std::chrono::seconds(10));
            t2SawFile = std::filesystem::exists(target);
        });
        t1.join();
        t2.join();
        CHECK(t1SawFile && t2SawFile);

        // 4. Enqueue after Shutdown() warns and rejects.
        ClearWarnings();
        RmgrWriter after;
        CHECK(after.WriteEventPayloads({}));
        CHECK(!writer.Enqueue({dir / "after.rmgr", {}, after.Detach()}));
        CHECK(HasWarningContaining("shutting down"));
    }

    std::filesystem::remove_all(dir);
}

void TestPreExistingTempAndFailureCleanup()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("cleanup");

    // 1. Pre-existing .tmp file in target directory is untouched and does not break writing.
    ClearWarnings();
    const std::filesystem::path strayTmp = dir / "match.rmgr.tmp";
    {
        std::ofstream f(strayTmp, std::ios::binary);
        f << "other-process-tmp";
    }
    {
        AsyncFileWriter writer;
        CHECK(writer.Start());
        RmgrWriter w;
        CHECK(w.WriteEventPayloads({}));
        CHECK(w.WriteMatchEnd({5, MatchEndReason::Normal}));
        CHECK(writer.Enqueue({dir / "match.rmgr", {}, w.Detach()}));
        CHECK(writer.Flush(std::chrono::seconds(5)));
    }
    CHECK(GetWarnings().empty());
    CHECK(std::filesystem::exists(dir / "match.rmgr"));
    const auto tmpBytes = ReadFileBytes(strayTmp);
    CHECK(tmpBytes.size() == 17u);

    // 2. Uncreatable parent directory warns and leaves no stray files.
    ClearWarnings();
    const std::filesystem::path blocker = dir / "not_a_dir";
    {
        std::ofstream f(blocker, std::ios::binary);
        f << "x";
    }
    {
        AsyncFileWriter writer;
        CHECK(writer.Start());
        RmgrWriter w;
        CHECK(w.WriteEventPayloads({}));
        CHECK(writer.Enqueue({blocker / "fail.rmgr", {}, w.Detach()}));
        CHECK(writer.Flush(std::chrono::seconds(5)));
    }
    CHECK(!GetWarnings().empty());
    CHECK(!std::filesystem::exists(blocker / "fail.rmgr"));

#ifndef _WIN32
    // 3. Unwritable directory fails temp creation / finalize cleanly with zero stray .tmp files.
    ClearWarnings();
    const std::filesystem::path roDir = dir / "readonly";
    std::filesystem::create_directories(roDir);
    std::filesystem::permissions(roDir, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    {
        AsyncFileWriter writer;
        CHECK(writer.Start());
        RmgrWriter w;
        CHECK(w.WriteEventPayloads({}));
        CHECK(writer.Enqueue({roDir / "cant_write.rmgr", {}, w.Detach()}));
        CHECK(writer.Flush(std::chrono::seconds(5)));
    }
    CHECK(!GetWarnings().empty());
    CHECK(std::filesystem::is_empty(roDir));
    std::filesystem::permissions(roDir, std::filesystem::perms::owner_all);
#endif

    std::filesystem::remove_all(dir);
}

void TestTwoWritersRacing()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("race");
    ClearWarnings();
    const std::filesystem::path sharedTarget = dir / "race.rmgr";
    constexpr int kPerWriter = 200;

    AsyncFileWriter wA(kPerWriter);
    AsyncFileWriter wB(kPerWriter);
    CHECK(wA.Start() && wB.Start());

    auto runWriter = [&](AsyncFileWriter& writer, int baseId) {
        for (int i = 0; i < kPerWriter; ++i)
        {
            RmgrWriter rw;
            CHECK(rw.WriteEventPayloads({}));
            CHECK(rw.WriteMatchEnd({baseId + i, MatchEndReason::Normal}));
            CHECK(writer.Enqueue({sharedTarget, {}, rw.Detach()}));
        }
    };

    std::thread tA(runWriter, std::ref(wA), 0);
    std::thread tB(runWriter, std::ref(wB), kPerWriter);
    tA.join();
    tB.join();
    CHECK(wA.Flush(std::chrono::seconds(60)));
    CHECK(wB.Flush(std::chrono::seconds(60)));
    CHECK(GetWarnings().empty());

    std::set<std::int32_t> seenIds;
    int rmgrCount = 0;
    int tmpCount = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir))
    {
        if (entry.path().extension() == ".tmp")
        {
            ++tmpCount;
            continue;
        }
        if (entry.path().extension() == ".rmgr")
        {
            ++rmgrCount;
            std::vector<std::uint8_t> stream;
            CHECK(DecompressRmgrFile(entry.path(), stream));
            // EventPayloads (20 B) + MatchEnd code (1 B) + finalFrame (4 B) + endReason (1 B) = 26 B.
            CHECK(stream.size() == 26u);
            if (stream.size() == 26u)
            {
                seenIds.insert(ReadLeS32(stream.data() + 21u));
            }
        }
    }
    CHECK(tmpCount == 0);
    CHECK(rmgrCount == 2 * kPerWriter);
    CHECK(seenIds.size() == static_cast<std::size_t>(2 * kPerWriter));

    std::filesystem::remove_all(dir);
}

void TestOverflowAndBoundedShutdownTimeout()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("overflow_timeout");
    const auto bigPayload = MakeIncompressiblePayload(EventBuffer::kSlabSize * 12u, 0xCAFEBABEu);

    // 1. Bounded queue overflow emits user-visible warning deterministically.
    ClearWarnings();
    {
        AsyncFileWriter smallWriter(1u);
        CHECK(smallWriter.Start());
        int dropped = 0;
        for (int i = 0; i < 6; ++i)
        {
            EventBuffer eb;
            CHECK(eb.Append(bigPayload.data(), bigPayload.size()));
            if (!smallWriter.Enqueue({dir / ("ovf_" + std::to_string(i) + ".rmgr"), {}, eb.Detach()}))
            {
                ++dropped;
            }
        }
        CHECK(dropped >= 3);
        CHECK(smallWriter.Flush(std::chrono::seconds(30)));
    }
    CHECK(HasWarningContaining("write queue full"));

    // 2. Bounded Shutdown(1ms) drops remaining queued matches and warns with count.
    ClearWarnings();
    {
        AsyncFileWriter writer(8u);
        CHECK(writer.Start());
        for (int i = 0; i < 4; ++i)
        {
            EventBuffer eb;
            CHECK(eb.Append(bigPayload.data(), bigPayload.size()));
            CHECK(writer.Enqueue({dir / ("to_" + std::to_string(i) + ".rmgr"), {}, eb.Detach()}));
        }
        writer.Shutdown(std::chrono::milliseconds(1));
    }
    CHECK(HasWarningContaining("shutdown timed out"));

    int writtenTimeoutFiles = 0;
    for (int i = 0; i < 4; ++i)
    {
        if (std::filesystem::exists(dir / ("to_" + std::to_string(i) + ".rmgr")))
        {
            ++writtenTimeoutFiles;
        }
    }
    CHECK(writtenTimeoutFiles < 4);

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
    TestDeflateRoundTrip();
    TestValidationLifecycleAndConcurrentShutdown();
    TestPreExistingTempAndFailureCleanup();
    TestTwoWritersRacing();
    TestOverflowAndBoundedShutdownTimeout();

    if (g_Failures.load() != 0)
    {
        std::fprintf(stderr, "test_async_file_writer: %d check(s) failed\n", g_Failures.load());
        return EXIT_FAILURE;
    }

    std::printf("test_async_file_writer: all checks passed\n");
    return EXIT_SUCCESS;
}
