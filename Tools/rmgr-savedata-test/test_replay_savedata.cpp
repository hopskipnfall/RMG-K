/*
 * Standalone unit test for SessionSettings.saveSource (0/1/2/3, saveType==5,
 * and -1 fallback) and core event SaveData (0x0E: 272-byte chunks, ordering,
 * ^3 cartridge-order unswizzle for SRAM/FlashRAM vs raw EEPROM, blank 0xFF
 * saves, totalSize==0 single zero event, zero padding, and full round-trip).
 *
 * Compiles directly against Source/RMG-Core/Replay.cpp with minimal in-process
 * stubs (zero emulator processes required):
 *
 *   g++ -std=c++17 -O2 -Wall -Wextra -DRMGK_GAME_STATS \
 *     -ISource/RMG-Core \
 *     -ISource/3rdParty/mupen64plus-core/src/api \
 *     Tools/rmgr-savedata-test/test_replay_savedata.cpp \
 *     Source/RMG-Core/Replay.cpp \
 *     -lz -lpthread -o /tmp/test_replay_savedata && /tmp/test_replay_savedata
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

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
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
    int32_t rngSeed = 77;
    int romSaveType = 2; // SRAM by default; 5 = none
    bool disableSaveFileLoading = false;
    int coreSaveSource = 0;
    bool hasRunningSaveData = true;
    CoreNetplaySaveData runningSaveData{};
    std::vector<CoreAppliedCheatCode> cheats;
    ReplayMemory::MatchInfo matchInfo{};
    ReplayMemory::PortMatchInfo portInfo[4]{};
    ReplayMemory::PortPlayerState playerState[4]{};
};

MockState g_Mock;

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

// Applies mupen64plus-core's ^ S8 (^ 3 on little-endian) word swizzle to a
// cartridge-order buffer so we can feed core-layout bytes into our mock.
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

template <typename T>
T ReadLE(const uint8_t* p)
{
    T v{};
    std::memcpy(&v, p, sizeof(T));
    return v;
}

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
    std::map<uint8_t, uint16_t> eventSizes;
    std::vector<uint8_t> eventOrder;
    uint8_t saveSource = 255;
    bool hasSessionSettings = false;
    std::vector<ParsedSaveChunk> saveChunks;
};

ParsedRmgr ParseRmgr(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::binary);
    CHECK(f.is_open());
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(raw.size() >= 136);
    CHECK(std::memcmp(raw.data(), "RMGR", 4) == 0);
    CHECK(raw[4] == 6);

    const uint32_t ulen = ReadLE<uint32_t>(raw.data() + 0x80);
    const uint32_t clen = ReadLE<uint32_t>(raw.data() + 0x84);
    CHECK(raw.size() == 136u + clen);

    std::vector<uint8_t> ev(ulen);
    uLongf destLen = ulen;
    CHECK(uncompress(ev.data(), &destLen, raw.data() + 136, clen) == Z_OK);
    CHECK(destLen == ulen);

    ParsedRmgr out{};
    size_t pos = 0;
    CHECK(ev[pos++] == 0x01);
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
        out.eventOrder.push_back(code);
        const uint8_t* p = ev.data() + pos;
        if (code == 0x0A)
        {
            CHECK(sz == 16);
            out.hasSessionSettings = true;
            out.saveSource = p[0x0F];
        }
        else if (code == 0x0E)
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

std::map<uint8_t, std::vector<uint8_t>> ReconstructSaves(const std::vector<ParsedSaveChunk>& chunks)
{
    std::map<uint8_t, std::vector<uint8_t>> result;
    std::map<uint8_t, uint32_t> chunkCount;
    std::map<uint8_t, uint32_t> recordedTotalSize;

    for (const auto& c : chunks)
    {
        CHECK(c.frame == 0);
        CHECK(c.reserved[0] == 0 && c.reserved[1] == 0 && c.reserved[2] == 0);
        CHECK((c.offset % 256) == 0);

        const uint32_t idx = chunkCount[c.kind];
        CHECK(c.offset == idx * 256u);

        if (idx == 0)
        {
            recordedTotalSize[c.kind] = c.totalSize;
            result[c.kind].resize(c.totalSize);
        }
        else
        {
            CHECK(recordedTotalSize[c.kind] == c.totalSize);
        }

        if (c.totalSize == 0)
        {
            CHECK(idx == 0);
            for (size_t i = 0; i < 256; i++)
            {
                CHECK(c.data[i] == 0);
            }
        }
        else
        {
            const size_t remaining = c.totalSize - c.offset;
            const size_t copyLen = remaining < 256 ? remaining : 256;
            std::memcpy(result[c.kind].data() + c.offset, c.data, copyLen);
            for (size_t i = copyLen; i < 256; i++)
            {
                CHECK(c.data[i] == 0);
            }
        }
        chunkCount[c.kind] = idx + 1;
    }

    // Spec 4.6: exactly ceil(totalSize / 256) chunks (or 1 when totalSize == 0).
    for (const auto& [kind, total] : recordedTotalSize)
    {
        const uint32_t expectedChunks = (total == 0) ? 1u : ((total + 255u) / 256u);
        CHECK(chunkCount[kind] == expectedChunks);
    }
    return result;
}

void RecordOneShortMatch(const std::filesystem::path& outBase, bool markLoadedFromState)
{
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride(outBase.string());
    Replay::OnEmulationStart();
    if (markLoadedFromState)
    {
        Replay::MarkLoadedFromState();
    }

    g_Mock.screen = 0x10;
    Replay::OnFrame();
    g_Mock.screen = ReplayMemory::kVsBattleScreenId;
    g_Mock.matchInfo.gameStatus = 0;
    Replay::OnFrame();
    g_Mock.matchInfo.gameStatus = 1;
    Replay::OnFrame();
    g_Mock.matchInfo.gameStatus = 5;
    Replay::OnFrame();

    Replay::OnEmulationStop();
    Replay::FlushPendingWrites();
}
} // namespace

void CoreAddCallbackMessage(CoreDebugMessageType, std::string) {}
bool CoreSettingsGetBoolValue(SettingsID id)
{
    if (id == SettingsID::GameStats_ReplayEnabled) return true;
    if (id == SettingsID::Core_DisableSaveFileLoading) return g_Mock.disableSaveFileLoading;
    return false;
}
int CoreSettingsGetIntValue(SettingsID) { return 0; }
std::filesystem::path CoreFindCollisionFreePath(std::filesystem::path desiredPath) { return desiredPath; }
bool CoreGetCurrentRomSettings(CoreRomSettings& s)
{
    s = CoreRomSettings{};
    s.GoodName = "Nintendo All-Star! Dairantou Smash Brothers (J) [!]";
    s.CountPerOp = 1;
    s.SiDMADuration = -1;
    s.SaveType = g_Mock.romSaveType;
    return true;
}
bool CoreGetAppliedCheatCodes(std::vector<CoreAppliedCheatCode>& codes)
{
    codes = g_Mock.cheats;
    return true;
}
std::string CoreGetVersion(void) { return "test"; }
bool CoreGetRunningSaveData(CoreNetplaySaveData& data, uint32_t& generation)
{
    if (!g_Mock.hasRunningSaveData) return false;
    data = g_Mock.runningSaveData;
    generation = 1;
    return true;
}
int CoreGetRunningSaveSource(void) { return g_Mock.coreSaveSource; }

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
    const auto tmpDir = std::filesystem::temp_directory_path() / "rmgr_savedata_unit_test";
    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::filesystem::create_directories(tmpDir);

    // Test 1: EventPayloads 0x0E=272, event ordering (after CheatCode, before MatchSettings),
    // cartridge byte order (EEPROM raw, SRAM ^3 unswizzled), non-multiple zero padding (300B),
    // and totalSize==0 emitting exactly one all-zero event.
    {
        ResetMock();
        g_Mock.coreSaveSource = 2;
        g_Mock.cheats = { CoreAppliedCheatCode{0, 0x80123456u, 0x0001u} };

        // Non-palindromic byte patterns: 0x01, 0x02, 0x03, 0x04, ...
        std::vector<uint8_t> eepromCart(512);
        for (size_t i = 0; i < eepromCart.size(); i++)
            eepromCart[i] = static_cast<uint8_t>((i + 1) & 0xFF);

        std::vector<uint8_t> sramCart(300);
        for (size_t i = 0; i < sramCart.size(); i++)
            sramCart[i] = static_cast<uint8_t>((i + 1) & 0xFF);

        // EEPROM in core is already cartridge order; SRAM in core is ^3 swizzled.
        g_Mock.runningSaveData.Kinds[0] = eepromCart;
        g_Mock.runningSaveData.Kinds[1] = Swizzle32(sramCart);
        g_Mock.runningSaveData.Kinds[2].clear(); // totalSize == 0 -> exactly 1 zero event

        RecordOneShortMatch(tmpDir / "chunk_order.rmgr", false);
        const ParsedRmgr rm = ParseRmgr(tmpDir / "chunk_order-1.rmgr");
        CHECK(rm.eventSizes.at(0x0E) == 272);
        CHECK(rm.hasSessionSettings && rm.saveSource == 2);

        // Prefix order: MatchStart(0x02), SessionSettings(0x0A), CheatCode(0x0B),
        // SaveData(0x0E) x (2 EEPROM + 2 SRAM + 1 empty FlashRAM = 5), MatchSettings(0x08).
        CHECK(rm.eventOrder.size() >= 9);
        CHECK(rm.eventOrder[0] == 0x02);
        CHECK(rm.eventOrder[1] == 0x0A);
        CHECK(rm.eventOrder[2] == 0x0B);
        for (size_t i = 0; i < 5; i++) CHECK(rm.eventOrder[3 + i] == 0x0E);
        CHECK(rm.eventOrder[8] == 0x08);

        const auto saves = ReconstructSaves(rm.saveChunks);
        CHECK(saves.size() == 3);
        CHECK(saves.at(0) == eepromCart);
        CHECK(saves.at(1) == sramCart);
        // Spot-check first 4 bytes explicitly to confirm non-palindromic cartridge order:
        CHECK(saves.at(0)[0] == 0x01 && saves.at(0)[1] == 0x02 && saves.at(0)[2] == 0x03 && saves.at(0)[3] == 0x04);
        CHECK(saves.at(1)[0] == 0x01 && saves.at(1)[1] == 0x02 && saves.at(1)[2] == 0x03 && saves.at(1)[3] == 0x04);
        CHECK(saves.at(2).empty());
        std::cout << "[Test 1] Ordering, ^3 unswizzle (SRAM), raw EEPROM, padding, totalSize==0: PASS" << std::endl;
    }

    // Test 2: Full cartridge sizes (2KB EEPROM + 32KB SRAM + 128KB FlashRAM) with ^3 unswizzle
    // verified on both SRAM and FlashRAM, plus blank (0xFF) saves always emitted.
    {
        ResetMock();
        g_Mock.coreSaveSource = 0;
        std::vector<uint8_t> eepCart(2048), sraCart(32768), flaCart(131072);
        for (size_t i = 0; i < eepCart.size(); i++) eepCart[i] = static_cast<uint8_t>((i + 1) & 0xFF);
        for (size_t i = 0; i < sraCart.size(); i++) sraCart[i] = static_cast<uint8_t>((i * 3 + 1) & 0xFF);
        for (size_t i = 0; i < flaCart.size(); i++) flaCart[i] = static_cast<uint8_t>((i * 5 + 1) & 0xFF);

        g_Mock.runningSaveData.Kinds[0] = eepCart;
        g_Mock.runningSaveData.Kinds[1] = Swizzle32(sraCart);
        g_Mock.runningSaveData.Kinds[2] = Swizzle32(flaCart);

        RecordOneShortMatch(tmpDir / "full_cart.rmgr", false);
        const ParsedRmgr rm = ParseRmgr(tmpDir / "full_cart-1.rmgr");
        CHECK(rm.saveSource == 0);
        CHECK(rm.saveChunks.size() == (2048u + 32768u + 131072u) / 256u);
        const auto saves = ReconstructSaves(rm.saveChunks);
        CHECK(saves.size() == 3);
        CHECK(saves.at(0) == eepCart);
        CHECK(saves.at(1) == sraCart);
        CHECK(saves.at(2) == flaCart);

        // Blank (0xFF) save with saveSource == 1 must still be written in full.
        ResetMock();
        g_Mock.coreSaveSource = 1;
        g_Mock.runningSaveData.Kinds[0].assign(512, 0xFF);
        g_Mock.runningSaveData.Kinds[1].assign(32768, 0xFF);
        g_Mock.runningSaveData.Kinds[2].assign(131072, 0xFF);
        RecordOneShortMatch(tmpDir / "blank_ff.rmgr", false);
        const ParsedRmgr rmBlank = ParseRmgr(tmpDir / "blank_ff-1.rmgr");
        CHECK(rmBlank.saveSource == 1);
        CHECK(rmBlank.saveChunks.size() == (512u + 32768u + 131072u) / 256u);
        const auto blankSaves = ReconstructSaves(rmBlank.saveChunks);
        CHECK(blankSaves.at(1) == std::vector<uint8_t>(32768, 0xFF));
        std::cout << "[Test 2] Full 2KB/32KB/128KB round-trip (^3 SRAM+FlashRAM) & blank 0xFF write: PASS" << std::endl;
    }

    // Test 3: saveSource values 0, 1, 2, 3, saveType == 5 -> saveSource == 1, session reset,
    // and -1 fallback.
    {
        ResetMock();
        g_Mock.hasRunningSaveData = false;
        g_Mock.coreSaveSource = 0;
        RecordOneShortMatch(tmpDir / "src0.rmgr", false);
        const ParsedRmgr r0 = ParseRmgr(tmpDir / "src0-1.rmgr");
        CHECK(r0.eventSizes.at(0x0E) == 272);
        CHECK(r0.saveChunks.empty());
        CHECK(r0.saveSource == 0);

        ResetMock();
        g_Mock.hasRunningSaveData = false;
        g_Mock.coreSaveSource = 1;
        RecordOneShortMatch(tmpDir / "src1.rmgr", false);
        CHECK(ParseRmgr(tmpDir / "src1-1.rmgr").saveSource == 1);

        ResetMock();
        g_Mock.hasRunningSaveData = false;
        g_Mock.coreSaveSource = 2;
        RecordOneShortMatch(tmpDir / "src2.rmgr", false);
        CHECK(ParseRmgr(tmpDir / "src2-1.rmgr").saveSource == 2);

        ResetMock();
        g_Mock.hasRunningSaveData = false;
        g_Mock.coreSaveSource = 2;
        RecordOneShortMatch(tmpDir / "src3.rmgr", true);
        CHECK(ParseRmgr(tmpDir / "src3-1.rmgr").saveSource == 3);

        // Verify MarkLoadedFromState did NOT leak into the next session.
        ResetMock();
        g_Mock.hasRunningSaveData = false;
        g_Mock.coreSaveSource = 0;
        RecordOneShortMatch(tmpDir / "src3_reset.rmgr", false);
        CHECK(ParseRmgr(tmpDir / "src3_reset-1.rmgr").saveSource == 0);

        // Spec 4.4: saveType == 5 (none) must always write saveSource == 1.
        ResetMock();
        g_Mock.hasRunningSaveData = false;
        g_Mock.romSaveType = 5;
        g_Mock.coreSaveSource = 0;
        RecordOneShortMatch(tmpDir / "savetype5.rmgr", false);
        CHECK(ParseRmgr(tmpDir / "savetype5-1.rmgr").saveSource == 1);

        // Fallback when core returns -1: uses Core_DisableSaveFileLoading.
        ResetMock();
        g_Mock.hasRunningSaveData = false;
        g_Mock.coreSaveSource = -1;
        g_Mock.disableSaveFileLoading = false;
        RecordOneShortMatch(tmpDir / "fallback0.rmgr", false);
        CHECK(ParseRmgr(tmpDir / "fallback0-1.rmgr").saveSource == 0);

        g_Mock.disableSaveFileLoading = true;
        RecordOneShortMatch(tmpDir / "fallback1.rmgr", false);
        CHECK(ParseRmgr(tmpDir / "fallback1-1.rmgr").saveSource == 1);

        std::cout << "[Test 3] saveSource 0/1/2/3, saveType==5 -> 1, session reset, -1 fallback: PASS" << std::endl;
    }

    std::filesystem::remove_all(tmpDir, ec);
    std::cout << "ALL REPLAY SAVEDATA UNIT TESTS PASSED!" << std::endl;
    return 0;
}
