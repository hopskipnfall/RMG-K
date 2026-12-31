/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef REPLAYMATCHES_HPP
#define REPLAYMATCHES_HPP

#include <array>
#include <cstdint>
#include <string>
#include <vector>

// The match replays (.rmgr) found in a recording (.krec), and who won them.
// Plain C++ (no Qt), so it's tested on its own.
namespace ReplayMatches
{

struct Port
{
    enum class Slot
    {
        Empty,
        Human,
        Cpu
    };

    Slot slot = Slot::Empty;
    std::string name;
    std::string character;
    int team = -1;   // -1 when teams are off
    int stocks = -1; // left at the end, -1 when not known
    int damage = -1;
};

struct Match
{
    std::string path; // the .rmgr file, UTF-8
    std::uint64_t size = 0;
    std::int64_t start = 0;  // the input record its first frame read
    std::int64_t length = 0; // in records, 60 a second
    bool approximate = false; // placed by time, not by inputs
    bool aborted = false;
    int gameType = 0; // 1 time, 2 stock, 3 both
    std::string stage;
    std::array<Port, 4> ports;
};

// Matches starting this close to each other in one recording are one match.
constexpr std::int64_t kSameMatchRecords = 120;

// Whether a match recorded at this time can be in a recording that started at
// timestamp (in seconds) and holds this many input records. Wide: pauses and
// lag make a recording take longer than its records add up to.
bool IsInTimeSpan(std::uint64_t recordedAtMillis, std::int64_t timestamp, std::int64_t records);
// The record a match's time puts it at.
std::int64_t EstimateRecord(std::uint64_t recordedAtMillis, std::int64_t timestamp);
// In the order played, one per match: of two files of one, the one placed by
// its inputs, then the longer.
void SortAndDeduplicate(std::vector<Match>& matches);

// A player, or a team, and the matches it won.
struct Side
{
    std::vector<std::string> names;
    int wins = 0;
};

enum class Outcome
{
    NoResult, // aborted, or the file doesn't say who won
    Tie,
    Won
};

struct MatchTally
{
    // the match's sides in port order, each the ports on it
    std::vector<std::vector<int>> sides;
    std::array<std::string, 4> labels; // by port, as shown; empty when unseated
    Outcome outcome = Outcome::NoResult;
    int winner = -1;    // into sides
    int stocksLeft = 0; // the winner's
};

struct SessionTally
{
    std::vector<MatchTally> matches;
    // Who the session's score is between: the sides that played, or every
    // player on their own when the teams changed between matches.
    std::vector<Side> sides;
};

SessionTally TallyMatches(const std::vector<Match>& matches, const std::string& cpuName);

// "Alice & Bob"
std::string SideName(const std::vector<std::string>& names);
// "Alice 3 – 1 Bob", "Alice 3, Bob 1, Carl 0"
std::string FormatScore(const std::vector<Side>& sides);

} // namespace ReplayMatches

#endif // REPLAYMATCHES_HPP
