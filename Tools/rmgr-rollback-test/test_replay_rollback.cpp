/*
 * Standalone unit test for Replay.cpp rollback checkpointing, non-mutating
 * countdown renumbering across GO, PauseFrame rollback, speculative match-end
 * unwind, and missing-checkpoint invalidation.
 *
 * Compiles directly against Source/RMG-Core/Replay.cpp with in-process
 * ReplayMemory and Core* stubs (zero emulator processes required):
 *
 *   g++ -std=c++17 -O2 -Wall -Wextra -DRMGK_GAME_STATS \
 *     -ISource/RMG-Core \
 *     -ISource/3rdParty/mupen64plus-core/src/api \
 *     Tools/rmgr-rollback-test/test_replay_rollback.cpp \
 *     Source/RMG-Core/Replay.cpp \
 *     -lz -lpthread -o /tmp/test_replay_rollback && /tmp/test_replay_rollback
 */
#include "Callback.hpp"
#include "Cheats.hpp"
#include "File.hpp"
#include "Replay.hpp"
#include "ReplayMemory.hpp"
#include "RomSettings.hpp"
#include "Settings.hpp"
#include "Version.hpp"
#include "m64p/Api.hpp"

#include <zlib.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <vector>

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
};

MockFrameState g_Mock;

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
    if (settingId == SettingsID::GameStats_ReplayEnabled)
    {
        return true;
    }
    return false;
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

struct ParsedRmgr
{
    uint8_t  version = 0;
    uint16_t familyVersion = 0;
    std::map<uint8_t, uint16_t> eventSizes;
    std::vector<ParsedInput> inputs;
    std::vector<int32_t> stateFrames; // frame per StateFrame
    std::vector<ParsedRng> rngSeeds;
    std::vector<ParsedPause> pauses;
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
    std::ifstream f(path, std::ios::binary);
    assert(f.is_open());
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    assert(raw.size() >= 136);
    assert(std::memcmp(raw.data(), "RMGR", 4) == 0);

    ParsedRmgr out{};
    out.version = raw[4];
    out.familyVersion = ReadLE<uint16_t>(raw.data() + 0x05);
    const uint32_t ulen = ReadLE<uint32_t>(raw.data() + 0x80);
    const uint32_t clen = ReadLE<uint32_t>(raw.data() + 0x84);
    assert(raw.size() == 136u + clen);

    std::vector<uint8_t> ev(ulen);
    uLongf destLen = ulen;
    const int zrc = uncompress(ev.data(), &destLen, raw.data() + 136, clen);
    assert(zrc == Z_OK && destLen == ulen);

    size_t pos = 0;
    assert(ev[pos++] == 0x01); // EventPayloads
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
        assert(out.eventSizes.count(code) == 1);
        const uint16_t sz = out.eventSizes[code];
        assert(pos + sz <= ev.size());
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
        pos += sz;
    }
    return out;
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

    // CSS frame before entering VS battle so sceneSeed is captured
    ResetMockForMatch();
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(9);

    // Speculative run #1: 5 countdown frames (10..14) then GO + 2 ongoing frames (15..17)
    for (int f = 10; f <= 14; f++) StepCountdown(f, 0x0001, 1000 + f);
    for (int f = 15; f <= 17; f++) StepOngoing(f, 0x1000, 0x8000, 2000 + f);

    // Rollback #1 across GO back to mid-countdown frame 12 (3 countdown frames kept: 10, 11, 12)
    Replay::OnRollbackLoad(12);

    // Speculative run #2: 4 more countdown frames (13..16 => N=7 total), then GO at 17 + 3 ongoing (17..19)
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
    assert(GetWrittenCount() == 0); // held until confirmed!
    Replay::OnRollbackConfirmed(22);
    assert(WaitForWrittenCount(1));
    Replay::OnEmulationStop();

    const ParsedRmgr rm = ParseRmgr(tmpDir / "go_test-1.rmgr");
    assert(rm.version == 6 && rm.familyVersion == 4);
    assert(rm.eventSizes.at(0x0D) == 14);
    assert(rm.finalFrame == 4 && rm.endReason == 1);
    assert(rm.pauses.empty());

    // Extract port 0 inputs in stream order: must be strictly -7..-1, 0..4 (12 frames, zero duplicates)
    std::vector<ParsedInput> p0;
    for (const auto& in : rm.inputs)
    {
        if (in.port == 0) p0.push_back(in);
    }
    assert(p0.size() == 12);
    for (int i = 0; i < 12; i++)
    {
        assert(p0[i].frame == i - 7);
    }
    // Verify post-rollback values survived cleanly:
    // frames -7..-5 (gekko 10..12) -> 0x0001
    assert(p0[0].buttons == 0x0001 && p0[2].buttons == 0x0001);
    // frames -4..-2 (gekko 13..15) -> 0x0002
    assert(p0[3].buttons == 0x0002 && p0[5].buttons == 0x0002);
    // frame -1 (gekko 16) -> 0x0004
    assert(p0[6].buttons == 0x0004);
    // frame 0 (gekko 17) -> raw 0x2000 (NOT processed 0x0100!)
    assert(p0[7].frame == 0 && p0[7].buttons == 0x2000);
    // frames 1..4 (gekko 18..21) -> processed 0x0101..0x0104
    for (int k = 1; k <= 4; k++)
    {
        assert(p0[7 + k].frame == k && p0[7 + k].buttons == static_cast<uint16_t>(0x0100 + k));
    }
    // First RngSeed must be on -7
    assert(!rm.rngSeeds.empty() && rm.rngSeeds.front().frame == -7);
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

    // 3 countdown frames (1..3), 4 ongoing frames (4..7 => frames 0..3)
    for (int f = 1; f <= 3; f++) StepCountdown(f, 0, 100 + f);
    for (int f = 4; f <= 7; f++) StepOngoing(f, 0, static_cast<uint16_t>(f), 200 + f);

    // Speculative pause after frame 3: 3 status-2 frames (8..10), 2 status-3 frames (11..12), resume 4..5 (13..14)
    StepPause(8, 2, 0, 0x1000, 0);
    StepPause(9, 2, 0, 0x0000, 0);
    StepPause(10, 2, 0, 0x0000, 0);
    StepPause(11, 3, 0, 0x1000, 0);
    StepPause(12, 3, 0, 0x0000, 0);
    StepOngoing(13, 0, 0x00AA, 313);
    StepOngoing(14, 0, 0x00BB, 314);

    // Roll back to ongoing frame 2 (gekkoFrame 6) and re-advance WITHOUT any pause!
    Replay::OnRollbackLoad(6);
    for (int f = 7; f <= 10; f++) StepOngoing(f, 0, static_cast<uint16_t>(0x5000 + f), 500 + f);
    StepEnd(11, 5, false);
    Replay::OnRollbackConfirmed(11);
    assert(WaitForWrittenCount(1));
    Replay::OnEmulationStop();

    const ParsedRmgr rmA = ParseRmgr(tmpDir / "pause_vanish-1.rmgr");
    assert(rmA.eventSizes.at(0x0D) == 14);
    assert(rmA.pauses.empty()); // ZERO stale pause frames!
    assert(rmA.finalFrame == 6 && rmA.endReason == 1);
    std::vector<int32_t> p0Frames;
    for (const auto& in : rmA.inputs)
    {
        if (in.port == 0) p0Frames.push_back(in.frame);
    }
    assert(p0Frames.size() == 10); // -3..-1, 0..6
    for (int i = 0; i < 10; i++) assert(p0Frames[i] == i - 3);
    std::cout << "  PASS (0 PauseFrames after rollback, 10 contiguous frames -3..6)" << std::endl;

    std::cout << "[Test 2b] Rollback across pause -> re-advance with pause on different frame & pause-reset..." << std::endl;
    ClearLogs();
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride((tmpDir / "pause_moved.rmgr").string());
    Replay::OnEmulationStart();

    ResetMockForMatch();
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(0);

    // 2 countdown frames (1..2), ongoing frames 0..2 (3..5)
    StepCountdown(1, 0, 10);
    StepCountdown(2, 0, 11);
    for (int f = 3; f <= 5; f++) StepOngoing(f, 0, static_cast<uint16_t>(f), 20 + f);

    // Speculative pause after frame 2 by port 1 (4 status-2 + 1 status-3)
    for (int f = 6; f <= 9; f++) StepPause(f, 2, 1, 0, (f == 6) ? 0x1000 : 0);
    StepPause(10, 3, 1, 0, 0x1000);
    StepOngoing(11, 0, 0x00CC, 99);

    // Roll back to ongoing frame 1 (gekkoFrame 4)
    Replay::OnRollbackLoad(4);
    // Continue ongoing frames 2, 3 (gekko 5, 6) WITHOUT pausing at frame 2
    StepOngoing(5, 0, 0x0022, 205);
    StepOngoing(6, 0, 0x0033, 206);
    // Pause after frame 3 by port 0: 2 status-2 (7, 8) + 3 status-3 (9, 10, 11) => 5 pauseIndex entries (0..4)
    StepPause(7, 2, 0, 0x1000, 0);
    StepPause(8, 2, 0, 0x0000, 0);
    StepPause(9, 3, 0, 0x1000, 0);
    StepPause(10, 3, 0, 0x0000, 0);
    StepPause(11, 3, 0, 0x0000, 0);
    // Resume ongoing frames 4, 5 (gekko 12, 13) then pause-menu reset (status 7 + is_reset)
    StepOngoing(12, 0, 0x0044, 212);
    StepOngoing(13, 0, 0x0055, 213);
    StepEnd(14, 7, true);
    Replay::OnRollbackConfirmed(14);
    assert(WaitForWrittenCount(1));
    Replay::OnEmulationStop();

    const ParsedRmgr rmB = ParseRmgr(tmpDir / "pause_moved-1.rmgr");
    assert(rmB.finalFrame == 5 && rmB.endReason == 0); // pause-menu reset!
    assert(rmB.pauses.size() == 5u * 4u); // 5 pause frames x 4 ports
    for (size_t i = 0; i < rmB.pauses.size(); i++)
    {
        const auto& pf = rmB.pauses[i];
        assert(pf.frame == 3); // anchored at frame 3, zero stale events at frame 2!
        assert(pf.pauseIndex == static_cast<uint32_t>(i / 4));
        assert(pf.port == static_cast<uint8_t>(i % 4));
        assert(pf.pausingPort == 0);
        const uint16_t expBtn = (pf.port == 0 && (pf.pauseIndex == 0 || pf.pauseIndex == 2)) ? 0x1000 : 0x0000;
        assert(pf.buttons == expBtn);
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

    // 4 countdown frames (1..4), 3 ongoing frames (5..7 => frames 0..2), speculative end at 8
    for (int f = 1; f <= 4; f++) StepCountdown(f, 0, 10 + f);
    for (int f = 5; f <= 7; f++) StepOngoing(f, 0, static_cast<uint16_t>(f), 20 + f);
    StepEnd(8, 5, false);
    assert(GetWrittenCount() == 0); // still unconfirmed!

    // Roll back to gekkoFrame 7 (ongoing frame 2) -> restores PendingFinalizedMatch!
    Replay::OnRollbackLoad(7);
    // Continue 2 more ongoing frames (8, 9 => frames 3, 4), then real end at 10
    StepOngoing(8, 0, 0x0088, 308);
    StepOngoing(9, 0, 0x0099, 309);
    StepEnd(10, 5, false);
    Replay::OnRollbackConfirmed(10);
    assert(WaitForWrittenCount(1));
    Replay::OnEmulationStop();

    const ParsedRmgr rm = ParseRmgr(tmpDir / "end_unwind-1.rmgr");
    assert(rm.finalFrame == 4 && rm.endReason == 1);
    std::vector<int32_t> p0Frames;
    for (const auto& in : rm.inputs)
    {
        if (in.port == 0) p0Frames.push_back(in.frame);
    }
    assert(p0Frames.size() == 9); // -4..-1, 0..4
    for (int i = 0; i < 9; i++) assert(p0Frames[i] == i - 4);
    std::cout << "  PASS (PendingFinalizedMatch unwound cleanly, countdown -4..-1, ongoing 0..4)" << std::endl;
}

// ---------------------------------------------------------------------------
// Test 4: Missing-checkpoint safety (aborts active/speculative match cleanly)
// ---------------------------------------------------------------------------
void TestCheckpointMiss(const std::filesystem::path& tmpDir)
{
    std::cout << "[Test 4] Missing-checkpoint invalidation & recovery..." << std::endl;
    ClearLogs();
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride((tmpDir / "cp_miss.rmgr").string());
    Replay::OnEmulationStart();

    // 4a: active recording + missing checkpoint -> must discard active recording, never emit corrupted file
    ResetMockForMatch();
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(100);
    StepCountdown(101, 0, 1);
    StepOngoing(102, 0, 1, 2);
    StepOngoing(103, 0, 2, 3);

    Replay::OnRollbackLoad(50); // frame 50 was never checkpointed!
    assert(HasWarningContaining("no checkpoint"));
    // Even if more frames arrive and emulation stops, no corrupted file may be written!
    StepOngoing(51, 0, 9, 9);
    Replay::OnEmulationStop();
    assert(GetWrittenCount() == 0);
    assert(!std::filesystem::exists(tmpDir / "cp_miss-1.rmgr"));

    // 4b: speculative finalized match after loadFrame + missing checkpoint -> must discard speculative match
    ClearLogs();
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride((tmpDir / "cp_miss_fin.rmgr").string());
    Replay::OnEmulationStart();
    ResetMockForMatch();
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(200);
    StepCountdown(201, 0, 1);
    StepOngoing(202, 0, 1, 2);
    StepEnd(203, 5, false); // speculative PendingFinalizedMatch at 203

    Replay::OnRollbackLoad(150); // missing checkpoint before 203!
    assert(HasWarningContaining("no checkpoint"));
    Replay::OnRollbackSessionReset();
    Replay::OnEmulationStop();
    assert(GetWrittenCount() == 0);
    assert(!std::filesystem::exists(tmpDir / "cp_miss_fin-1.rmgr"));

    // 4c: recovery after checkpoint miss — a subsequent new match records cleanly
    ClearLogs();
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride((tmpDir / "cp_recover.rmgr").string());
    Replay::OnEmulationStart();
    ResetMockForMatch();
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(300);
    StepCountdown(301, 0, 1);
    StepOngoing(302, 0, 1, 2);
    Replay::OnRollbackLoad(10); // miss -> discards match 1, returns to WaitingForMatch
    assert(HasWarningContaining("no checkpoint"));

    // Leave VS match screen and enter a brand-new match
    g_Mock.screen = 0x10;
    Replay::OnRollbackFrame(310);
    StepCountdown(311, 0, 50);
    StepCountdown(312, 0, 51);
    StepOngoing(313, 0, 0x0077, 52);
    StepOngoing(314, 0, 0x0078, 53);
    StepEnd(315, 5, false);
    Replay::OnRollbackConfirmed(315);
    assert(WaitForWrittenCount(1));
    Replay::OnEmulationStop();

    // Match 1 was discarded, match 2 (numbered -2 because override counter incremented on match 1) wrote cleanly
    const auto recoveredPath = std::filesystem::exists(tmpDir / "cp_recover-2.rmgr")
        ? (tmpDir / "cp_recover-2.rmgr")
        : (tmpDir / "cp_recover-1.rmgr");
    const ParsedRmgr rm = ParseRmgr(recoveredPath);
    assert(rm.finalFrame == 1 && rm.endReason == 1);
    std::vector<int32_t> p0Frames;
    for (const auto& in : rm.inputs)
    {
        if (in.port == 0) p0Frames.push_back(in.frame);
    }
    assert(p0Frames.size() == 4); // -2, -1, 0, 1
    for (int i = 0; i < 4; i++) assert(p0Frames[i] == i - 2);
    std::cout << "  PASS (corrupted matches discarded on miss; subsequent match recovered cleanly)" << std::endl;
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

    std::filesystem::remove_all(tmpDir, ec);
    std::cout << "ALL REPLAY ROLLBACK UNIT TESTS PASSED!" << std::endl;
    return 0;
}
