/*
 * Standalone unit test for Replay.cpp rollback checkpointing, non-mutating
 * countdown renumbering across GO, PauseFrame rollback, speculative match-end
 * unwind, missing-checkpoint invalidation (including B4 and Salty Runback
 * recovery), and byte-identity between OnFrame() and OnRollbackFrame().
 *
 * Compiles directly against Source/RMG-Core/Replay.cpp with in-process
 * ReplayMemory and Core* stubs (zero emulator processes required):
 *
 *   g++ -std=c++20 -O2 -Wall -Wextra -DRMGK_GAME_STATS \
 *     -ISource/RMG-Core \
 *     -ISource/3rdParty/mupen64plus-core/src/api \
 *     Tools/rmgr-rollback-test/test_replay_rollback.cpp \
 *     Source/RMG-Core/Replay.cpp \
 *     -lz -lpthread -o /tmp/test_replay_rollback && /tmp/test_replay_rollback
 *
 * Also safe to compile with -DNDEBUG: all checks use CHECK() rather than assert().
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

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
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

// ---------------------------------------------------------------------------
// Minimal Core* / m64p::* / ReplayMemory::* stubs for driving Replay.cpp
// ---------------------------------------------------------------------------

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
struct MockFrameState
{
    uint8_t screen = 0x10; // CSS by default; 0x16 = VS battle
    int32_t rngSeed = 1000;
    bool    saltyRunback = false;
    ReplayMemory::MatchInfo matchInfo{};
    ReplayMemory::PortMatchInfo portInfo[4]{};
    ReplayMemory::PortPlayerState playerState[4]{};
    ReplayMemory::ControllerInput rawInput[4]{};
    uint8_t pausingPort = 0;
    CoreNetplaySaveData runningSaveData{};
    int coreSaveSource = 2;
};

MockFrameState g_Mock;

std::vector<uint8_t> MakeExpectedEeprom(void)
{
    std::vector<uint8_t> out(512);
    for (size_t i = 0; i < out.size(); i++)
    {
        out[i] = static_cast<uint8_t>((i * 7 + 1) & 0xFF);
    }
    return out;
}

std::vector<uint8_t> MakeExpectedSram(void)
{
    std::vector<uint8_t> out(32768);
    for (size_t i = 0; i < out.size(); i++)
    {
        out[i] = static_cast<uint8_t>((i * 11 + 3) & 0xFF);
    }
    return out;
}

std::vector<uint8_t> Swizzle32(const std::vector<uint8_t>& cartBytes)
{
    CHECK((cartBytes.size() % 4) == 0);
    std::vector<uint8_t> coreBytes(cartBytes.size(), 0);
    for (size_t i = 0; i < cartBytes.size(); i++)
    {
        coreBytes[i ^ 3u] = cartBytes[i];
    }
    return coreBytes;
}

std::mutex              g_LogMutex;
std::condition_variable g_LogCv;
std::vector<std::string> g_Warnings;
std::vector<std::string> g_WrittenFiles;

void ResetMockForMatch(void)
{
    g_Mock = MockFrameState{};
    g_Mock.screen = ReplayMemory::kVsBattleScreenId;
    g_Mock.rngSeed = 12345;
    g_Mock.matchInfo.valid = true;
    g_Mock.matchInfo.matchInfoPtr = 0x80100000;
    g_Mock.matchInfo.stageId = 0x06;
    g_Mock.matchInfo.gameType = 2;
    g_Mock.matchInfo.stockCountSetting = 3;
    g_Mock.matchInfo.timeLimitMinutes = 100;
    g_Mock.matchInfo.damageRatio = 100;
    g_Mock.matchInfo.gameStatus = 0;
    g_Mock.matchInfo.rngSeed = g_Mock.rngSeed;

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

    // Realistic non-empty cartridge saves (512B EEPROM + 32KB SRAM in core ^3 order,
    // empty FlashRAM) so rollback checkpointing/truncation exercises SaveData too.
    g_Mock.runningSaveData.Kinds[0] = MakeExpectedEeprom();
    g_Mock.runningSaveData.Kinds[1] = Swizzle32(MakeExpectedSram());
    g_Mock.runningSaveData.Kinds[2].clear();
    g_Mock.coreSaveSource = 2;
}

void ClearLogs(void)
{
    std::lock_guard<std::mutex> lock(g_LogMutex);
    g_Warnings.clear();
    g_WrittenFiles.clear();
}

bool WaitForWrittenCount(size_t expected, int timeoutMs = 3000)
{
    std::unique_lock<std::mutex> lock(g_LogMutex);
    return g_LogCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
        [expected]() { return g_WrittenFiles.size() >= expected; });
}

size_t GetWrittenCount(void)
{
    std::lock_guard<std::mutex> lock(g_LogMutex);
    return g_WrittenFiles.size();
}

bool HasWarningContaining(const std::string& needle)
{
    std::lock_guard<std::mutex> lock(g_LogMutex);
    for (const std::string& w : g_Warnings)
    {
        if (w.find(needle) != std::string::npos)
        {
            return true;
        }
    }
    return false;
}

size_t CountFilesInDir(const std::filesystem::path& dir)
{
    size_t n = 0;
    if (!std::filesystem::exists(dir))
    {
        return 0;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir))
    {
        if (entry.is_regular_file())
        {
            n++;
        }
    }
    return n;
}

std::vector<uint8_t> ReadAllBytes(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::binary);
    CHECK(f.is_open());
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
} // namespace

// Core* stubs
void CoreAddCallbackMessage(CoreDebugMessageType type, std::string message)
{
    std::lock_guard<std::mutex> lock(g_LogMutex);
    if (type == CoreDebugMessageType::Warning)
    {
        g_Warnings.push_back(message);
    }
    const std::string prefix = "Replay: wrote ";
    if (message.rfind(prefix, 0) == 0)
    {
        size_t paren = message.find(" (", prefix.size());
        std::string path = (paren != std::string::npos)
            ? message.substr(prefix.size(), paren - prefix.size())
            : message.substr(prefix.size());
        g_WrittenFiles.push_back(path);
        g_LogCv.notify_all();
    }
}

bool CoreSettingsGetBoolValue(SettingsID settingId)
{
    return settingId == SettingsID::GameStats_ReplayEnabled;
}

int CoreSettingsGetIntValue(SettingsID)
{
    return 0;
}

std::filesystem::path CoreFindCollisionFreePath(std::filesystem::path desiredPath)
{
    return desiredPath;
}

bool CoreGetCurrentRomSettings(CoreRomSettings& settings)
{
    settings = CoreRomSettings{};
    settings.GoodName = "Nintendo All-Star! Dairantou Smash Brothers (J) [!]";
    settings.CountPerOp = 1;
    settings.SiDMADuration = -1;
    settings.SaveType = 2;
    return true;
}

bool CoreGetAppliedCheatCodes(std::vector<CoreAppliedCheatCode>& codes)
{
    codes.clear();
    return true;
}

std::string CoreGetVersion(void)
{
    return "test";
}

bool CoreGetRunningSaveData(CoreNetplaySaveData& data, uint32_t& generation)
{
    data = g_Mock.runningSaveData;
    generation = 1;
    return true;
}

int CoreGetRunningSaveSource(void)
{
    return g_Mock.coreSaveSource;
}

// ReplayMemory stubs
namespace ReplayMemory
{
void SetRomVariant(RomVariant) {}
bool IsInVsMatchScreen(void) { return g_Mock.screen == kVsBattleScreenId; }
uint8_t ReadCurrentScreen(void) { return g_Mock.screen; }
int32_t ReadRngSeed(void) { return g_Mock.rngSeed; }
bool IsSaltyRunbackActive(void) { return g_Mock.saltyRunback; }
MatchInfo ReadMatchInfo(void)
{
    g_Mock.matchInfo.rngSeed = g_Mock.rngSeed;
    return g_Mock.matchInfo;
}
PortMatchInfo ReadPortMatchInfo(uint32_t, int port) { return g_Mock.portInfo[port]; }
PortPlayerState ReadPortPlayerState(uint32_t, int port) { return g_Mock.playerState[port]; }
ControllerInput ReadControllerDevice(int port) { return g_Mock.rawInput[port]; }
uint8_t ReadPausingPort(void) { return g_Mock.pausingPort; }
std::vector<ItemObject> ReadItemObjects(void) { return {}; }
StageHazards ReadStageHazards(uint8_t) { return StageHazards{false, false}; }
RemixSettings ReadRemixSettings(void) { return RemixSettings{}; }
uint32_t ReadGlobalFrameCounter(void) { return 0; }
uint32_t ReadExtendedItemToggles(void) { return 0; }
std::vector<uint32_t> ReadRemixTogglesList(void) { return {}; }
std::array<uint32_t, kRemixCssPanelElementCount> ReadRemixCssPanelSettings(void) { return {}; }
std::array<uint32_t, kRemixModeGlobalCount> ReadRemixModeGlobals(void) { return {}; }
} // namespace ReplayMemory

// ---------------------------------------------------------------------------
// Minimal v6 .rmgr parser for verifying disk output
// ---------------------------------------------------------------------------

namespace
{
struct ParsedInput
{
    int32_t  frame;
    uint8_t  port;
    uint16_t buttons;
    int8_t   stickX;
    int8_t   stickY;
};

struct ParsedPause
{
    int32_t  frame;
    uint32_t pauseIndex;
    uint8_t  port;
    uint16_t buttons;
    int8_t   stickX;
    int8_t   stickY;
    uint8_t  pausingPort;
};

struct ParsedRng
{
    int32_t frame;
    int32_t seed;
};

struct ParsedSaveChunk
{
    int32_t frame;
    uint8_t kind;
    uint8_t reserved[3];
    uint32_t totalSize;
    uint32_t offset;
    uint8_t data[256];
};

struct ParsedRmgr
{
    uint8_t  version = 0;
    uint16_t familyVersion = 0;
    std::map<uint8_t, uint16_t> eventSizes;
    std::vector<ParsedInput> inputs;
    std::vector<int32_t> stateFrames;
    std::vector<ParsedRng> rngSeeds;
    std::vector<ParsedPause> pauses;
    uint8_t saveSource = 255;
    std::vector<ParsedSaveChunk> saveChunks;
    int32_t finalFrame = -999;
    uint8_t endReason = 255;
};

template <typename T>
T ReadLE(const uint8_t* p)
{
    T v{};
    std::memcpy(&v, p, sizeof(T));
    return v;
}

ParsedRmgr ParseRmgr(const std::filesystem::path& path)
{
    const std::vector<uint8_t> raw = ReadAllBytes(path);
    CHECK(raw.size() >= 136);
    CHECK(std::memcmp(raw.data(), "RMGR", 4) == 0);

    ParsedRmgr out{};
    out.version = raw[4];
    out.familyVersion = ReadLE<uint16_t>(raw.data() + 0x05);
    const uint32_t ulen = ReadLE<uint32_t>(raw.data() + 0x80);
    const uint32_t clen = ReadLE<uint32_t>(raw.data() + 0x84);
    CHECK(raw.size() == 136u + clen);

    std::vector<uint8_t> ev(ulen);
    uLongf destLen = ulen;
    const int zrc = uncompress(ev.data(), &destLen, raw.data() + 136, clen);
    CHECK(zrc == Z_OK && destLen == ulen);

    size_t pos = 0;
    CHECK(ev[pos++] == 0x01); // EventPayloads
    const uint8_t count = ev[pos++];
    for (uint8_t i = 0; i < count; i++)
    {
        const uint8_t code = ev[pos++];
        const uint16_t sz = ReadLE<uint16_t>(ev.data() + pos);
        pos += 2;
        out.eventSizes[code] = sz;
    }

    while (pos < ev.size())
    {
        const uint8_t code = ev[pos++];
        CHECK(out.eventSizes.count(code) == 1);
        const uint16_t sz = out.eventSizes[code];
        CHECK(pos + sz <= ev.size());
        const uint8_t* p = ev.data() + pos;
        if (code == 0x03) // InputFrame
        {
            ParsedInput in{};
            in.frame = ReadLE<int32_t>(p + 0);
            in.port = p[4];
            in.buttons = ReadLE<uint16_t>(p + 5);
            in.stickX = static_cast<int8_t>(p[7]);
            in.stickY = static_cast<int8_t>(p[8]);
            out.inputs.push_back(in);
        }
        else if (code == 0x04) // StateFrame
        {
            out.stateFrames.push_back(ReadLE<int32_t>(p + 0));
        }
        else if (code == 0x05) // MatchEnd
        {
            out.finalFrame = ReadLE<int32_t>(p + 0);
            out.endReason = p[4];
        }
        else if (code == 0x0A) // SessionSettings
        {
            CHECK(sz == 16);
            out.saveSource = p[0x0F];
        }
        else if (code == 0x0C) // RngSeed
        {
            out.rngSeeds.push_back(ParsedRng{ReadLE<int32_t>(p + 0), ReadLE<int32_t>(p + 4)});
        }
        else if (code == 0x0D) // PauseFrame
        {
            ParsedPause pf{};
            pf.frame = ReadLE<int32_t>(p + 0);
            pf.pauseIndex = ReadLE<uint32_t>(p + 4);
            pf.port = p[8];
            pf.buttons = ReadLE<uint16_t>(p + 9);
            pf.stickX = static_cast<int8_t>(p[11]);
            pf.stickY = static_cast<int8_t>(p[12]);
            pf.pausingPort = p[13];
            out.pauses.push_back(pf);
        }
        else if (code == 0x0E) // SaveData
        {
            CHECK(sz == 272);
            ParsedSaveChunk c{};
            c.frame = ReadLE<int32_t>(p + 0x00);
            c.kind = p[0x04];
            std::memcpy(c.reserved, p + 0x05, 3);
            c.totalSize = ReadLE<uint32_t>(p + 0x08);
            c.offset = ReadLE<uint32_t>(p + 0x0C);
            std::memcpy(c.data, p + 0x10, 256);
            out.saveChunks.push_back(c);
        }
        pos += sz;
    }
    return out;
}

void VerifyExpectedMatchSaveData(const ParsedRmgr& rm)
{
    CHECK(rm.eventSizes.at(0x0E) == 272);
    CHECK(rm.saveSource == 2);
    const std::vector<uint8_t> expectedEeprom = MakeExpectedEeprom();
    const std::vector<uint8_t> expectedSram = MakeExpectedSram();
    // 2 chunks (512B EEPROM) + 128 chunks (32KB SRAM) + 1 empty FlashRAM chunk = 131
    CHECK(rm.saveChunks.size() == (expectedEeprom.size() / 256u) + (expectedSram.size() / 256u) + 1u);

    std::map<uint8_t, std::vector<uint8_t>> reconstructed;
    std::map<uint8_t, uint32_t> chunkCount;
    for (const auto& c : rm.saveChunks)
    {
        CHECK(c.frame == 0);
        CHECK(c.reserved[0] == 0 && c.reserved[1] == 0 && c.reserved[2] == 0);
        const uint32_t idx = chunkCount[c.kind];
        CHECK(c.offset == idx * 256u);
        if (idx == 0)
        {
            reconstructed[c.kind].resize(c.totalSize);
        }
        if (c.totalSize == 0)
        {
            CHECK(idx == 0);
            for (size_t i = 0; i < 256; i++) CHECK(c.data[i] == 0);
        }
        else
        {
            const size_t remaining = c.totalSize - c.offset;
            const size_t copyLen = remaining < 256 ? remaining : 256;
            std::memcpy(reconstructed[c.kind].data() + c.offset, c.data, copyLen);
            for (size_t i = copyLen; i < 256; i++) CHECK(c.data[i] == 0);
        }
        chunkCount[c.kind] = idx + 1;
    }
    CHECK(reconstructed.size() == 3);
    CHECK(reconstructed.at(0) == expectedEeprom);
    CHECK(reconstructed.at(1) == expectedSram);
    CHECK(reconstructed.at(2).empty());
}

void StepCountdown(int gekkoFrame, uint16_t p0RawBtn, int32_t seed)
{
    g_Mock.screen = ReplayMemory::kVsBattleScreenId;
    g_Mock.matchInfo.gameStatus = 0;
    g_Mock.matchInfo.matchWasReset = false;
    g_Mock.rngSeed = seed;
    g_Mock.rawInput[0] = ReplayMemory::ControllerInput{p0RawBtn, 0, 0};
    g_Mock.rawInput[1] = ReplayMemory::ControllerInput{0, 0, 0};
    g_Mock.playerState[0].processedButtons = 0;
    Replay::OnRollbackFrame(gekkoFrame);
}

void StepOngoing(int gekkoFrame, uint16_t p0RawBtn, uint16_t p0ProcBtn, int32_t seed)
{
    g_Mock.screen = ReplayMemory::kVsBattleScreenId;
    g_Mock.matchInfo.gameStatus = 1;
    g_Mock.matchInfo.matchWasReset = false;
    g_Mock.rngSeed = seed;
    g_Mock.rawInput[0] = ReplayMemory::ControllerInput{p0RawBtn, 10, -10};
    g_Mock.rawInput[1] = ReplayMemory::ControllerInput{0, 0, 0};
    g_Mock.playerState[0].processedButtons = p0ProcBtn;
    g_Mock.playerState[1].processedButtons = 0;
    Replay::OnRollbackFrame(gekkoFrame);
}

void StepPause(int gekkoFrame, uint8_t status, uint8_t pausingPort, uint16_t p0Btn, uint16_t p1Btn)
{
    g_Mock.screen = ReplayMemory::kVsBattleScreenId;
    g_Mock.matchInfo.gameStatus = status; // 2 or 3
    g_Mock.matchInfo.matchWasReset = false;
    g_Mock.pausingPort = pausingPort;
    g_Mock.rawInput[0] = ReplayMemory::ControllerInput{p0Btn, 0, 0};
    g_Mock.rawInput[1] = ReplayMemory::ControllerInput{p1Btn, 0, 0};
    g_Mock.rawInput[2] = ReplayMemory::ControllerInput{0, 0, 0};
    g_Mock.rawInput[3] = ReplayMemory::ControllerInput{0, 0, 0};
    Replay::OnRollbackFrame(gekkoFrame);
}

void StepEnd(int gekkoFrame, uint8_t status, bool isReset)
{
    g_Mock.screen = ReplayMemory::kVsBattleScreenId;
    g_Mock.matchInfo.gameStatus = status; // 5 or 7
    g_Mock.matchInfo.matchWasReset = isReset;
    Replay::OnRollbackFrame(gekkoFrame);
}

// ---------------------------------------------------------------------------
// Test 1: Rollback across the GO boundary (twice) -> countdown stays -N..-1
// ---------------------------------------------------------------------------
void TestRollbackAcrossGo(const std::filesystem::path& tmpDir)
{
    std::cout << "[Test 1] Rollback across GO boundary (double rollback)..." << std::endl;
    ClearLogs();
    const auto outBase = tmpDir / "go_test.rmgr";
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride(outBase.string());
    Replay::OnEmulationStart();

    ResetMockForMatch();
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(9);

    // Speculative run #1: 5 countdown frames (10..14) then GO + 2 ongoing frames (15..17)
    for (int f = 10; f <= 14; f++) StepCountdown(f, 0x0001, 1000 + f);
    for (int f = 15; f <= 17; f++) StepOngoing(f, 0x1000, 0x8000, 2000 + f);

    // Mutate runningSaveData mid-match before rolling back across GO; rollback truncation
    // must preserve the match-start SaveData snapshot untouched without re-emitting it.
    std::fill(g_Mock.runningSaveData.Kinds[0].begin(), g_Mock.runningSaveData.Kinds[0].end(), 0xAA);

    // Rollback #1 across GO back to mid-countdown frame 12 (3 countdown frames kept: 10, 11, 12)
    Replay::OnRollbackLoad(12);

    // Speculative run #2: 4 more countdown frames (13..16 => N=7 total), then GO at 17 + 2 ongoing (17..19)
    for (int f = 13; f <= 16; f++) StepCountdown(f, 0x0002, 3000 + f);
    for (int f = 17; f <= 19; f++) StepOngoing(f, 0x2000, 0x4000, 4000 + f);

    // Rollback #2 across GO again back to countdown frame 15 (6 countdown frames kept: 10..15)
    Replay::OnRollbackLoad(15);

    // Confirmed run: 1 more countdown frame (16 => N=7 total), then GO at 17..21 (5 ongoing frames: 0..4)
    StepCountdown(16, 0x0004, 5016);
    for (int f = 17; f <= 21; f++)
    {
        const uint16_t rawBtn = (f == 17) ? 0x2000 : 0x0000;
        const uint16_t procBtn = static_cast<uint16_t>(0x0100 + (f - 17));
        StepOngoing(f, rawBtn, procBtn, 6000 + f);
    }
    StepEnd(22, 5, false);
    CHECK(GetWrittenCount() == 0); // held until confirmed
    Replay::OnRollbackConfirmed(22);
    CHECK(WaitForWrittenCount(1));
    Replay::OnEmulationStop();

    const ParsedRmgr rm = ParseRmgr(tmpDir / "go_test-1.rmgr");
    CHECK(rm.version == 6 && rm.familyVersion == 5);
    CHECK(rm.eventSizes.at(0x0D) == 14);
    CHECK(rm.eventSizes.at(0x0F) == 268);
    VerifyExpectedMatchSaveData(rm);
    CHECK(rm.finalFrame == 4 && rm.endReason == 1);
    CHECK(rm.pauses.empty());

    std::vector<ParsedInput> p0;
    for (const auto& in : rm.inputs)
    {
        if (in.port == 0) p0.push_back(in);
    }
    CHECK(p0.size() == 12);
    for (int i = 0; i < 12; i++)
    {
        CHECK(p0[i].frame == i - 7);
    }
    CHECK(p0[0].buttons == 0x0001 && p0[2].buttons == 0x0001);
    CHECK(p0[3].buttons == 0x0002 && p0[5].buttons == 0x0002);
    CHECK(p0[6].buttons == 0x0004);
    CHECK(p0[7].frame == 0 && p0[7].buttons == 0x2000);
    for (int k = 1; k <= 4; k++)
    {
        CHECK(p0[7 + k].frame == k && p0[7 + k].buttons == static_cast<uint16_t>(0x0100 + k));
    }
    CHECK(!rm.rngSeeds.empty() && rm.rngSeeds.front().frame == -7);
    std::cout << "  PASS (countdown -7..-1, ongoing 0..4, zero double-renumbering)" << std::endl;
}

// ---------------------------------------------------------------------------
// Test 2: Rollback across mid-match pauses (2a: pause vanishes; 2b: pause moves)
// ---------------------------------------------------------------------------
void TestRollbackAcrossPause(const std::filesystem::path& tmpDir)
{
    std::cout << "[Test 2a] Rollback across pause -> re-advance without pause..." << std::endl;
    ClearLogs();
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride((tmpDir / "pause_vanish.rmgr").string());
    Replay::OnEmulationStart();

    ResetMockForMatch();
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(0);

    for (int f = 1; f <= 3; f++) StepCountdown(f, 0, 100 + f);
    for (int f = 4; f <= 7; f++) StepOngoing(f, 0, static_cast<uint16_t>(f), 200 + f);

    StepPause(8, 2, 0, 0x1000, 0);
    StepPause(9, 2, 0, 0x0000, 0);
    StepPause(10, 2, 0, 0x0000, 0);
    StepPause(11, 3, 0, 0x1000, 0);
    StepPause(12, 3, 0, 0x0000, 0);
    StepOngoing(13, 0, 0x00AA, 313);
    StepOngoing(14, 0, 0x00BB, 314);

    Replay::OnRollbackLoad(6);
    for (int f = 7; f <= 10; f++) StepOngoing(f, 0, static_cast<uint16_t>(0x5000 + f), 500 + f);
    StepEnd(11, 5, false);
    Replay::OnRollbackConfirmed(11);
    CHECK(WaitForWrittenCount(1));
    Replay::OnEmulationStop();

    const ParsedRmgr rmA = ParseRmgr(tmpDir / "pause_vanish-1.rmgr");
    CHECK(rmA.eventSizes.at(0x0D) == 14);
    VerifyExpectedMatchSaveData(rmA);
    CHECK(rmA.pauses.empty());
    CHECK(rmA.finalFrame == 6 && rmA.endReason == 1);
    std::vector<int32_t> p0Frames;
    for (const auto& in : rmA.inputs)
    {
        if (in.port == 0) p0Frames.push_back(in.frame);
    }
    CHECK(p0Frames.size() == 10);
    for (int i = 0; i < 10; i++) CHECK(p0Frames[i] == i - 3);
    std::cout << "  PASS (0 PauseFrames after rollback, 10 contiguous frames -3..6)" << std::endl;

    std::cout << "[Test 2b] Rollback across pause -> re-advance with pause on different frame & pause-reset..." << std::endl;
    ClearLogs();
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride((tmpDir / "pause_moved.rmgr").string());
    Replay::OnEmulationStart();

    ResetMockForMatch();
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(0);

    StepCountdown(1, 0, 10);
    StepCountdown(2, 0, 11);
    for (int f = 3; f <= 5; f++) StepOngoing(f, 0, static_cast<uint16_t>(f), 20 + f);

    for (int f = 6; f <= 9; f++) StepPause(f, 2, 1, 0, (f == 6) ? 0x1000 : 0);
    StepPause(10, 3, 1, 0, 0x1000);
    StepOngoing(11, 0, 0x00CC, 99);

    Replay::OnRollbackLoad(4);
    StepOngoing(5, 0, 0x0022, 205);
    StepOngoing(6, 0, 0x0033, 206);
    StepPause(7, 2, 0, 0x1000, 0);
    StepPause(8, 2, 0, 0x0000, 0);
    StepPause(9, 3, 0, 0x1000, 0);
    StepPause(10, 3, 0, 0x0000, 0);
    StepPause(11, 3, 0, 0x0000, 0);
    StepOngoing(12, 0, 0x0044, 212);
    StepOngoing(13, 0, 0x0055, 213);
    StepEnd(14, 7, true);
    Replay::OnRollbackConfirmed(14);
    CHECK(WaitForWrittenCount(1));
    Replay::OnEmulationStop();

    const ParsedRmgr rmB = ParseRmgr(tmpDir / "pause_moved-1.rmgr");
    VerifyExpectedMatchSaveData(rmB);
    CHECK(rmB.finalFrame == 5 && rmB.endReason == 0);
    CHECK(rmB.pauses.size() == 5u * 4u);
    for (size_t i = 0; i < rmB.pauses.size(); i++)
    {
        const auto& pf = rmB.pauses[i];
        CHECK(pf.frame == 3);
        CHECK(pf.pauseIndex == static_cast<uint32_t>(i / 4));
        CHECK(pf.port == static_cast<uint8_t>(i % 4));
        CHECK(pf.pausingPort == 0);
        const uint16_t expBtn = (pf.port == 0 && (pf.pauseIndex == 0 || pf.pauseIndex == 2)) ? 0x1000 : 0x0000;
        CHECK(pf.buttons == expBtn);
    }
    std::cout << "  PASS (20 PauseFrame events at frame 3, pauseIndex 0..4, endReason=0 reset)" << std::endl;
}

// ---------------------------------------------------------------------------
// Test 3: Rollback across speculative match end -> PendingFinalizedMatch unwind
// ---------------------------------------------------------------------------
void TestRollbackAcrossMatchEnd(const std::filesystem::path& tmpDir)
{
    std::cout << "[Test 3] Rollback across speculative match end..." << std::endl;
    ClearLogs();
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride((tmpDir / "end_unwind.rmgr").string());
    Replay::OnEmulationStart();

    ResetMockForMatch();
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(0);

    for (int f = 1; f <= 4; f++) StepCountdown(f, 0, 10 + f);
    for (int f = 5; f <= 7; f++) StepOngoing(f, 0, static_cast<uint16_t>(f), 20 + f);
    StepEnd(8, 5, false);
    CHECK(GetWrittenCount() == 0);

    Replay::OnRollbackLoad(7);
    StepOngoing(8, 0, 0x0088, 308);
    StepOngoing(9, 0, 0x0099, 309);
    StepEnd(10, 5, false);
    Replay::OnRollbackConfirmed(10);
    CHECK(WaitForWrittenCount(1));
    Replay::OnEmulationStop();

    const ParsedRmgr rm = ParseRmgr(tmpDir / "end_unwind-1.rmgr");
    VerifyExpectedMatchSaveData(rm);
    CHECK(rm.finalFrame == 4 && rm.endReason == 1);
    std::vector<int32_t> p0Frames;
    for (const auto& in : rm.inputs)
    {
        if (in.port == 0) p0Frames.push_back(in.frame);
    }
    CHECK(p0Frames.size() == 9);
    for (int i = 0; i < 9; i++) CHECK(p0Frames[i] == i - 4);
    std::cout << "  PASS (PendingFinalizedMatch unwound cleanly, countdown -4..-1, ongoing 0..4)" << std::endl;
}

// ---------------------------------------------------------------------------
// Test 4: Missing-checkpoint safety (4a..4e, including B4 & Salty Runback)
// ---------------------------------------------------------------------------
void TestCheckpointMiss(const std::filesystem::path& tmpDir)
{
    std::cout << "[Test 4a/b/c/d/e] Missing-checkpoint invalidation, B4 & Salty Runback recovery..." << std::endl;

    // 4a: active recording + missing checkpoint -> discards active match, ignores tail
    {
        const auto dir = tmpDir / "t4a";
        std::filesystem::create_directories(dir);
        ClearLogs();
        Replay::SetEnabledOverride(true);
        Replay::SetOutputPathOverride((dir / "cp_miss.rmgr").string());
        Replay::OnEmulationStart();

        ResetMockForMatch();
        g_Mock.screen = 0x10;
        Replay::OnRollbackFrame(100);
        StepCountdown(101, 0, 1);
        StepOngoing(102, 0, 1, 2);
        StepOngoing(103, 0, 2, 3);

        Replay::OnRollbackLoad(50); // missing checkpoint
        CHECK(HasWarningContaining("no checkpoint"));
        StepOngoing(51, 0, 9, 9);
        StepOngoing(52, 0, 10, 10);
        StepEnd(53, 5, false);
        Replay::OnRollbackConfirmed(53);
        Replay::OnEmulationStop();
        CHECK(GetWrittenCount() == 0);
        CHECK(CountFilesInDir(dir) == 0);
    }

    // 4b: speculative finalized match + missing checkpoint + continued mid-match frames -> ZERO files
    {
        const auto dir = tmpDir / "t4b";
        std::filesystem::create_directories(dir);
        ClearLogs();
        Replay::SetEnabledOverride(true);
        Replay::SetOutputPathOverride((dir / "cp_miss_fin.rmgr").string());
        Replay::OnEmulationStart();

        ResetMockForMatch();
        g_Mock.screen = 0x10;
        Replay::OnRollbackFrame(200);
        StepCountdown(201, 0, 1);
        StepOngoing(202, 0, 1, 2);
        StepEnd(203, 5, false); // speculative PendingFinalizedMatch at 203, state is WaitingForMatch

        Replay::OnRollbackLoad(150); // missing checkpoint before 203
        CHECK(HasWarningContaining("no checkpoint"));
        // Simulate re-sim continuing mid-match (status 1) and ending again: must NOT open a truncated tail replay
        StepOngoing(151, 0, 3, 4);
        StepOngoing(152, 0, 4, 5);
        StepEnd(153, 5, false);
        Replay::OnRollbackConfirmed(153);
        Replay::OnRollbackSessionReset();
        Replay::OnEmulationStop();
        CHECK(GetWrittenCount() == 0);
        CHECK(CountFilesInDir(dir) == 0);
    }

    // 4c: recovery after checkpoint miss — subsequent new match writes exact expected filename
    {
        const auto dir = tmpDir / "t4c";
        std::filesystem::create_directories(dir);
        ClearLogs();
        Replay::SetEnabledOverride(true);
        Replay::SetOutputPathOverride((dir / "cp_recover.rmgr").string());
        Replay::OnEmulationStart();

        ResetMockForMatch();
        g_Mock.screen = 0x10;
        Replay::OnRollbackFrame(300);
        StepCountdown(301, 0, 1);
        StepOngoing(302, 0, 1, 2);
        Replay::OnRollbackLoad(10); // miss -> discards match 1 (-1), enters WaitingForNextMatch
        CHECK(HasWarningContaining("no checkpoint"));

        // Leave VS match screen and enter a brand-new match (match 2 -> exact filename cp_recover-2.rmgr)
        g_Mock.screen = 0x10;
        Replay::OnRollbackFrame(310);
        StepCountdown(311, 0, 50);
        StepCountdown(312, 0, 51);
        StepOngoing(313, 0, 0x0077, 52);
        StepOngoing(314, 0, 0x0078, 53);
        StepEnd(315, 5, false);
        Replay::OnRollbackConfirmed(315);
        CHECK(WaitForWrittenCount(1));
        Replay::OnEmulationStop();

        CHECK(CountFilesInDir(dir) == 1);
        const auto exactPath = dir / "cp_recover-2.rmgr";
        CHECK(std::filesystem::exists(exactPath));
        const ParsedRmgr rm = ParseRmgr(exactPath);
        VerifyExpectedMatchSaveData(rm);
        CHECK(rm.finalFrame == 1 && rm.endReason == 1);
        std::vector<int32_t> p0Frames;
        for (const auto& in : rm.inputs)
        {
            if (in.port == 0) p0Frames.push_back(in.frame);
        }
        CHECK(p0Frames.size() == 4); // -2, -1, 0, 1
        for (int i = 0; i < 4; i++) CHECK(p0Frames[i] == i - 2);
    }

    // 4d (B4): checkpoints pruned by OnRollbackConfirmed(16), speculative End5 at 17,
    // CSS at 18, then OnRollbackLoad(15) misses -> re-sim resumes at status 1 -> ZERO files
    {
        const auto dir = tmpDir / "t4d_b4";
        std::filesystem::create_directories(dir);
        ClearLogs();
        Replay::SetEnabledOverride(true);
        Replay::SetOutputPathOverride((dir / "b4.rmgr").string());
        Replay::OnEmulationStart();

        ResetMockForMatch();
        g_Mock.screen = 0x10;
        Replay::OnRollbackFrame(10);
        StepCountdown(11, 0, 1);
        StepCountdown(12, 0, 2);
        StepOngoing(13, 0, 1, 3);
        StepOngoing(14, 0, 2, 4);
        StepOngoing(15, 0, 3, 5);
        StepOngoing(16, 0, 4, 6);
        Replay::OnRollbackConfirmed(16); // prunes checkpoints < 16 (keeps 16)
        StepEnd(17, 5, false);           // speculative end at 17 -> s_PendingFinalized, state WaitingForMatch
        g_Mock.screen = 0x10;
        Replay::OnRollbackFrame(18);     // CSS at 18

        Replay::OnRollbackLoad(15);      // MISS: 15 was pruned, pending match at 17 > 15 discarded
        CHECK(HasWarningContaining("no checkpoint"));
        // Emulator resumes mid-match (status 1) at 16, 17, then ends at 18:
        StepOngoing(16, 0, 5, 7);
        StepOngoing(17, 0, 6, 8);
        StepEnd(18, 5, false);
        Replay::OnRollbackConfirmed(18);
        Replay::OnEmulationStop();
        CHECK(GetWrittenCount() == 0);
        CHECK(CountFilesInDir(dir) == 0);
    }

    // 4e (L1): Salty Runback after a checkpoint miss (skips status 5 and stays on VS screen)
    // recovers and records the new runback match cleanly without reopening mid-match on status 1.
    {
        const auto dir = tmpDir / "t4e_runback";
        std::filesystem::create_directories(dir);
        ClearLogs();
        Replay::SetEnabledOverride(true);
        Replay::SetOutputPathOverride((dir / "rb.rmgr").string());
        Replay::OnEmulationStart();

        ResetMockForMatch();
        g_Mock.screen = 0x10;
        Replay::OnRollbackFrame(400);
        StepCountdown(401, 0, 1);
        StepOngoing(402, 0, 1, 2);
        Replay::OnRollbackLoad(350); // miss mid-match -> WaitingForNextMatch
        CHECK(HasWarningContaining("no checkpoint"));

        // Ongoing frames of the discarded match must NOT open a file
        StepOngoing(351, 0, 2, 3);
        StepOngoing(352, 0, 3, 4);

        // Salty Runback skips status 5 and jumps directly to new match countdown (status 0)
        g_Mock.saltyRunback = true;
        StepCountdown(353, 0x0010, 100);
        StepCountdown(354, 0x0020, 101);
        StepOngoing(355, 0x0030, 0x0040, 102);
        StepOngoing(356, 0x0000, 0x0041, 103);

        // Now trigger a SECOND miss mid-match while saltyRunback is ALREADY true,
        // then jump status 1 -> status 0 (back-to-back runback without 0->1 edge).
        StepEnd(357, 5, false);
        Replay::OnRollbackConfirmed(357);
        CHECK(WaitForWrittenCount(1));

        // Verify match 2 (rb-2.rmgr) recorded cleanly from countdown -2..-1, ongoing 0..1
        const ParsedRmgr rm1 = ParseRmgr(dir / "rb-2.rmgr");
        VerifyExpectedMatchSaveData(rm1);
        CHECK(rm1.finalFrame == 1 && rm1.endReason == 1);
        std::vector<int32_t> f1;
        for (const auto& in : rm1.inputs)
        {
            if (in.port == 0) f1.push_back(in.frame);
        }
        CHECK(f1.size() == 4);
        for (int i = 0; i < 4; i++) CHECK(f1[i] == i - 2);

        // Back-to-back runback case: miss while saltyRunback stays true, then 1 -> 0
        StepCountdown(360, 0, 200);
        StepOngoing(361, 0, 1, 201);
        Replay::OnRollbackLoad(320); // miss -> discards match 3 (rb-3.rmgr), enters WaitingForNextMatch
        StepOngoing(321, 0, 2, 202); // non-countdown frame observed in WaitingForNextMatch
        StepCountdown(322, 0, 300);  // status 1 -> 0 opens match 4 (rb-4.rmgr)
        StepCountdown(323, 0, 301);
        StepOngoing(324, 0, 0x0088, 302);
        StepEnd(325, 5, false);
        Replay::OnRollbackConfirmed(325);
        CHECK(WaitForWrittenCount(2));
        Replay::OnEmulationStop();

        CHECK(CountFilesInDir(dir) == 2);
        const ParsedRmgr rm2 = ParseRmgr(dir / "rb-4.rmgr");
        VerifyExpectedMatchSaveData(rm2);
        CHECK(rm2.finalFrame == 0 && rm2.endReason == 1);
        std::vector<int32_t> f2;
        for (const auto& in : rm2.inputs)
        {
            if (in.port == 0) f2.push_back(in.frame);
        }
        CHECK(f2.size() == 3); // -2, -1, 0
        for (int i = 0; i < 3; i++) CHECK(f2[i] == i - 2);
    }

    std::cout << "  PASS (4a/4b/4c/4d-B4/4e-SaltyRunback all passed)" << std::endl;
}

// ---------------------------------------------------------------------------
// Test 5: Byte-identity between OnFrame() and OnRollbackFrame() (4 matches)
// ---------------------------------------------------------------------------
int FixedFrameIdx(void)
{
    return 1234;
}

void RunFourMatchScript(const std::filesystem::path& outDir, bool useRollback)
{
    std::filesystem::create_directories(outDir);
    ClearLogs();
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride((outDir / "m.rmgr").string());
    Replay::SetRecordedAtBaseOverride(1700000000, FixedFrameIdx);
    Replay::OnEmulationStart();
    ResetMockForMatch();

    int gf = 0;
    auto drive = [&]()
    {
        if (useRollback)
        {
            Replay::OnRollbackFrame(gf++);
        }
        else
        {
            gf++;
            Replay::OnFrame();
        }
    };
    auto css = [&]() { g_Mock.screen = 0x10; drive(); };
    auto cd = [&](uint16_t raw, int32_t seed)
    {
        g_Mock.screen = ReplayMemory::kVsBattleScreenId;
        g_Mock.matchInfo.gameStatus = 0;
        g_Mock.matchInfo.matchWasReset = false;
        g_Mock.rngSeed = seed;
        g_Mock.rawInput[0] = ReplayMemory::ControllerInput{raw, 3, -3};
        drive();
    };
    auto on = [&](uint16_t raw, uint16_t proc, int32_t seed)
    {
        g_Mock.screen = ReplayMemory::kVsBattleScreenId;
        g_Mock.matchInfo.gameStatus = 1;
        g_Mock.matchInfo.matchWasReset = false;
        g_Mock.rngSeed = seed;
        g_Mock.rawInput[0] = ReplayMemory::ControllerInput{raw, 5, -5};
        g_Mock.playerState[0].processedButtons = proc;
        g_Mock.playerState[0].positionX = static_cast<float>(gf);
        drive();
    };
    auto pz = [&](uint8_t st, uint16_t btn)
    {
        g_Mock.screen = ReplayMemory::kVsBattleScreenId;
        g_Mock.matchInfo.gameStatus = st;
        g_Mock.pausingPort = 1;
        g_Mock.rawInput[0] = ReplayMemory::ControllerInput{btn, 0, 0};
        drive();
    };
    auto end = [&](uint8_t st, bool reset)
    {
        g_Mock.screen = ReplayMemory::kVsBattleScreenId;
        g_Mock.matchInfo.gameStatus = st;
        g_Mock.matchInfo.matchWasReset = reset;
        drive();
    };

    css();
    css();
    // Match 1: countdown, GO, two pauses, savestate-like return to status 0 (ignored), normal end
    for (int i = 0; i < 6; i++) cd(static_cast<uint16_t>(i), 100 + (i / 2));
    for (int i = 0; i < 5; i++) on(static_cast<uint16_t>(0x10 + i), static_cast<uint16_t>(0x20 + i), 200 + (i / 2));
    pz(2, 1);
    pz(2, 0);
    pz(3, 1);
    pz(3, 0);
    on(1, 2, 300);
    on(1, 2, 300);
    pz(2, 4);
    pz(3, 4);
    cd(9, 301);
    on(1, 3, 302);
    end(5, false);
    end(7, false);
    css();

    // Match 2: aborted during countdown by leaving VS screen
    for (int i = 0; i < 4; i++) cd(static_cast<uint16_t>(i), 400 + i);
    css();

    // Match 3: pause-menu reset (status 7 + is_reset)
    for (int i = 0; i < 3; i++) cd(static_cast<uint16_t>(i), 500);
    on(1, 1, 501);
    pz(2, 0);
    end(7, true);
    css();

    // Match 4: active when emulation stops
    for (int i = 0; i < 2; i++) cd(static_cast<uint16_t>(i), 600);
    on(1, 1, 601);
    on(2, 2, 602);

    if (useRollback)
    {
        Replay::OnRollbackConfirmed(gf);
    }
    Replay::OnEmulationStop();
    CHECK(WaitForWrittenCount(4));
}

void TestByteIdentity(const std::filesystem::path& tmpDir)
{
    std::cout << "[Test 5] Byte-identity between OnFrame() and OnRollbackFrame() across 4 matches..." << std::endl;
    const auto dirNormal = tmpDir / "bi_normal";
    const auto dirRollback = tmpDir / "bi_rollback";
    RunFourMatchScript(dirNormal, false);
    RunFourMatchScript(dirRollback, true);

    CHECK(CountFilesInDir(dirNormal) == 4);
    CHECK(CountFilesInDir(dirRollback) == 4);
    for (int i = 1; i <= 4; i++)
    {
        const std::string name = "m-" + std::to_string(i) + ".rmgr";
        const auto a = ReadAllBytes(dirNormal / name);
        const auto b = ReadAllBytes(dirRollback / name);
        CHECK(!a.empty() && a == b);
        VerifyExpectedMatchSaveData(ParseRmgr(dirRollback / name));
    }
    std::cout << "  PASS (all 4 matches 100% byte-for-byte identical)" << std::endl;
}
} // namespace

int main(void)
{
    const auto tmpDir = std::filesystem::temp_directory_path() / "rmgr_rollback_unit_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir);

    TestRollbackAcrossGo(tmpDir);
    TestRollbackAcrossPause(tmpDir);
    TestRollbackAcrossMatchEnd(tmpDir);
    TestCheckpointMiss(tmpDir);
    TestByteIdentity(tmpDir);

    std::filesystem::remove_all(tmpDir, ec);
    std::cout << "ALL REPLAY ROLLBACK UNIT TESTS PASSED!" << std::endl;
    return 0;
}
