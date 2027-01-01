/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef MATCHKREC_HPP
#define MATCHKREC_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// A match's inputs (from its .rmgr) as a recording (.krec) in memory, so that
// the recording playback's timeline, pause, step and seeking work on them.
// Input record n is tape record n. Plain C++, so it's tested on its own.
namespace MatchKrec
{

struct Setup
{
    std::string game;
    std::array<std::string, 4> names;
    int players = 2;
    // RMG-Core's serialized sections, empty for none
    std::string saveData;
    std::string gameOptions;
    std::string romSettings;
    std::string gameFixes;
    std::string cheats;
};

// The recording: header, lead records, one input record per tape entry (4
// ports of which `players` are written) and then `tail` neutral ones.
std::string Build(const Setup& setup, const std::vector<std::array<std::uint32_t, 4>>& tape, std::size_t tail);

} // namespace MatchKrec

#endif // MATCHKREC_HPP
