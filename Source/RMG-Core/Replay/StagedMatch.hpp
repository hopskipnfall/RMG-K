/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_REPLAY_STAGEDMATCH_HPP
#define CORE_REPLAY_STAGEDMATCH_HPP

// A match played from its .rmgr in the window (Emulation.cpp).
#include "MatchPlayback.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// A match to play from its .rmgr (see Replay/MatchPlayback.hpp): the menus are
// driven to the battle unseen, then the loaded playback's records play, which
// have to be the match's tape.
struct CoreMatchPlayback
{
    rmgk::replay::smash64::MatchPlaybackSetup setup;
    int countPerOpDenomPot = 0;
    // each game fix the match had, and its hash as it was applied
    std::vector<std::pair<std::uint32_t, std::uint64_t>> gameFixHashes;
};

// Stages a match for the next start of the recording playback now loaded, or
// none. It's dropped by any start, and never used for another playback.
void CoreStageMatchPlayback(std::optional<CoreMatchPlayback> match);

// whether a staged match has yet to reach its own inputs
bool CoreIsMatchStarting(void);

// why the last staged match couldn't be played, once; empty otherwise
std::string CoreTakeMatchPlaybackError(void);

#endif // CORE_REPLAY_STAGEDMATCH_HPP
