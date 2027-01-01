#include "Replay/MatchPlayback.hpp"

#include "Replay/Smash64RemixMemory.hpp"

#include <algorithm>
#include <utility>

namespace rmgk::replay::smash64
{
namespace
{
using namespace layout;

// SCKind screen ids, the same in every supported build.
constexpr std::uint8_t kScreenTitle = 0x01u;
constexpr std::uint8_t kScreenModeSelect = 0x07u;
constexpr std::uint8_t kScreenVsMode = 0x09u;
constexpr std::uint8_t kScreenVsCharacters = 0x10u;
constexpr std::uint8_t kScreenStageSelect = 0x15u;
constexpr std::uint8_t kScreenStartup = 0x17u;
constexpr std::uint8_t kScreenFirstIntro = 0x1Bu;

constexpr std::uint16_t kButtonA = 0x8000u;
constexpr std::uint16_t kButtonStart = 0x1000u;

// An action state of a fighter that hasn't entered the stage yet.
constexpr std::uint16_t kActionEntryNull = 5u;

constexpr std::uint32_t Pad(std::uint16_t buttons, std::int8_t stickY = 0) noexcept
{
    return static_cast<std::uint32_t>(buttons) << 16 | static_cast<std::uint8_t>(stickY);
}
} // namespace

MatchPlayback::MatchPlayback(MatchPlaybackSetup setup) : setup_(std::move(setup))
{
    this->variant_ = ResolveRomVariant(this->setup_.goodName);
    if (this->variant_ == RomVariant::Unknown)
    {
        this->Fail("this game's matches can't be played");
    }
    else if (this->setup_.anchorRecord >= this->setup_.countdownRecords ||
             this->setup_.countdownRecords > this->setup_.tape.size())
    {
        this->Fail("the replay's countdown is damaged");
    }
}

void MatchPlayback::Fail(std::string reason)
{
    this->state_ = State::Failed;
    this->failure_ = std::move(reason);
    this->inputs_ = {};
}

// Presses what gets past each screen, timed by how long it has been up, so
// that it works however long the game takes to get to a screen. The settings
// chosen here don't matter: they're overwritten at the battle.
PlaybackInputs MatchPlayback::StepMenus(std::uint8_t screen) noexcept
{
    const std::uint32_t t = this->screenFrames_;
    // pressed for 3 frames out of every `period`
    const auto every = [t](std::uint32_t period) { return t % period < 3u; };
    const auto during = [t](std::uint32_t from, std::uint32_t to) { return t >= from && t < to; };

    PlaybackInputs pads{};
    if (screen >= kScreenFirstIntro || screen == kScreenStartup)
    {
        if (t >= 30u && every(20u)) { pads[0] = Pad(kButtonStart); }
    }
    else if (screen == kScreenTitle)
    {
        if (during(60u, 63u) || (t > 90u && every(30u))) { pads[0] = Pad(kButtonStart); }
    }
    else if (screen == kScreenModeSelect)
    {
        // down from 1P Mode to VS Mode
        if (during(35u, 39u)) { pads[0] = Pad(0, -80); }
        else if (during(50u, 53u) || (t > 80u && every(30u))) { pads[0] = Pad(kButtonA); }
    }
    else if (screen == kScreenVsMode)
    {
        if (during(35u, 38u) || (t > 70u && every(30u))) { pads[0] = Pad(kButtonA); }
    }
    else if (screen == kScreenVsCharacters)
    {
        // players 1 and 2 pick up their tokens, move up to the portraits and drop them.
        // Vanilla J and Remix 1.5.2 ignore presses for longer than the others.
        if (during(80u, 83u)) { pads[0] = Pad(kButtonA); }
        if (during(90u, 93u)) { pads[1] = Pad(kButtonA); }
        if (during(105u, 135u)) { pads[0] = pads[1] = Pad(0, 70); }
        if (during(150u, 153u)) { pads[0] = pads[1] = Pad(kButtonA); }
        if (during(190u, 193u) || (t > 220u && every(30u))) { pads[0] = Pad(kButtonStart); }
    }
    else if (screen == kScreenStageSelect)
    {
        if (during(47u, 50u) || (t > 77u && every(30u))) { pads[0] = Pad(kButtonA); }
    }
    return pads;
}

void MatchPlayback::OnFrame(const RdramWriter& rdram)
{
    if (this->Failed() || this->finished_)
    {
        return;
    }

    const auto screen = ReadCurrentScreen(rdram.View(), this->variant_);
    const bool changed = screen && this->screen_ != screen;
    // a switch needs a screen before it
    const bool switchedToBattle = changed && this->screen_ && *screen == kVsBattleScreenId;
    if (screen)
    {
        this->screenFrames_ = changed ? 0u : this->screenFrames_ + 1u;
        this->screen_ = screen;
    }

    ++this->frames_;
    if (this->state_ == State::Menus)
    {
        if (switchedToBattle)
        {
            // the countdown starts before it can be seen to: held from here, its
            // first inputs are the recorded ones
            this->inputs_ = this->setup_.tape.front();
            if (this->EnterBattle(rdram))
            {
                this->state_ = State::Loading;
                this->frames_ = 0;
            }
            return;
        }
        this->inputs_ = screen ? this->StepMenus(*screen) : PlaybackInputs{};
        if (this->frames_ >= kMaxMenuFrames)
        {
            this->Fail("the game didn't get to the battle");
        }
        return;
    }

    if (screen && *screen != kVsBattleScreenId)
    {
        if (this->state_ == State::Playing)
        {
            this->finished_ = true;
        }
        else
        {
            this->Fail("the game left the battle before it began");
        }
        return;
    }
    if (this->state_ == State::Playing)
    {
        return;
    }

    const auto info = ReadMatchInfo(rdram.View(), this->variant_);
    if (info && this->state_ == State::Loading && info->gameStatus <= 1u)
    {
        // the battle's setup can rewrite what was written at the switch
        this->WriteMatchSettings(rdram, info->matchInfoPtr);
        this->state_ = State::Countdown;
    }
    if (info && this->state_ == State::Countdown)
    {
        this->LineUpCountdown(rdram.View(), *info);
    }
    if (this->frames_ >= kMaxLoadFrames && (this->state_ == State::Loading || this->state_ == State::Countdown))
    {
        this->Fail("the match's countdown didn't start");
    }
}

// On the frame the screen becomes the battle, before the stage is set up.
// Everything is checked before anything is written.
bool MatchPlayback::EnterBattle(const RdramWriter& rdram)
{
    const RomVariant variant = this->variant_;
    const auto info = ReadMatchInfo(rdram.View(), variant);
    const auto seedAddress = RngSeedAddress(variant);
    bool valid = info && seedAddress && rdram.View().ReadU32(*seedAddress);
    for (int port = 0; valid && port < 4; ++port)
    {
        valid = ReadPortMatchInfo(rdram.View(), info->matchInfoPtr, port).has_value();
    }
    if (!valid)
    {
        this->Fail("the game's match settings couldn't be found");
        return false;
    }

    std::vector<std::uint32_t> toggles;
    std::array<std::uint32_t, kRemixCssPanelElementCount> panels{};
    std::array<RemixGlobal, kRemixModeGlobalCount> globals{};
    if (IsRemix(variant))
    {
        toggles.resize(kRemixToggleWalkBufferSize);
        const auto walk = ReadRemixToggleAddresses(rdram.View(), variant, toggles);
        toggles.resize(walk.count);
        panels = *RemixCssPanelAddresses(variant);
        globals = *RemixModeGlobalAddresses(variant);
        const auto revision = rdram.View().ReadU32(globals[0].address);
        if (walk.status != ToggleWalkStatus::Ok || toggles.size() != this->setup_.remixToggles.size() ||
            this->setup_.remixCssPanels.size() != panels.size() ||
            this->setup_.remixModeGlobals.size() != globals.size() ||
            !revision || *revision != this->setup_.remixModeGlobals[0])
        {
            this->Fail("the replay's Smash Remix settings don't fit this ROM");
            return false;
        }
    }

    rdram.WriteU32(*seedAddress, this->setup_.sceneSeed);
    if (IsRemix(variant))
    {
        rdram.WriteU32(kRemixFrameCounterAddress, this->setup_.sceneFrameCounter);
        for (std::size_t i = 0; i < toggles.size(); ++i)
        {
            rdram.WriteU32(toggles[i], this->setup_.remixToggles[i]);
        }
        for (std::size_t i = 0; i < panels.size(); ++i)
        {
            rdram.WriteU32(panels[i], this->setup_.remixCssPanels[i]);
        }
        // index 0 is the SRAM revision, checked above
        for (std::size_t i = 1; i < globals.size(); ++i)
        {
            const std::uint32_t value = this->setup_.remixModeGlobals[i];
            if (globals[i].address == 0u) { continue; }
            if (globals[i].bytes == 1u) { rdram.WriteU8(globals[i].address, static_cast<std::uint8_t>(value)); }
            else { rdram.WriteU32(globals[i].address, value); }
        }
    }
    this->WriteMatchSettings(rdram, info->matchInfoPtr);
    return true;
}

void MatchPlayback::WriteMatchSettings(const RdramWriter& rdram, std::uint32_t matchInfo) const noexcept
{
    const MatchPlaybackSetup& s = this->setup_;
    rdram.WriteU8(matchInfo + kMiStageId, s.stageId);
    rdram.WriteU8(matchInfo + kMiTeamsEnabled, s.teamsEnabled ? 1u : 0u);
    rdram.WriteU8(matchInfo + kMiGameType, s.gameType);
    rdram.WriteU8(matchInfo + kMiTimeLimit, s.timeLimitMinutes);
    rdram.WriteU8(matchInfo + kMiStockCount, s.stockCountSetting);
    rdram.WriteU8(matchInfo + kMiHandicapMode, s.handicapMode);
    rdram.WriteU8(matchInfo + kMiTeamAttack, s.teamAttack ? 1u : 0u);
    rdram.WriteU8(matchInfo + kMiDamageRatio, s.damageRatio);
    rdram.WriteU8(matchInfo + kMiItemFrequency, s.itemFrequency);

    const auto count = [&s](std::uint8_t slotType) {
        return static_cast<std::uint8_t>(std::count_if(s.ports.begin(), s.ports.end(),
            [slotType](const PlaybackPort& port) { return port.slotType == slotType; }));
    };
    rdram.WriteU8(matchInfo + kMiHumanCount, count(0u));
    rdram.WriteU8(matchInfo + kMiCpuCount, count(1u));

    for (std::uint32_t i = 0; i < s.ports.size(); ++i)
    {
        const PlaybackPort& port = s.ports[i];
        const std::uint32_t base = matchInfo + kMiPortBase + i * kMiPortStride;
        rdram.WriteU8(base + kPortSlotType, port.slotType);
        // the name tag over a fighter: the player's number, or CP
        rdram.WriteU8(base + kPortTag, static_cast<std::uint8_t>(port.slotType == 0u ? i : 4u));
        if (port.slotType == 2u)
        {
            continue;
        }
        rdram.WriteU8(base + kPortCharacterId, port.characterId);
        rdram.WriteU8(base + kPortCostumeId, port.costumeId);
        // free-for-all keeps the port in team and a default pair in the team ID
        rdram.WriteU8(base + kPortTeamId,
            s.teamsEnabled ? port.team : static_cast<std::uint8_t>(i / 2u));
        rdram.WriteU8(base + kPortTeam, port.team);
        rdram.WriteU8(base + kPortTeamColor, port.teamColor);
        // files begun before the fighters spawned hold 0 for these
        if (port.cpuLevel != 0u) { rdram.WriteU8(base + kPortCpuLevel, port.cpuLevel); }
        if (port.handicap != 0u) { rdram.WriteU8(base + kPortHandicap, port.handicap); }
    }

    rdram.WriteU32(matchInfo + kMiItemToggles, static_cast<std::uint32_t>(s.itemToggles));
    if (const std::uint32_t extended = RemixExtendedItemTogglesAddress(this->variant_); extended != 0u)
    {
        rdram.WriteU32(extended, static_cast<std::uint32_t>(s.itemToggles >> 32));
    }
}

// Feeds the countdown until a fighter enters the stage, as the recorded one did
// at anchorRecord, then carries on from the record after that.
void MatchPlayback::LineUpCountdown(const RdramView& rdram, const MatchInfo& info) noexcept
{
    if (info.gameStatus != 0u)
    {
        this->Fail("the countdown couldn't be lined up with the recorded one");
        return;
    }

    bool allThere = true;
    bool entered = false;
    for (int port = 0; port < 4; ++port)
    {
        if (this->setup_.ports[static_cast<std::size_t>(port)].slotType == 2u)
        {
            continue;
        }
        const auto fighter = ReadPortPlayerState(rdram, info.matchInfoPtr, port);
        allThere = allThere && fighter.has_value();
        entered = entered || (fighter && fighter->actionStateId != kActionEntryNull);
    }

    this->inputs_ = {};
    if (!allThere)
    {
        return;
    }
    // counted from the first such frame, whose inputs were polled before it
    ++this->countdownSeen_;
    if (entered)
    {
        this->alignedRecord_ = this->setup_.anchorRecord + 1u;
        this->position_ = *this->alignedRecord_;
        this->state_ = State::Playing;
    }
    else
    {
        // a countdown that runs longer than the recorded one waits on the first frame
        this->inputs_ = this->setup_.tape[std::min({this->countdownSeen_, this->setup_.countdownRecords,
                                                    this->setup_.tape.size() - 1u})];
    }
}

MatchPlayback::Poll MatchPlayback::OnPoll() noexcept
{
    if (this->state_ != State::Playing)
    {
        return {std::nullopt, this->inputs_};
    }
    if (this->finished_ || this->position_ >= this->setup_.tape.size())
    {
        this->finished_ = true;
        return {};
    }
    const std::size_t record = this->position_++;
    return {record, this->setup_.tape[record]};
}
} // namespace rmgk::replay::smash64
