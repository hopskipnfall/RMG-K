/*
 * Standalone unit test for Replay::FlushPendingWrites().
 *
 * Compiles directly against Source/RMG-Core/Replay.cpp with minimal in-process
 * stubs (zero emulator processes required):
 *
 *   g++ -std=c++17 -O2 -Wall -Wextra -DRMGK_GAME_STATS \
 *     -ISource/RMG-Core \
 *     -ISource/3rdParty/mupen64plus-core/src/api \
 *     Tools/rmgr-flush-test/test_replay_flush.cpp \
 *     Source/RMG-Core/Replay.cpp \
 *     -lz -lpthread -o /tmp/test_replay_flush && /tmp/test_replay_flush
 */
#include "Callback.hpp"
#include "Cheats.hpp"
#include "File.hpp"
#include "NetplaySave.hpp"
#include "Replay.hpp"
#include "ReplayMemory.hpp"
#include "RomSettings.hpp"
#include "Settings.hpp"
#include "Version.hpp"
#include "m64p/Api.hpp"

#include <zlib.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <unistd.h>
#include <vector>

#define CHECK(cond)                                                                           \
    do                                                                                        \
    {                                                                                         \
        if (!(cond))                                                                          \
        {                                                                                     \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " << #cond   \
                      << std::endl;                                                           \
            std::exit(1);                                                                     \
        }                                                                                     \
    } while (0)

namespace m64p
{
CoreApi::CoreApi(void) {}
CoreApi::~CoreApi(void) {}
bool CoreApi::Hook(m64p_dynlib_handle) { return false; }
bool CoreApi::IsHooked(void) { return false; }
ConfigApi::ConfigApi(void) {}
ConfigApi::~ConfigApi(void) {}
bool ConfigApi::Hook(m64p_dynlib_handle) { return false; }
CoreApi Core;
ConfigApi Config;
} // namespace m64p

namespace
{
struct MockState
{
    uint8_t screen = 0x10;
    int32_t rngSeed = 42;
    ReplayMemory::MatchInfo matchInfo{};
    ReplayMemory::PortMatchInfo portInfo[4]{};
    ReplayMemory::PortPlayerState playerState[4]{};
};

MockState g_Mock;
std::mutex g_MsgMutex;
int g_WroteCount = 0;
int g_FailedForWritingCount = 0;

void ResetMock(void)
{
    g_Mock = MockState{};
    g_Mock.screen = ReplayMemory::kVsBattleScreenId;
    g_Mock.matchInfo.valid = true;
    g_Mock.matchInfo.matchInfoPtr = 0x80100000;
    g_Mock.matchInfo.stageId = 0x06;
    g_Mock.matchInfo.gameType = 2;
    g_Mock.matchInfo.stockCountSetting = 3;
    g_Mock.matchInfo.timeLimitMinutes = 100;
    g_Mock.matchInfo.damageRatio = 100;
    g_Mock.matchInfo.gameStatus = 0;

    for (int p = 0; p < 4; p++)
    {
        g_Mock.portInfo[p] = ReplayMemory::PortMatchInfo{};
        g_Mock.portInfo[p].slotType = (p < 2) ? 0 : 2;
        g_Mock.portInfo[p].seated = (p < 2);
        g_Mock.portInfo[p].characterId = static_cast<uint8_t>(p);
        g_Mock.portInfo[p].stocksRemaining = (p < 2) ? 4 : -1;

        g_Mock.playerState[p] = ReplayMemory::PortPlayerState{};
        g_Mock.playerState[p].valid = (p < 2);
        g_Mock.playerState[p].facingDirection = 1;
        g_Mock.playerState[p].scaleX = 1.0f;
        g_Mock.playerState[p].scaleY = 1.0f;
    }
}

void VerifyValidRmgr(const std::filesystem::path& path, int32_t expectedFinalFrame, uint8_t expectedEndReason)
{
    std::ifstream f(path, std::ios::binary);
    CHECK(f.is_open());
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(raw.size() > 136);
    CHECK(std::memcmp(raw.data(), "RMGR", 4) == 0);
    CHECK(raw[4] == 6);

    uint32_t ulen = 0;
    uint32_t clen = 0;
    std::memcpy(&ulen, raw.data() + 0x80, sizeof(ulen));
    std::memcpy(&clen, raw.data() + 0x84, sizeof(clen));
    CHECK(raw.size() == 136u + clen);

    std::vector<uint8_t> ev(ulen);
    uLongf destLen = ulen;
    CHECK(uncompress(ev.data(), &destLen, raw.data() + 136, clen) == Z_OK);
    CHECK(destLen == ulen);

    // Walk to MatchEnd (0x05)
    size_t pos = 0;
    CHECK(ev[pos++] == 0x01);
    const uint8_t count = ev[pos++];
    uint16_t sizes[256]{};
    for (uint8_t i = 0; i < count; i++)
    {
        const uint8_t code = ev[pos++];
        uint16_t sz = 0;
        std::memcpy(&sz, ev.data() + pos, sizeof(sz));
        pos += 2;
        sizes[code] = sz;
    }
    bool sawEnd = false;
    while (pos < ev.size())
    {
        const uint8_t code = ev[pos++];
        const uint16_t sz = sizes[code];
        CHECK(pos + sz <= ev.size());
        if (code == 0x05)
        {
            int32_t finalFrame = 0;
            std::memcpy(&finalFrame, ev.data() + pos, sizeof(finalFrame));
            const uint8_t endReason = ev[pos + 4];
            CHECK(finalFrame == expectedFinalFrame);
            CHECK(endReason == expectedEndReason);
            sawEnd = true;
        }
        pos += sz;
    }
    CHECK(sawEnd);
}
} // namespace

void CoreAddCallbackMessage(CoreDebugMessageType type, std::string message)
{
    std::lock_guard<std::mutex> lock(g_MsgMutex);
    if (type == CoreDebugMessageType::Warning && message.find(" for writing") != std::string::npos)
    {
        g_FailedForWritingCount++;
    }
    if (message.rfind("Replay: wrote ", 0) == 0)
    {
        g_WroteCount++;
    }
}

bool CoreSettingsGetBoolValue(SettingsID id) { return id == SettingsID::GameStats_ReplayEnabled; }
int CoreSettingsGetIntValue(SettingsID) { return 0; }
std::filesystem::path CoreFindCollisionFreePath(std::filesystem::path desiredPath)
{
    return desiredPath;
}
bool CoreGetCurrentRomSettings(CoreRomSettings& s)
{
    s = CoreRomSettings{};
    s.GoodName = "Nintendo All-Star! Dairantou Smash Brothers (J) [!]";
    s.CountPerOp = 1;
    s.SiDMADuration = -1;
    s.SaveType = 2;
    return true;
}
bool CoreGetAppliedCheatCodes(std::vector<CoreAppliedCheatCode>& codes)
{
    codes.clear();
    return true;
}
std::string CoreGetVersion(void) { return "test"; }
bool CoreGetRunningSaveData(CoreNetplaySaveData&, uint32_t&) { return false; }
int CoreGetRunningSaveSource(void) { return -1; }

namespace ReplayMemory
{
void SetRomVariant(RomVariant) {}
bool IsInVsMatchScreen(void) { return g_Mock.screen == kVsBattleScreenId; }
uint8_t ReadCurrentScreen(void) { return g_Mock.screen; }
int32_t ReadRngSeed(void) { return g_Mock.rngSeed; }
bool IsSaltyRunbackActive(void) { return false; }
MatchInfo ReadMatchInfo(void)
{
    g_Mock.matchInfo.rngSeed = g_Mock.rngSeed;
    return g_Mock.matchInfo;
}
PortMatchInfo ReadPortMatchInfo(uint32_t, int port) { return g_Mock.portInfo[port]; }
PortPlayerState ReadPortPlayerState(uint32_t, int port) { return g_Mock.playerState[port]; }
ControllerInput ReadControllerDevice(int) { return ControllerInput{0, 0, 0}; }
uint8_t ReadPausingPort(void) { return 0; }
std::vector<ItemObject> ReadItemObjects(void) { return {}; }
StageHazards ReadStageHazards(uint8_t) { return StageHazards{false, false}; }
RemixSettings ReadRemixSettings(void) { return RemixSettings{}; }
uint32_t ReadGlobalFrameCounter(void) { return 0; }
uint32_t ReadExtendedItemToggles(void) { return 0; }
std::vector<uint32_t> ReadRemixTogglesList(void) { return {}; }
std::array<uint32_t, kRemixCssPanelElementCount> ReadRemixCssPanelSettings(void) { return {}; }
std::array<uint32_t, kRemixModeGlobalCount> ReadRemixModeGlobals(void) { return {}; }
} // namespace ReplayMemory

int main(void)
{
    std::string tmpl = (std::filesystem::temp_directory_path() / "rmgr_flush_unit_test_XXXXXX").string();
    std::vector<char> tmplBuf(tmpl.begin(), tmpl.end());
    tmplBuf.push_back('\0');
    char* created = ::mkdtemp(tmplBuf.data());
    CHECK(created != nullptr);
    const std::filesystem::path tmpDir(created);
    std::error_code ec;

    // 1. FlushPendingWrites with no active writes returns immediately.
    Replay::FlushPendingWrites();
    CHECK(Replay::FlushPendingWrites(std::chrono::seconds(5)));

    // 2. Large match (~15,000 frames -> ~2.5 MB uncompressed) finalized inside
    // OnEmulationStop(), immediately followed by FlushPendingWrites() with NO sleep.
    {
        g_WroteCount = 0;
        Replay::SetEnabledOverride(true);
        Replay::SetOutputPathOverride((tmpDir / "large.rmgr").string());
        Replay::OnEmulationStart();
        ResetMock();

        g_Mock.screen = 0x10;
        Replay::OnFrame();
        g_Mock.screen = ReplayMemory::kVsBattleScreenId;
        g_Mock.matchInfo.gameStatus = 0;
        for (int i = 0; i < 10; i++)
        {
            g_Mock.rngSeed = i;
            Replay::OnFrame();
        }
        g_Mock.matchInfo.gameStatus = 1;
        for (int i = 0; i < 15000; i++)
        {
            g_Mock.rngSeed = 100 + i;
            g_Mock.playerState[0].positionX = static_cast<float>(i);
            g_Mock.playerState[1].positionY = static_cast<float>(-i);
            Replay::OnFrame();
        }
        Replay::OnEmulationStop();
        Replay::FlushPendingWrites();

        // File must already be complete and valid on disk right after FlushPendingWrites()!
        CHECK(g_WroteCount == 1);
        VerifyValidRmgr(tmpDir / "large-1.rmgr", 14999, 0);
        std::cout << "[Test 1] Large match OnEmulationStop + FlushPendingWrites: PASS" << std::endl;
    }

    // 3. Multiple concurrent writes finalized back-to-back, then one FlushPendingWrites().
    {
        g_WroteCount = 0;
        Replay::SetEnabledOverride(true);
        Replay::SetOutputPathOverride((tmpDir / "multi.rmgr").string());
        Replay::OnEmulationStart();
        ResetMock();

        for (int m = 0; m < 5; m++)
        {
            g_Mock.screen = 0x10;
            Replay::OnFrame();
            g_Mock.screen = ReplayMemory::kVsBattleScreenId;
            g_Mock.matchInfo.gameStatus = 0;
            for (int i = 0; i < 5; i++) Replay::OnFrame();
            g_Mock.matchInfo.gameStatus = 1;
            for (int i = 0; i < 4000; i++)
            {
                g_Mock.rngSeed = m * 10000 + i;
                g_Mock.playerState[0].positionX = static_cast<float>(i);
                Replay::OnFrame();
            }
            g_Mock.matchInfo.gameStatus = 5;
            Replay::OnFrame();
        }
        Replay::OnEmulationStop();
        Replay::FlushPendingWrites();

        CHECK(g_WroteCount == 5);
        for (int m = 1; m <= 5; m++)
        {
            VerifyValidRmgr(tmpDir / ("multi-" + std::to_string(m) + ".rmgr"), 3999, 1);
        }
        std::cout << "[Test 2] Five concurrent matches + FlushPendingWrites: PASS" << std::endl;
    }

    // 4. Error path: OpenNewFile() succeeds on a normal file path, then the
    // destination is replaced with a directory before FinalizeFile() spawns
    // CompressAndWriteFile(). The worker thread must hit the "for writing"
    // early-return path, decrement active count via ActiveWriteGuard, and
    // let FlushPendingWrites() return without hanging.
    {
        g_WroteCount = 0;
        g_FailedForWritingCount = 0;

        Replay::SetEnabledOverride(true);
        Replay::SetOutputPathOverride((tmpDir / "unwritable.rmgr").string());
        Replay::OnEmulationStart();
        ResetMock();
        g_Mock.screen = ReplayMemory::kVsBattleScreenId;
        g_Mock.matchInfo.gameStatus = 1;
        Replay::OnFrame();

        // OpenNewFile() has now succeeded and created the 0-byte placeholder.
        const auto targetPath = tmpDir / "unwritable-1.rmgr";
        CHECK(std::filesystem::is_regular_file(targetPath));
        std::filesystem::remove(targetPath);
        std::filesystem::create_directories(targetPath);

        Replay::OnEmulationStop();
        CHECK(Replay::FlushPendingWrites(std::chrono::seconds(10)));

        CHECK(g_WroteCount == 0);
        CHECK(g_FailedForWritingCount == 1);
        std::cout << "[Test 3] Failed write early-return RAII guard (no hang): PASS" << std::endl;
    }

    std::filesystem::remove_all(tmpDir, ec);
    std::cout << "ALL REPLAY FLUSH UNIT TESTS PASSED!" << std::endl;
    return 0;
}
