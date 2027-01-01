#ifndef CORE_REPLAY_MATCHPLAYBACK_HPP
#define CORE_REPLAY_MATCHPLAYBACK_HPP

#include "../Library.hpp"
#include "RdramView.hpp"
#include "Smash64Memory.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// Plays one recorded match from its .rmgr alone (docs/RMGR_SPEC.md §5.1): drives
// the menus from power-on to the VS battle screen, writes the match's settings
// and random seed over the game's there, then feeds its inputs.
//
// The game must already run with the match's ROM patches, emulator settings,
// cheats and save, with controllers in the match's ports and in ports 1 and 2.
namespace rmgk::replay::smash64
{
// 4 ports of buttons << 16 | stickX << 8 | stickY, as a controller replies.
using PlaybackInputs = std::array<std::uint32_t, 4>;

struct PlaybackPort
{
    std::uint8_t slotType = 2; // 0 human, 1 CPU, 2 empty
    std::uint8_t characterId = 0;
    std::uint8_t costumeId = 0;
    std::uint8_t team = 0;
    std::uint8_t teamColor = 0;
    std::uint8_t handicap = 0; // 0 leaves the game's
    std::uint8_t cpuLevel = 0; // 0 leaves the game's
};

struct MatchPlaybackSetup
{
    std::string goodName;
    std::uint32_t sceneSeed = 0;
    std::uint32_t sceneFrameCounter = 0; // Smash Remix only
    std::uint64_t itemToggles = 0;

    std::uint8_t stageId = 0;
    std::uint8_t gameType = 0;
    std::uint8_t timeLimitMinutes = 0;
    std::uint8_t stockCountSetting = 0;
    std::uint8_t handicapMode = 0;
    std::uint8_t damageRatio = 0;
    std::uint8_t itemFrequency = 0;
    bool teamsEnabled = false;
    bool teamAttack = false;
    std::array<PlaybackPort, 4> ports{};

    // Smash Remix only: RemixSettings kinds 0, 1 and 2.
    std::vector<std::uint32_t> remixToggles;
    std::vector<std::uint32_t> remixCssPanels;
    std::vector<std::uint32_t> remixModeGlobals;

    // One record per emulated frame: the countdown, then each frame followed by
    // its pause frames.
    std::vector<PlaybackInputs> tape;
    std::size_t countdownRecords = 0;
    // The first countdown record with a fighter in the stage. How long the game
    // takes to get there varies; from there on it doesn't.
    std::size_t anchorRecord = 0;
};

// Both calls are for the emulation thread. Call OnFrame at the end of every
// emulated frame, before a recorder samples it, and OnPoll at the first
// controller read of a frame.
class CORE_EXPORT MatchPlayback
{
  public:
    struct Poll
    {
        // Set once the match's own inputs play: the tape record in `inputs`.
        // A caller with its own copy of the tape can play that instead.
        std::optional<std::size_t> tapeRecord;
        PlaybackInputs inputs{};
    };

    // From power-on to the battle screen takes under 1000 frames.
    static constexpr std::uint32_t kMaxMenuFrames = 8000;
    // From the battle screen to the fighters entering takes a few seconds.
    static constexpr std::uint32_t kMaxLoadFrames = 1800;

    explicit MatchPlayback(MatchPlaybackSetup setup);

    void OnFrame(const RdramWriter& rdram);
    Poll OnPoll() noexcept;

    // The game is on the battle screen with the match's settings written.
    bool BattleReached() const noexcept { return this->state_ != State::Menus && !this->Failed(); }
    // Once the countdown is lined up: the first tape record played from the tape.
    std::optional<std::size_t> AlignedRecord() const noexcept { return this->alignedRecord_; }
    // The tape has run out, or the game left the battle.
    bool Finished() const noexcept { return this->finished_; }
    bool Failed() const noexcept { return this->state_ == State::Failed; }
    const std::string& Failure() const noexcept { return this->failure_; }

  private:
    enum class State : std::uint8_t { Menus, Loading, Countdown, Playing, Failed };

    void Fail(std::string reason);
    PlaybackInputs StepMenus(std::uint8_t screen) noexcept;
    bool EnterBattle(const RdramWriter& rdram);
    void WriteMatchSettings(const RdramWriter& rdram, std::uint32_t matchInfo) const noexcept;
    void LineUpCountdown(const RdramView& rdram, const MatchInfo& info) noexcept;

    MatchPlaybackSetup setup_;
    RomVariant variant_ = RomVariant::Unknown;
    State state_ = State::Menus;
    std::string failure_;
    bool finished_ = false;
    PlaybackInputs inputs_{};
    std::optional<std::uint8_t> screen_;
    std::uint32_t screenFrames_ = 0; // since the screen changed
    std::uint32_t frames_ = 0;       // in the menus, then since the battle screen
    std::size_t countdownSeen_ = 0;
    std::size_t position_ = 0;
    std::optional<std::size_t> alignedRecord_;
};
} // namespace rmgk::replay::smash64

#endif // CORE_REPLAY_MATCHPLAYBACK_HPP
