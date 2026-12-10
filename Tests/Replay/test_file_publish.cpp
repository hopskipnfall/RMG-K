/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "Replay/FilePublish.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace
{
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
        std::filesystem::temp_directory_path() / ("rmgk_pub_" + tag + "_" + std::to_string(now));
    std::filesystem::create_directories(dir);
    return dir;
}

void TestSuffixSelectionAndHeadBody()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("suffix");
    const std::array<std::uint8_t, 4> head = {'R', 'M', 'G', 'R'};
    const std::array<std::uint8_t, 3> body = {0xAA, 0xBB, 0xCC};

    const auto r1 = PublishFile(dir / "nested", "match", ".rmgr", head, body);
    CHECK(r1.path.has_value() && r1.error.empty());
    CHECK(r1.path->filename() == "match.rmgr");
    const auto bytes1 = ReadFileBytes(*r1.path);
    const std::array<std::uint8_t, 7> expected = {'R', 'M', 'G', 'R', 0xAA, 0xBB, 0xCC};
    CHECK(bytes1.size() == expected.size() && std::memcmp(bytes1.data(), expected.data(), expected.size()) == 0);

    const auto r2 = PublishFile(dir / "nested", "match", ".rmgr", head);
    CHECK(r2.path.has_value() && r2.path->filename() == "match-2.rmgr");
    const auto r3 = PublishFile(dir / "nested", "match", ".rmgr", head);
    CHECK(r3.path.has_value() && r3.path->filename() == "match-3.rmgr");

    // Empty stem rejected cleanly.
    const auto badStem = PublishFile(dir, "", ".rmgr", head);
    CHECK(!badStem.path.has_value() && !badStem.error.empty());

    std::filesystem::remove_all(dir);
}

void TestPreExistingTempAndFailureCleanup()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("cleanup");
    const std::array<std::uint8_t, 4> data = {1, 2, 3, 4};

    // 1. Pre-existing .tmp file is untouched and does not block publishing.
    const std::filesystem::path strayTmp = dir / "match.rmgr.tmp";
    {
        std::ofstream f(strayTmp, std::ios::binary);
        f << "keep-me-intact";
    }
    const auto ok = PublishFile(dir, "match", ".rmgr", data);
    CHECK(ok.path.has_value() && ok.path->filename() == "match.rmgr");
    CHECK(ReadFileBytes(strayTmp).size() == 14u);

    // 2. Parent path blocked by a regular file returns error and leaves no stray file.
    const std::filesystem::path blocker = dir / "not_a_dir";
    {
        std::ofstream f(blocker, std::ios::binary);
        f << "x";
    }
    const auto badDir = PublishFile(blocker, "fail", ".rmgr", data);
    CHECK(!badDir.path.has_value() && !badDir.error.empty());

#ifndef _WIN32
    // 3. Unwritable directory fails cleanly and leaves zero stray .tmp or target files.
    const std::filesystem::path roDir = dir / "readonly";
    std::filesystem::create_directories(roDir);
    std::filesystem::permissions(
        roDir, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
    const auto roRes = PublishFile(roDir, "cant_write", ".rmgr", data);
    CHECK(!roRes.path.has_value() && !roRes.error.empty());
    CHECK(std::filesystem::is_empty(roDir));
    std::filesystem::permissions(roDir, std::filesystem::perms::owner_all);
#endif

    std::filesystem::remove_all(dir);
}

void TestRacingWriters()
{
    using namespace rmgk::replay;

    const std::filesystem::path dir = MakeTempDir("race");
    constexpr int kPerThread = 200;

    auto worker = [&](int baseId) {
        for (int i = 0; i < kPerThread; ++i)
        {
            const std::uint32_t id = static_cast<std::uint32_t>(baseId + i);
            const std::array<std::uint8_t, 4> payload = {
                static_cast<std::uint8_t>(id & 0xFFu),
                static_cast<std::uint8_t>((id >> 8) & 0xFFu),
                static_cast<std::uint8_t>((id >> 16) & 0xFFu),
                static_cast<std::uint8_t>((id >> 24) & 0xFFu),
            };
            const auto res = PublishFile(dir, "race", ".rmgr", payload);
            CHECK(res.path.has_value() && res.error.empty());
        }
    };

    std::thread t1(worker, 0);
    std::thread t2(worker, kPerThread);
    t1.join();
    t2.join();

    std::set<std::uint32_t> seenIds;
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
            const auto bytes = ReadFileBytes(entry.path());
            CHECK(bytes.size() == 4u);
            if (bytes.size() == 4u)
            {
                const std::uint32_t id = static_cast<std::uint32_t>(bytes[0]) |
                                         (static_cast<std::uint32_t>(bytes[1]) << 8) |
                                         (static_cast<std::uint32_t>(bytes[2]) << 16) |
                                         (static_cast<std::uint32_t>(bytes[3]) << 24);
                seenIds.insert(id);
            }
        }
    }
    CHECK(tmpCount == 0);
    CHECK(rmgrCount == 2 * kPerThread);
    CHECK(seenIds.size() == static_cast<std::size_t>(2 * kPerThread));

    std::filesystem::remove_all(dir);
}
} // namespace

int main()
{
    TestSuffixSelectionAndHeadBody();
    TestPreExistingTempAndFailureCleanup();
    TestRacingWriters();

    if (g_Failures.load() != 0)
    {
        std::fprintf(stderr, "test_file_publish: %d check(s) failed\n", g_Failures.load());
        return EXIT_FAILURE;
    }

    std::printf("test_file_publish: all checks passed\n");
    return EXIT_SUCCESS;
}
