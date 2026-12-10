/*
 * Standalone unit test for smash64 familyVersion 5:
 *   - RemixSettings (0x0F, 268 B): kind 0 Toggles.asm linked-list walk
 *     (skipping TITLE=0 and INPUT=11, cycle guard, invalid-pointer stop,
 *     multi-chunk boundaries 0/64/128/531), kind 1 (19 CSS Panel Menu
 *     per-port u32[4] arrays, 76 elements / 2 chunks), kind 2 (22 scalar
 *     Remix mode globals including sramRevision and zero-extended u8
 *     StockMode tables), and non-Remix builds declaring 0x0F with 0 events.
 *   - MatchSettings.sceneFrameCounter (offset 0x57): captured at the exact
 *     0x16 screen switch alongside sceneSeed on Remix, 0 when no switch was
 *     seen, 0 on non-Remix builds, and checkpointed across rollback loads.
 *   - StateFrame.hitstunCounter masking on all smash64 builds (is_hitstun
 *     bit 0 at FTStruct+0x18C or knockback != 0 at FTStruct+0x7EC).
 *
 * Compiles directly against Source/RMG-Core/Replay.cpp and
 * Source/RMG-Core/ReplayMemory.cpp against an in-process 8 MB mock RDRAM
 * buffer (zero emulator processes required):
 *
 *   g++ -std=c++20 -O2 -Wall -Wextra -Werror -DRMGK_GAME_STATS \
 *     -ISource -ISource/RMG-Core \
 *     -ISource/3rdParty/mupen64plus-core/src \
 *     -ISource/3rdParty/mupen64plus-core/src/api \
 *     Tools/rmgr-fv5-test/test_replay_fv5.cpp \
 *     Source/RMG-Core/Replay.cpp \
 *     Source/RMG-Core/ReplayMemory.cpp \
 *     -lz -lpthread -o /tmp/test_replay_fv5 && /tmp/test_replay_fv5
 *
 * Safe to compile with -DNDEBUG: all assertions use CHECK().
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

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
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

namespace
{
constexpr size_t kRdramSize = 8u * 1024u * 1024u;
std::vector<uint8_t> g_Rdram(kRdramSize, 0);
std::string g_GoodName = "SmashRemix2.0.1";

void ClearRdram(void)
{
    std::fill(g_Rdram.begin(), g_Rdram.end(), 0);
}

bool AddrToOffset(uint32_t addr, size_t width, size_t& outOffset)
{
    if (addr < 0x80000000u)
    {
        return false;
    }
    const size_t off = static_cast<size_t>(addr - 0x80000000u);
    if (off + width > g_Rdram.size())
    {
        return false;
    }
    outOffset = off;
    return true;
}

void WriteBE8(uint32_t addr, uint8_t v)
{
    size_t off = 0;
    CHECK(AddrToOffset(addr, 1, off));
    g_Rdram[off] = v;
}

void WriteBE16(uint32_t addr, uint16_t v)
{
    size_t off = 0;
    CHECK(AddrToOffset(addr, 2, off));
    g_Rdram[off + 0] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    g_Rdram[off + 1] = static_cast<uint8_t>(v & 0xFFu);
}

void WriteBE32(uint32_t addr, uint32_t v)
{
    size_t off = 0;
    CHECK(AddrToOffset(addr, 4, off));
    g_Rdram[off + 0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    g_Rdram[off + 1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    g_Rdram[off + 2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    g_Rdram[off + 3] = static_cast<uint8_t>(v & 0xFFu);
}

uint8_t CALL MockRead8(uint32_t addr)
{
    size_t off = 0;
    if (!AddrToOffset(addr, 1, off))
    {
        return 0;
    }
    return g_Rdram[off];
}

uint16_t CALL MockRead16(uint32_t addr)
{
    size_t off = 0;
    if (!AddrToOffset(addr, 2, off))
    {
        return 0;
    }
    return static_cast<uint16_t>((static_cast<uint16_t>(g_Rdram[off]) << 8) | g_Rdram[off + 1]);
}

uint32_t CALL MockRead32(uint32_t addr)
{
    size_t off = 0;
    if (!AddrToOffset(addr, 4, off))
    {
        return 0;
    }
    return (static_cast<uint32_t>(g_Rdram[off + 0]) << 24) |
           (static_cast<uint32_t>(g_Rdram[off + 1]) << 16) |
           (static_cast<uint32_t>(g_Rdram[off + 2]) << 8) |
           static_cast<uint32_t>(g_Rdram[off + 3]);
}
} // namespace

namespace m64p
{
CoreApi::CoreApi(void)
{
    DebugMemRead8  = MockRead8;
    DebugMemRead16 = MockRead16;
    DebugMemRead32 = MockRead32;
}
CoreApi::~CoreApi(void) {}
bool CoreApi::Hook(m64p_dynlib_handle) { return false; }
bool CoreApi::IsHooked(void) { return false; }
ConfigApi::ConfigApi(void) {}
ConfigApi::~ConfigApi(void) {}
bool ConfigApi::Hook(m64p_dynlib_handle) { return false; }
CoreApi Core;
ConfigApi Config;
} // namespace m64p

int g_WarningCount = 0;
void CoreAddCallbackMessage(CoreDebugMessageType type, std::string)
{
    if (type == CoreDebugMessageType::Warning)
    {
        g_WarningCount++;
    }
}
bool CoreSettingsGetBoolValue(SettingsID id) { return id == SettingsID::GameStats_ReplayEnabled; }
int CoreSettingsGetIntValue(SettingsID) { return 0; }
std::filesystem::path CoreFindCollisionFreePath(std::filesystem::path desiredPath) { return desiredPath; }
bool CoreGetCurrentRomSettings(CoreRomSettings& s)
{
    s = CoreRomSettings{};
    s.GoodName      = g_GoodName;
    s.CountPerOp    = 1;
    s.SiDMADuration = -1;
    s.SaveType      = 2;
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

namespace
{
// RDRAM fixture layout for NA/Remix vs JP
struct RegionFixtureAddrs
{
    uint32_t currentScreen;
    uint32_t matchResetFlag;
    uint32_t matchInfoPtr;
    uint32_t rngSeed;
};

constexpr RegionFixtureAddrs kNaFixture = {0x800A4AD0, 0x800A4AE2, 0x800A50E8, 0x8003B940};
constexpr RegionFixtureAddrs kJpFixture = {0x800A2A90, 0x800A2AA2, 0x800A30A8, 0x8003BD50};

constexpr uint32_t kMatchInfoAddr    = 0x80120000;
constexpr uint32_t kPlayerObjBase    = 0x80130000; // stride 0x100 per port
constexpr uint32_t kPlayerStructBase = 0x80140000; // stride 0x1000 per port

constexpr uint32_t kBlockHeadTableAddr = 0x80469DEC;
constexpr uint32_t kGlobalFrameCounter = 0x8003CB30;

constexpr std::array<uint32_t, 19> kCssPanelAddrs = {
    0x804E0808, 0x8050ECCC, 0x80506904, 0x804EA154, 0x80528334,
    0x8050BEAC, 0x80504F74, 0x8050CD40, 0x8050AB20, 0x8050BE9C,
    0x8048B178, 0x80453A48, 0x80453CA8, 0x80443424, 0x8058EF10,
    0x80526D0C, 0x80527410, 0x80527438, 0x805275D4,
};

void SetupBasicMatchRdram(const RegionFixtureAddrs& r)
{
    WriteBE32(r.matchInfoPtr, kMatchInfoAddr);
    WriteBE8(kMatchInfoAddr + 0x01, 0x06); // Dream Land
    WriteBE8(kMatchInfoAddr + 0x03, 0x02); // stock
    WriteBE8(kMatchInfoAddr + 0x06, 100);  // infinite time
    WriteBE8(kMatchInfoAddr + 0x07, 3);    // 4 stocks
    WriteBE8(kMatchInfoAddr + 0x0B, 100);  // 100% damage ratio
    WriteBE8(kMatchInfoAddr + 0x11, 0);    // game_status = 0

    for (uint32_t port = 0; port < 4; port++)
    {
        const uint32_t portBase = kMatchInfoAddr + 0x20 + port * 0x74;
        if (port < 2)
        {
            WriteBE8(portBase + 0x02, 0); // human
            WriteBE8(portBase + 0x03, static_cast<uint8_t>(port));
            WriteBE8(portBase + 0x0B, 4);
            const uint32_t objAddr = kPlayerObjBase + port * 0x100;
            const uint32_t psAddr  = kPlayerStructBase + port * 0x1000;
            WriteBE32(portBase + 0x58, objAddr);
            WriteBE32(objAddr + 0x84, psAddr);
            WriteBE32(psAddr + 0x44, 1); // facing right
        }
        else
        {
            WriteBE8(portBase + 0x02, 2); // empty
        }
    }
}

struct ParsedRemixChunk
{
    uint8_t  kind;
    uint8_t  captureSource;
    uint8_t  reserved[2];
    uint32_t totalCount;
    uint32_t offset;
    uint32_t data[64];
};

struct ParsedStateFrame
{
    int32_t  frame;
    uint8_t  port;
    uint16_t hitstunCounter;
};

struct ParsedRmgr
{
    uint16_t familyVersion = 0;
    std::map<uint8_t, uint16_t> eventSizes;
    std::vector<uint8_t> eventOrder;
    uint32_t sceneFrameCounter = 0;
    uint64_t itemToggles = 0;
    uint8_t  sceneSeedValid = 0;
    int32_t  sceneSeed = 0;
    std::vector<ParsedRemixChunk> remixChunks;
    std::vector<ParsedStateFrame> stateFrames;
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
    CHECK(f.is_open());
    std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(raw.size() >= 136);
    CHECK(std::memcmp(raw.data(), "RMGR", 4) == 0);
    CHECK(raw[4] == 6);

    ParsedRmgr out{};
    out.familyVersion = ReadLE<uint16_t>(raw.data() + 0x05);

    const uint32_t ulen = ReadLE<uint32_t>(raw.data() + 0x80);
    const uint32_t clen = ReadLE<uint32_t>(raw.data() + 0x84);
    CHECK(raw.size() == 136u + clen);

    std::vector<uint8_t> ev(ulen);
    uLongf destLen = ulen;
    CHECK(uncompress(ev.data(), &destLen, raw.data() + 136, clen) == Z_OK);
    CHECK(destLen == ulen);

    size_t pos = 0;
    CHECK(ev[pos++] == 0x01);
    const uint8_t count = ev[pos++];
    for (uint8_t i = 0; i < count; i++)
    {
        const uint8_t code = ev[pos++];
        const uint16_t sz  = ReadLE<uint16_t>(ev.data() + pos);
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
        if (code == 0x08) // MatchSettings
        {
            CHECK(sz == 99);
            out.sceneSeed         = ReadLE<int32_t>(p + 0x4C);
            out.sceneSeedValid    = p[0x50];
            out.sceneFrameCounter = ReadLE<uint32_t>(p + 0x57);
            out.itemToggles       = ReadLE<uint64_t>(p + 0x5B);
        }
        else if (code == 0x0F) // RemixSettings
        {
            CHECK(sz == 268);
            ParsedRemixChunk c{};
            c.kind          = p[0x00];
            c.captureSource = p[0x01];
            std::memcpy(c.reserved, p + 0x02, 2);
            c.totalCount = ReadLE<uint32_t>(p + 0x04);
            c.offset     = ReadLE<uint32_t>(p + 0x08);
            std::memcpy(c.data, p + 0x0C, sizeof(c.data));
            out.remixChunks.push_back(c);
        }
        else if (code == 0x04) // StateFrame
        {
            ParsedStateFrame sf{};
            sf.frame          = ReadLE<int32_t>(p + 0x00);
            sf.port           = p[0x04];
            sf.hitstunCounter = ReadLE<uint16_t>(p + 0x24);
            out.stateFrames.push_back(sf);
        }
        pos += sz;
    }
    return out;
}

std::map<uint8_t, std::vector<uint32_t>> ReconstructRemixSettings(
    const std::vector<ParsedRemixChunk>& chunks,
    uint8_t expectedCaptureSource = 0)
{
    std::map<uint8_t, std::vector<uint32_t>> out;
    std::map<uint8_t, uint32_t> chunkCount;
    std::map<uint8_t, uint32_t> expectedTotal;

    for (const auto& c : chunks)
    {
        CHECK(c.captureSource == expectedCaptureSource);
        CHECK(c.reserved[0] == 0 && c.reserved[1] == 0);
        CHECK((c.offset % 64u) == 0u);
        const uint32_t idx = chunkCount[c.kind];
        CHECK(c.offset == idx * 64u);

        if (idx == 0)
        {
            expectedTotal[c.kind] = c.totalCount;
            out[c.kind].resize(c.totalCount);
        }
        else
        {
            CHECK(expectedTotal[c.kind] == c.totalCount);
        }

        if (c.totalCount == 0)
        {
            CHECK(idx == 0);
            for (size_t i = 0; i < 64; i++)
            {
                CHECK(c.data[i] == 0);
            }
        }
        else
        {
            const size_t remaining = c.totalCount - c.offset;
            const size_t copyLen   = remaining < 64u ? remaining : 64u;
            for (size_t i = 0; i < copyLen; i++)
            {
                out[c.kind][c.offset + i] = c.data[i];
            }
            for (size_t i = copyLen; i < 64; i++)
            {
                CHECK(c.data[i] == 0);
            }
        }
        chunkCount[c.kind] = idx + 1;
    }

    for (const auto& [kind, total] : expectedTotal)
    {
        const uint32_t expectedChunks = (total == 0) ? 1u : ((total + 63u) / 64u);
        CHECK(chunkCount[kind] == expectedChunks);
    }
    return out;
}

// Helper: build a chain of Menu.entry nodes starting at `poolCursor` and return head.
uint32_t BuildToggleList(uint32_t& poolCursor, const std::vector<std::pair<uint32_t, uint32_t>>& typeAndVal)
{
    uint32_t head = 0;
    uint32_t prev = 0;
    for (const auto& [type, val] : typeAndVal)
    {
        const uint32_t node = poolCursor;
        poolCursor += 0x20;
        WriteBE32(node + 0x00, type);
        WriteBE32(node + 0x04, val);
        WriteBE32(node + 0x1C, 0);
        if (head == 0)
        {
            head = node;
        }
        if (prev != 0)
        {
            WriteBE32(prev + 0x1C, node);
        }
        prev = node;
    }
    return head;
}

void RunShortMatch(const std::filesystem::path& outBase, const RegionFixtureAddrs& r,
                   bool doScreenSwitch, uint32_t switchFrameCounter, uint32_t postSwitchFrameCounter,
                   void (*postSwitchMutator)(void) = nullptr)
{
    Replay::SetEnabledOverride(true);
    Replay::SetOutputPathOverride(outBase.string());
    Replay::OnEmulationStart();

    if (doScreenSwitch)
    {
        WriteBE8(r.currentScreen, 0x10); // CSS
        WriteBE32(r.rngSeed, 100);
        WriteBE32(kGlobalFrameCounter, switchFrameCounter - 1);
        Replay::OnFrame();

        // Screen switches to 0x16 before fighters spawn (game_status not yet 0/1 or still valid=false)
        WriteBE8(r.currentScreen, ReplayMemory::kVsBattleScreenId);
        WriteBE32(kGlobalFrameCounter, switchFrameCounter);
        WriteBE8(kMatchInfoAddr + 0x11, 4); // pre-open status so switch happens before OpenNewFile
        Replay::OnFrame();

        if (postSwitchMutator != nullptr)
        {
            postSwitchMutator();
        }
    }
    else
    {
        WriteBE8(r.currentScreen, ReplayMemory::kVsBattleScreenId);
    }

    // Advance frame counter between switch and OpenNewFile (like real ~23 VI stage load)
    WriteBE32(kGlobalFrameCounter, postSwitchFrameCounter);
    WriteBE8(kMatchInfoAddr + 0x11, 0); // countdown
    Replay::OnFrame();
    WriteBE8(kMatchInfoAddr + 0x11, 1); // GO
    Replay::OnFrame();
    WriteBE8(kMatchInfoAddr + 0x11, 5); // match end
    Replay::OnFrame();

    Replay::OnEmulationStop();
    Replay::FlushPendingWrites();
}
} // namespace

int main(void)
{
    std::string tmpl = (std::filesystem::temp_directory_path() / "rmgr_fv5_unit_test_XXXXXX").string();
    std::vector<char> tmplBuf(tmpl.begin(), tmpl.end());
    tmplBuf.push_back('\0');
    char* created = ::mkdtemp(tmplBuf.data());
    CHECK(created != nullptr);
    const std::filesystem::path tmpDir(created);

    // -----------------------------------------------------------------------
    // Test 1: Full Smash Remix 2.0.1 capture (531 kind 0 + 76 kind 1 + 22
    // kind 2 + sceneFrameCounter at 0x16 switch + event ordering)
    // -----------------------------------------------------------------------
    {
        ClearRdram();
        g_GoodName = "SmashRemix2.0.1";
        SetupBasicMatchRdram(kNaFixture);

        // Build 5 lists totaling 531 live entries, interspersed with TITLE(0)
        // and INPUT(11) entries that must be skipped.
        const std::array<size_t, 5> listSizes = {32, 31, 301, 153, 14}; // sum = 531
        std::vector<uint32_t> expectedKind0;
        uint32_t poolCursor = 0x80600000;
        uint32_t seq = 1;
        for (size_t i = 0; i < 5; i++)
        {
            std::vector<std::pair<uint32_t, uint32_t>> entries;
            entries.push_back({0u, 0xDEAD0000u + static_cast<uint32_t>(i)}); // TITLE -> skipped
            for (size_t k = 0; k < listSizes[i]; k++)
            {
                const uint32_t val = (seq * 13u) ^ static_cast<uint32_t>(i << 16);
                entries.push_back({1u, val});
                expectedKind0.push_back(val);
                if (k == 3)
                {
                    entries.push_back({11u, 0xBEEF0000u + static_cast<uint32_t>(i)}); // INPUT -> skipped
                }
                seq++;
            }
            const uint32_t head = BuildToggleList(poolCursor, entries);
            WriteBE32(kBlockHeadTableAddr + static_cast<uint32_t>(i) * 4u, head);
        }
        CHECK(expectedKind0.size() == 531);

        // Populate all 19 CSS Panel Menu u32[4] arrays (including Damage=999 > u8)
        std::vector<uint32_t> expectedKind1;
        for (size_t item = 0; item < kCssPanelAddrs.size(); item++)
        {
            for (uint32_t port = 0; port < 4; port++)
            {
                const uint32_t val = (item == 17) ? (900u + port * 33u) : static_cast<uint32_t>(item * 10u + port + 1u);
                WriteBE32(kCssPanelAddrs[item] + port * 4u, val);
                expectedKind1.push_back(val);
            }
        }
        CHECK(expectedKind1.size() == 76);

        // Populate all 22 kind 2 globals (including u8 StockMode arrays)
        WriteBE32(0x80444970, 0x000000F7u); // 0: sramRevision
        WriteBE32(0x804F7568, 3u);          // 1: vsModeFlag (KOTH)
        WriteBE32(0x804F7F58, 1u);          // 2: twelveCbFlag
        WriteBE32(0x80502304, 45u);         // 3: kothTime
        WriteBE32(0x80502308, 1u);          // 4: kothTeams
        WriteBE32(0x8050CE6C, 250u);        // 5: staminaTotalHp
        WriteBE8(0x8050CD50, 0xFFu);        // 6..9: stockModeStockCount[0..3]
        WriteBE8(0x8050CD51, 0x05u);
        WriteBE8(0x8050CD52, 0xFEu);
        WriteBE8(0x8050CD53, 0x03u);
        WriteBE8(0x8050CD54, 0x02u);        // 10..13: stockModePreviousStockCount[0..3]
        WriteBE8(0x8050CD55, 0xFFu);
        WriteBE8(0x8050CD56, 0x01u);
        WriteBE8(0x8050CD57, 0x04u);
        WriteBE32(0x804FD228, 5u);          // 14: tagTeamStocks
        WriteBE32(0x80503804, 1u);          // 15: smashketballType
        WriteBE32(0x80503808, 1u);          // 16: smashketballSpawnGolden
        WriteBE32(0x8050380C, 15u);         // 17: smashketballWinningScore
        WriteBE32(0x80504760, 4u);          // 18: tugOfWarStocks
        WriteBE32(0x80504764, 1u);          // 19: tugOfWarTeams
        WriteBE32(0x80504788, 1u);          // 20: tugOfWarIs1v1
        WriteBE32(0x8048B174, 0u);          // 21: isSaltyRunback (keep 0 so match doesn't trigger runback end)

        // Populate low 32b (*MATCH_INFO_PTR + 0x0C) and high 32b (Remix 0x8044571C) item toggles
        WriteBE32(kMatchInfoAddr + 0x0C, 0x000F1234u);
        WriteBE32(0x8044571C, 0x00000001u);

        const std::vector<uint32_t> expectedKind2 = {
            0x00F7u, 3u, 1u, 45u, 1u, 250u,
            0xFFu, 0x05u, 0xFEu, 0x03u,
            0x02u, 0xFFu, 0x01u, 0x04u,
            5u, 1u, 1u, 15u, 4u, 1u, 1u, 0u
        };

        // Mutate previous_stock_count_table[1] (simulating StockMode.set_initial_stock_count_
        // running during VS battle init between 0x16 and file open), a CSS panel entry, and a
        // toggle after the 0x16 switch; the recorded RemixSettings must preserve the 0x16 snapshot.
        auto mutateBetweenSwitchAndOpen = [](void) {
            WriteBE8(0x8050CD55, 0x04u);        // previous_stock_count_table[1]: 0xFF -> 0x04
            WriteBE32(kCssPanelAddrs[0], 99u);  // Shield[0]
            WriteBE32(0x80600020 + 0x04, 0xCAFEBABEu); // first live toggle value
        };
        RunShortMatch(tmpDir / "remix_full.rmgr", kNaFixture, /*doScreenSwitch=*/true, 707u, 730u,
                      mutateBetweenSwitchAndOpen);

        const ParsedRmgr rm = ParseRmgr(tmpDir / "remix_full-1.rmgr");
        CHECK(rm.familyVersion == 5);
        CHECK(rm.eventSizes.at(0x08) == 99);
        CHECK(rm.eventSizes.at(0x0F) == 268);
        CHECK(rm.sceneSeedValid == 1);
        CHECK(rm.sceneFrameCounter == 707u);
        CHECK(rm.itemToggles == 0x00000001000F1234ull);

        // RemixSettings must appear immediately after MatchSettings (0x08) and
        // before the first InputFrame (0x03).
        size_t msIdx = 0;
        while (msIdx < rm.eventOrder.size() && rm.eventOrder[msIdx] != 0x08) msIdx++;
        CHECK(msIdx < rm.eventOrder.size());
        CHECK(rm.remixChunks.size() == 9u + 2u + 1u); // 9 (531) + 2 (76) + 1 (22) = 12 chunks
        for (size_t i = 0; i < 12; i++)
        {
            CHECK(rm.eventOrder[msIdx + 1 + i] == 0x0F);
        }
        CHECK(rm.eventOrder[msIdx + 13] == 0x03);

        const auto reconstructed = ReconstructRemixSettings(rm.remixChunks);
        CHECK(reconstructed.size() == 3);
        CHECK(reconstructed.at(0) == expectedKind0);
        CHECK(reconstructed.at(1) == expectedKind1);
        CHECK(reconstructed.at(2) == expectedKind2);
    }

    // -----------------------------------------------------------------------
    // Test 2: kind 0 chunk boundaries (0, 64, 128), invalid pointer stop,
    // and cycle guard (<= 4096 walked nodes)
    // -----------------------------------------------------------------------
    {
        g_GoodName = "SmashRemix2.0.1";

        // 2a: totalCount == 0 emits exactly one all-zero chunk
        ClearRdram();
        SetupBasicMatchRdram(kNaFixture);
        RunShortMatch(tmpDir / "remix_zero.rmgr", kNaFixture, true, 100u, 110u);
        const ParsedRmgr rm0 = ParseRmgr(tmpDir / "remix_zero-1.rmgr");
        const auto rec0 = ReconstructRemixSettings(rm0.remixChunks);
        CHECK(rec0.at(0).empty());
        // Total chunks: 1 (kind 0 empty) + 2 (kind 1) + 1 (kind 2) = 4
        CHECK(rm0.remixChunks.size() == 4);
        CHECK(rm0.remixChunks[0].kind == 0 && rm0.remixChunks[0].totalCount == 0 && rm0.remixChunks[0].offset == 0);

        // 2b: exact 64 elements -> 1 chunk, exact 128 elements -> 2 chunks
        for (size_t exactCount : {size_t{64}, size_t{128}})
        {
            ClearRdram();
            SetupBasicMatchRdram(kNaFixture);
            std::vector<std::pair<uint32_t, uint32_t>> entries;
            std::vector<uint32_t> expected;
            for (size_t i = 0; i < exactCount; i++)
            {
                entries.push_back({1u, static_cast<uint32_t>(i + 1000u)});
                expected.push_back(static_cast<uint32_t>(i + 1000u));
            }
            uint32_t cursor = 0x80600000;
            WriteBE32(kBlockHeadTableAddr, BuildToggleList(cursor, entries));
            const std::string name = "remix_exact_" + std::to_string(exactCount) + ".rmgr";
            RunShortMatch(tmpDir / name, kNaFixture, true, 200u, 210u);
            const ParsedRmgr rm = ParseRmgr(tmpDir / ("remix_exact_" + std::to_string(exactCount) + "-1.rmgr"));
            const auto rec = ReconstructRemixSettings(rm.remixChunks);
            CHECK(rec.at(0) == expected);
            size_t kind0Chunks = 0;
            for (const auto& c : rm.remixChunks) if (c.kind == 0) kind0Chunks++;
            CHECK(kind0Chunks == exactCount / 64u);
        }

        // 2c: self-cycle hitting 4096 walked nodes and invalid pointers
        // (unaligned / out-of-range) both log a warning and mark kind 0 invalid
        // (returning empty -> emitted as totalCount == 0, one all-zero chunk)
        ClearRdram();
        ReplayMemory::SetRomVariant(ReplayMemory::RomVariant::Remix);
        WriteBE32(kBlockHeadTableAddr + 0, 0x80600000u);
        WriteBE32(0x80600000u + 0x00, 1u);
        WriteBE32(0x80600000u + 0x04, 42u);
        WriteBE32(0x80600000u + 0x1C, 0x80600000u); // self-loop cycle
        int warnBefore = g_WarningCount;
        const std::vector<uint32_t> cyclic = ReplayMemory::ReadRemixTogglesList();
        CHECK(cyclic.empty());
        CHECK(g_WarningCount == warnBefore + 1);

        for (uint32_t badPtr : {0x80600002u, 0x807FFFE4u, 0x7FFFFFE0u})
        {
            ClearRdram();
            ReplayMemory::SetRomVariant(ReplayMemory::RomVariant::Remix);
            WriteBE32(kBlockHeadTableAddr + 0, badPtr);
            WriteBE32(kBlockHeadTableAddr + 12, 0x80600100u);
            WriteBE32(0x80600100u + 0x00, 1u);
            WriteBE32(0x80600100u + 0x04, 77u);
            WriteBE32(0x80600100u + 0x1C, 0u);
            warnBefore = g_WarningCount;
            const std::vector<uint32_t> bad = ReplayMemory::ReadRemixTogglesList();
            CHECK(bad.empty());
            CHECK(g_WarningCount == warnBefore + 1);
        }

        // End-to-end check: a bad pointer in any list emits kind 0 with totalCount == 0
        ClearRdram();
        SetupBasicMatchRdram(kNaFixture);
        WriteBE32(kBlockHeadTableAddr + 4, 0x80600002u); // unaligned pointer in list 1
        RunShortMatch(tmpDir / "remix_badptr.rmgr", kNaFixture, true, 300u, 310u);
        const ParsedRmgr rmBad = ParseRmgr(tmpDir / "remix_badptr-1.rmgr");
        const auto recBad = ReconstructRemixSettings(rmBad.remixChunks);
        CHECK(recBad.at(0).empty());
        CHECK(rmBad.remixChunks[0].kind == 0 && rmBad.remixChunks[0].totalCount == 0);
    }

    // -----------------------------------------------------------------------
    // Test 3: Non-Remix builds declare 0x0F (268 B), emit 0 RemixSettings
    // events, and write sceneFrameCounter == 0
    // -----------------------------------------------------------------------
    {
        struct NonRemixCase
        {
            const char* goodName;
            const char* fileTag;
            RegionFixtureAddrs addrs;
        };
        const NonRemixCase cases[] = {
            {"Super Smash Bros. (U) [!]", "vanilla_na", kNaFixture},
            {"Nintendo All-Star! Dairantou Smash Brothers (J) [!]", "vanilla_jp", kJpFixture},
            {"19XX TE 1.6", "te16", kNaFixture},
        };
        for (const auto& tc : cases)
        {
            ClearRdram();
            g_GoodName = tc.goodName;
            SetupBasicMatchRdram(tc.addrs);
            WriteBE32(kMatchInfoAddr + 0x0C, 0x000A55AAu);
            WriteBE32(0x8044571C, 0xDEADBEEFu); // must be ignored on non-Remix
            RunShortMatch(tmpDir / (std::string(tc.fileTag) + ".rmgr"), tc.addrs, true, 999u, 1020u);
            const ParsedRmgr rm = ParseRmgr(tmpDir / (std::string(tc.fileTag) + "-1.rmgr"));
            CHECK(rm.familyVersion == 5);
            CHECK(rm.eventSizes.at(0x08) == 99);
            CHECK(rm.eventSizes.at(0x0F) == 268);
            CHECK(rm.remixChunks.empty());
            CHECK(rm.sceneFrameCounter == 0u);
            CHECK(rm.itemToggles == 0x00000000000A55AAull);
        }
    }

    // -----------------------------------------------------------------------
    // Test 4: sceneFrameCounter == 0 & live-at-open RemixSettings fallback when
    // no 0x16 switch was observed, AND rollback checkpointing of both
    // sceneFrameCounter and pendingRemixSettings across the 0x16 switch
    // -----------------------------------------------------------------------
    {
        ClearRdram();
        g_GoodName = "SmashRemix2.0.1";
        SetupBasicMatchRdram(kNaFixture);
        WriteBE32(0x80444970, 0x00F7u);
        WriteBE8(0x8050CD54, 0x03u); // previous_stock_count_table[0]
        RunShortMatch(tmpDir / "remix_noswitch.rmgr", kNaFixture, /*doScreenSwitch=*/false, 888u, 999u);
        const ParsedRmgr rmNo = ParseRmgr(tmpDir / "remix_noswitch-1.rmgr");
        CHECK(rmNo.sceneSeedValid == 0);
        CHECK(rmNo.sceneFrameCounter == 0u);
        const auto recNo = ReconstructRemixSettings(rmNo.remixChunks, /*expectedCaptureSource=*/1);
        CHECK(recNo.at(2)[0] == 0x00F7u && recNo.at(2)[10] == 0x03u);

        // Rollback across the 0x16 screen switch
        ClearRdram();
        g_GoodName = "SmashRemix2.0.1";
        SetupBasicMatchRdram(kNaFixture);
        WriteBE32(0x80444970, 0x00F7u);
        uint32_t rbCursor = 0x80600000;
        WriteBE32(kBlockHeadTableAddr, BuildToggleList(rbCursor, {{1u, 111u}}));
        Replay::SetEnabledOverride(true);
        Replay::SetOutputPathOverride((tmpDir / "remix_rb_fc.rmgr").string());
        Replay::OnEmulationStart();

        // gekkoFrame 9: CSS
        WriteBE8(kNaFixture.currentScreen, 0x10);
        WriteBE32(kNaFixture.rngSeed, 500);
        WriteBE32(kGlobalFrameCounter, 499);
        Replay::OnRollbackFrame(9);

        // gekkoFrame 10 (speculative): switch to 0x16 with fc = 500, toggle = 111, prevStock[0] = 0xFF
        WriteBE8(kNaFixture.currentScreen, ReplayMemory::kVsBattleScreenId);
        WriteBE32(kGlobalFrameCounter, 500);
        WriteBE32(0x80600000 + 0x04, 111u);
        WriteBE8(0x8050CD54, 0xFFu);
        WriteBE8(kMatchInfoAddr + 0x11, 4);
        Replay::OnRollbackFrame(10);

        // Rollback to gekkoFrame 9 (CSS), then re-switch with fc = 612, toggle = 222, prevStock[0] = 0x02
        Replay::OnRollbackLoad(9);
        WriteBE8(kNaFixture.currentScreen, ReplayMemory::kVsBattleScreenId);
        WriteBE32(kGlobalFrameCounter, 612);
        WriteBE32(0x80600000 + 0x04, 222u);
        WriteBE8(0x8050CD54, 0x02u);
        WriteBE8(kMatchInfoAddr + 0x11, 4);
        Replay::OnRollbackFrame(10);

        // Post-switch mutation before OpenNewFile must NOT leak into the recorded snapshot
        WriteBE32(kGlobalFrameCounter, 635);
        WriteBE32(0x80600000 + 0x04, 999u);
        WriteBE8(0x8050CD54, 0x04u);
        WriteBE8(kMatchInfoAddr + 0x11, 0);
        Replay::OnRollbackFrame(11);
        WriteBE8(kMatchInfoAddr + 0x11, 1);
        Replay::OnRollbackFrame(12);
        WriteBE8(kMatchInfoAddr + 0x11, 5);
        Replay::OnRollbackFrame(13);
        Replay::OnRollbackConfirmed(13);
        Replay::OnEmulationStop();
        Replay::FlushPendingWrites();

        const ParsedRmgr rmRb = ParseRmgr(tmpDir / "remix_rb_fc-1.rmgr");
        CHECK(rmRb.sceneSeedValid == 1);
        CHECK(rmRb.sceneFrameCounter == 612u);
        const auto recRb = ReconstructRemixSettings(rmRb.remixChunks);
        CHECK(recRb.at(0).size() == 1u && recRb.at(0)[0] == 222u);
        CHECK(recRb.at(2)[10] == 0x02u);
    }

    // -----------------------------------------------------------------------
    // Test 5: StateFrame.hitstunCounter masking on Remix AND Vanilla JP
    // -----------------------------------------------------------------------
    {
        for (bool useJp : {false, true})
        {
            ClearRdram();
            g_GoodName = useJp ? "Nintendo All-Star! Dairantou Smash Brothers (J) [!]" : "SmashRemix2.0.1";
            const RegionFixtureAddrs& r = useJp ? kJpFixture : kNaFixture;
            SetupBasicMatchRdram(r);

            const uint32_t ps0 = kPlayerStructBase + 0 * 0x1000;
            const std::filesystem::path outBase = tmpDir / (useJp ? "hitstun_jp.rmgr" : "hitstun_remix.rmgr");

            Replay::SetEnabledOverride(true);
            Replay::SetOutputPathOverride(outBase.string());
            Replay::OnEmulationStart();

            WriteBE8(r.currentScreen, 0x10);
            Replay::OnFrame();
            WriteBE8(r.currentScreen, ReplayMemory::kVsBattleScreenId);

            // Frame 0 (GO): neither is_hitstun nor knockback set, +0xB1A has Pikachu Down-B pointer low bits 0x3480
            WriteBE8(kMatchInfoAddr + 0x11, 1);
            WriteBE32(ps0 + 0x18C, 0xFFFFFFFEu); // bit 0 = 0 (other flag bits set)
            WriteBE32(ps0 + 0x7EC, 0u);
            WriteBE16(ps0 + 0xB1A, 0x3480u);
            Replay::OnFrame();

            // Frame 1: is_hitstun bit 0 set -> must read +0xB1A (27)
            WriteBE32(ps0 + 0x18C, 0x00000001u);
            WriteBE32(ps0 + 0x7EC, 0u);
            WriteBE16(ps0 + 0xB1A, 27u);
            Replay::OnFrame();

            // Frame 2: is_hitstun cleared, wall-bounce knockback non-zero -> must read +0xB1A (14)
            WriteBE32(ps0 + 0x18C, 0u);
            WriteBE32(ps0 + 0x7EC, 0x42C80000u); // 100.0f
            WriteBE16(ps0 + 0xB1A, 14u);
            Replay::OnFrame();

            // Frame 3: back out of hitstun with stale pointer bits 0x39C0 -> must write 0
            WriteBE32(ps0 + 0x18C, 0u);
            WriteBE32(ps0 + 0x7EC, 0u);
            WriteBE16(ps0 + 0xB1A, 0x39C0u);
            Replay::OnFrame();

            WriteBE8(kMatchInfoAddr + 0x11, 5);
            Replay::OnFrame();

            Replay::OnEmulationStop();
            Replay::FlushPendingWrites();

            const ParsedRmgr rm = ParseRmgr(tmpDir / (useJp ? "hitstun_jp-1.rmgr" : "hitstun_remix-1.rmgr"));
            std::map<int32_t, uint16_t> p0Hitstun;
            for (const auto& sf : rm.stateFrames)
            {
                if (sf.port == 0)
                {
                    p0Hitstun[sf.frame] = sf.hitstunCounter;
                }
            }
            CHECK(p0Hitstun.size() == 4);
            CHECK(p0Hitstun.at(0) == 0u);
            CHECK(p0Hitstun.at(1) == 27u);
            CHECK(p0Hitstun.at(2) == 14u);
            CHECK(p0Hitstun.at(3) == 0u);
        }
    }

    std::error_code ec;
    std::filesystem::remove_all(tmpDir, ec);
    std::cout << "ALL FV5 UNIT TESTS PASSED" << std::endl;
    return 0;
}
