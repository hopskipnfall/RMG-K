#include "Replay/MatchPlayback.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace
{
using namespace rmgk::replay;
using namespace rmgk::replay::smash64;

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

constexpr std::uint32_t kScreen = 0x800A4AD0u;
constexpr std::uint32_t kMatchInfoPtr = 0x800A50E8u;
constexpr std::uint32_t kMatchInfo = 0x800A4D00u;
constexpr std::uint32_t kSeed = 0x8003B940u;
constexpr std::uint32_t kFighterObjects = 0x80200000u;
constexpr std::uint32_t kFighters = 0x80210000u;

struct FakeRdram
{
    std::vector<std::uint32_t> words = std::vector<std::uint32_t>(0x00800000u / 4u, 0u);

    RdramWriter Writer() { return RdramWriter(words.data(), words.size() * 4u); }
    std::uint32_t U32(std::uint32_t address) { return *Writer().View().ReadU32(address); }
    std::uint32_t U8(std::uint32_t address) { return *Writer().View().ReadU8(address); }
    void Screen(std::uint8_t screen) { Writer().WriteU8(kScreen, screen); }
    void Status(std::uint8_t status) { Writer().WriteU8(kMatchInfo + layout::kMiGameStatus, status); }

    // A fighter for `port` in `action`.
    void Fighter(std::uint32_t port, std::uint32_t action)
    {
        const std::uint32_t object = kFighterObjects + port * 0x100u;
        const std::uint32_t fighter = kFighters + port * 0x1000u;
        Writer().WriteU32(
            kMatchInfo + layout::kMiPortBase + port * layout::kMiPortStride + layout::kPortPlayerObject, object);
        Writer().WriteU32(object + 0x84u, fighter);
        Writer().WriteU32(fighter + 0x24u, action);
    }
};

MatchPlaybackSetup MakeSetup(const char* goodName = "Super Smash Bros. (U) [!]")
{
    MatchPlaybackSetup s;
    s.goodName = goodName;
    s.sceneSeed = 0x12345678u;
    s.itemToggles = 0x0000000100000003u;
    s.stageId = 6;
    s.gameType = 3;
    s.stockCountSetting = 3;
    s.ports[0] = {0, 1, 2, 0, 0, 9, 0};
    s.ports[1] = {1, 5, 1, 1, 4, 0, 7};
    for (std::uint32_t i = 0; i < 8; ++i)
    {
        s.tape.push_back({100u + i, 200u + i, 0u, 0u});
    }
    s.countdownRecords = 5;
    s.anchorRecord = 2;
    return s;
}

// The game sitting on stage select, with its match settings in place.
void Prepare(FakeRdram& ram)
{
    ram.Writer().WriteU32(kMatchInfoPtr, kMatchInfo);
    ram.Screen(0x15);
}

void TestMenus()
{
    FakeRdram ram;
    MatchPlayback playback(MakeSetup());
    ram.Screen(0x01); // title
    int pressed = -1;
    for (int frame = 0; frame < 80 && pressed < 0; ++frame)
    {
        playback.OnFrame(ram.Writer());
        const auto poll = playback.OnPoll();
        CHECK(!poll.tapeRecord);
        if (poll.inputs[0] == 0x10000000u) { pressed = frame; }
    }
    CHECK(pressed == 60);
    CHECK(!playback.BattleReached());

    // mode select: down, then A
    ram.Screen(0x07);
    for (int frame = 0; frame <= 50; ++frame)
    {
        playback.OnFrame(ram.Writer());
        if (frame == 35) { CHECK(playback.OnPoll().inputs[0] == 0x000000B0u); }
    }
    CHECK(playback.OnPoll().inputs[0] == 0x80000000u);
}

void TestNeverReachingTheBattle()
{
    FakeRdram ram;
    MatchPlayback playback(MakeSetup());
    ram.Screen(0x01);
    for (std::uint32_t frame = 0; frame < MatchPlayback::kMaxMenuFrames; ++frame)
    {
        CHECK(!playback.Failed());
        playback.OnFrame(ram.Writer());
    }
    CHECK(playback.Failed());
    CHECK(!playback.Failure().empty());
    CHECK(playback.OnPoll().inputs[0] == 0u);
}

void TestWholeMatch()
{
    FakeRdram ram;
    Prepare(ram);
    MatchPlayback playback(MakeSetup());
    playback.OnFrame(ram.Writer());
    ram.Screen(0x16);
    ram.Status(5); // the settings left from the last match
    playback.OnFrame(ram.Writer());

    CHECK(playback.BattleReached());
    CHECK(playback.OnPoll().inputs[0] == 100u); // held while the battle loads
    CHECK(ram.U32(kSeed) == 0x12345678u);
    CHECK(ram.U8(kMatchInfo + layout::kMiStageId) == 6u);
    CHECK(ram.U8(kMatchInfo + layout::kMiHumanCount) == 1u);
    CHECK(ram.U8(kMatchInfo + layout::kMiCpuCount) == 1u);
    CHECK(ram.U32(kMatchInfo + layout::kMiItemToggles) == 3u);
    const std::uint32_t port2 = kMatchInfo + layout::kMiPortBase + layout::kMiPortStride;
    CHECK(ram.U8(port2 + layout::kPortCharacterId) == 5u);
    CHECK(ram.U8(port2 + layout::kPortCpuLevel) == 7u);
    CHECK(ram.U8(port2 + layout::kPortTag) == 4u);
    CHECK(ram.U8(kMatchInfo + layout::kMiPortBase + layout::kPortHandicap) == 9u);
    // an empty port only gets its slot type
    CHECK(ram.U8(kMatchInfo + layout::kMiPortBase + 2u * layout::kMiPortStride + layout::kPortSlotType) == 2u);

    // the battle's setup rewrites a setting; it's written again at the countdown
    ram.Writer().WriteU8(kMatchInfo + layout::kMiStageId, 0);
    ram.Status(0);
    playback.OnFrame(ram.Writer()); // no fighters yet
    CHECK(ram.U8(kMatchInfo + layout::kMiStageId) == 6u);
    CHECK(playback.OnPoll().inputs[0] == 0u);

    ram.Fighter(0, 5);
    ram.Fighter(1, 5);
    playback.OnFrame(ram.Writer());
    CHECK(playback.OnPoll().inputs[0] == 101u);
    playback.OnFrame(ram.Writer());
    CHECK(playback.OnPoll().inputs[0] == 102u);
    CHECK(!playback.AlignedRecord());

    ram.Fighter(1, 6); // the game's countdown ran longer than this; carry on after the anchor
    playback.OnFrame(ram.Writer());
    CHECK(playback.AlignedRecord() == std::optional<std::size_t>{3});
    for (std::size_t record = 3; record < 8; ++record)
    {
        const auto poll = playback.OnPoll();
        CHECK(poll.tapeRecord == std::optional<std::size_t>{record});
        CHECK(poll.inputs[1] == 200u + record);
        playback.OnFrame(ram.Writer());
    }
    CHECK(!playback.Finished());
    CHECK(!playback.OnPoll().tapeRecord);
    CHECK(playback.Finished());
    CHECK(!playback.Failed());
}

void TestBadPointerWritesNothing()
{
    FakeRdram ram;
    ram.Screen(0x15);
    MatchPlayback playback(MakeSetup());
    playback.OnFrame(ram.Writer());
    ram.Screen(0x16);
    const auto before = ram.words;
    playback.OnFrame(ram.Writer());
    CHECK(playback.Failed());
    CHECK(ram.words == before);
}

constexpr std::uint32_t kToggleHeads = 0x80469DECu;
constexpr std::uint32_t kToggleNode = 0x80300000u;
constexpr std::uint32_t kSramRevision = 0x80444970u;

MatchPlaybackSetup MakeRemixSetup()
{
    MatchPlaybackSetup s = MakeSetup("SmashRemix2.0.1");
    s.sceneFrameCounter = 77;
    s.remixToggles = {4};
    s.remixCssPanels.assign(76, 1);
    s.remixModeGlobals.assign(22, 2);
    s.remixModeGlobals[0] = 0xABCDu;
    return s;
}

void PrepareRemix(FakeRdram& ram)
{
    Prepare(ram);
    ram.Writer().WriteU32(kSramRevision, 0xABCDu);
    ram.Writer().WriteU32(kToggleHeads, kToggleNode);
    ram.Writer().WriteU32(kToggleNode, 1u); // a setting
}

void TestRemix()
{
    FakeRdram ram;
    PrepareRemix(ram);
    MatchPlayback playback(MakeRemixSetup());
    playback.OnFrame(ram.Writer());
    ram.Screen(0x16);
    playback.OnFrame(ram.Writer());
    CHECK(!playback.Failed());
    CHECK(ram.U32(kToggleNode + 4u) == 4u);
    CHECK(ram.U32(0x8003CB30u) == 77u);
    CHECK(ram.U32(0x804E0808u + 12u) == 1u); // Shield, port 4
    CHECK(ram.U8(0x8050CD50u) == 2u);        // a StockMode byte
    CHECK(ram.U32(0x8044571Cu) == 1u);       // the extended item toggles
    CHECK(ram.U32(kSramRevision) == 0xABCDu);
}

void TestRemixMismatchWritesNothing()
{
    for (const bool wrongRevision : {false, true})
    {
        FakeRdram ram;
        PrepareRemix(ram);
        MatchPlaybackSetup setup = MakeRemixSetup();
        if (wrongRevision) { setup.remixModeGlobals[0] = 1; }
        else { setup.remixToggles = {4, 4}; }
        MatchPlayback playback(setup);
        playback.OnFrame(ram.Writer());
        ram.Screen(0x16);
        const auto before = ram.words;
        playback.OnFrame(ram.Writer());
        CHECK(playback.Failed());
        CHECK(ram.words == before);
    }
}
} // namespace

int main()
{
    TestMenus();
    TestNeverReachingTheBattle();
    TestWholeMatch();
    TestBadPointerWritesNothing();
    TestRemix();
    TestRemixMismatchWritesNothing();

    if (g_Failures != 0)
    {
        std::fprintf(stderr, "%d failure(s)\n", g_Failures);
        return 1;
    }
    std::printf("match playback tests passed\n");
    return 0;
}
