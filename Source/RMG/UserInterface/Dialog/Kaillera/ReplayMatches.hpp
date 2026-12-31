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
    // whether the emulator can play it back, as the replay library judges
    enum class Rating
    {
        Unknown,
        Replayable,
        Unsupported
    };

    // whether the match as recorded looks to have gone out of sync
    enum class Desync
    {
        NotChecked,
        NoSigns,
        Possible
    };

    std::string path; // the .rmgr file, UTF-8
    std::uint64_t size = 0;
    std::int64_t start = 0;  // the input record its first frame read
    std::int64_t length = 0; // in records, 60 a second
    bool approximate = false; // never set now; the dialog still reads it
    bool aborted = false;
    int gameType = 0; // 1 time, 2 stock, 3 both
    std::string stage;
    std::array<Port, 4> ports;
    Rating rating = Rating::Unknown;
    std::vector<std::string> ratingReasons; // the library's, in English
    Desync desync = Desync::NotChecked;
    // where it seems to start, when Possible: 60 a second from the match's
    // first frame, the countdown and pauses left out
    int desyncFrame = -1;
};

// Whether a recording is one of Project64k's, which this emulator doesn't
// play, going by the client its header names: where a .krec has it, or where
// that program's own format does. `head` is the start of the file;
// kRecordingHeadBytes of it are enough.
constexpr std::size_t kRecordingHeadBytes = 0x8c + 11;
bool IsProject64kRecording(const std::uint8_t* head, std::size_t size);

// Matches starting this close to each other in one recording are one match.
constexpr std::int64_t kSameMatchRecords = 120;

// Whether a match recorded at this time can be in a recording that started at
// timestamp (in seconds) and holds this many input records. Wide: pauses and
// lag make a recording take longer than its records add up to.
bool IsInTimeSpan(std::uint64_t recordedAtMillis, std::int64_t timestamp, std::int64_t records);
// In the order played, one per match: of two files of one, the one placed by
// its inputs, then the longer.
void SortAndDeduplicate(std::vector<Match>& matches);

// A match replay, and what tells it apart where there's no recording to place
// it in.
struct ReplayEntry
{
    Match match;
    std::uint64_t recordedAt = 0; // in milliseconds
    std::string game;             // the ROM's name
    std::string inputs;           // a hash, the same in every copy of the match
    // the recorder's folder for its session, empty for a file kept elsewhere
    std::string sessionFolder;
};

// Matches with no recording, played together.
struct LooseSession
{
    std::string folder;         // of its first match
    std::int64_t timestamp = 0; // of its first match, in seconds
    std::string game;
    std::vector<Match> matches; // in the order played
};

// The longest break between two matches of one session, for files outside the
// recorder's session folders.
constexpr std::uint64_t kSessionGapMillis = 30 * 60 * 1000;

// Whether two files are of one match, such as two players' own.
bool IsSameMatch(const ReplayEntry& a, const ReplayEntry& b);
// The sessions of the matches no recording has, oldest first. `claimed` are
// the matches recordings have: their other copies are left out, as are second
// copies among `loose`. A session folder is one session; other files go
// together by game and players, with short breaks.
std::vector<LooseSession> GroupLooseMatches(std::vector<ReplayEntry> loose,
                                            const std::vector<ReplayEntry>& claimed);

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
