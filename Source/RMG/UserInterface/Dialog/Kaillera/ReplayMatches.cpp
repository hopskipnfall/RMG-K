/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "ReplayMatches.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <set>

namespace ReplayMatches
{

PlayChoice ChoosePlaySource(Match::Rating rating, bool inRecording, bool romFound)
{
    const bool replayable = rating == Match::Rating::Replayable;
    if (inRecording && (!replayable || !romFound))
    {
        return {PlaySource::Recording};
    }
    if (rating == Match::Rating::Unsupported || !romFound)
    {
        return {};
    }
    return {PlaySource::ReplayFile, inRecording, !replayable};
}

bool IsInTimeSpan(std::uint64_t recordedAtMillis, std::int64_t timestamp, std::int64_t records)
{
    constexpr std::int64_t kEarlySeconds = 5 * 60;
    constexpr std::int64_t kLateSeconds = 15 * 60;
    if (timestamp <= 0)
    {
        return false;
    }
    const auto at = static_cast<std::int64_t>(recordedAtMillis / 1000);
    const std::int64_t seconds = records / 60;
    return at >= timestamp - kEarlySeconds && at <= timestamp + seconds + seconds / 4 + kLateSeconds;
}

bool IsProject64kRecording(const std::uint8_t* head, std::size_t size)
{
    const auto at = [&](std::size_t offset, const char* text) {
        const std::size_t length = std::strlen(text);
        return offset + length <= size && std::memcmp(head + offset, text, length) == 0;
    };
    if (!at(0, "KRC0") && !at(0, "KRC1"))
    {
        return false;
    }
    // in a .krec the second place is part of the game's name, so this
    // emulator's own are told apart first
    return !at(4, "RMG-K") && (at(4, "Project 64k") || at(0x8c, "Project 64k"));
}

void AddCopy(Match& match, const Copy& copy)
{
    const auto known = [&](const Copy& other) { return other.path == copy.path; };
    if (copy.path != match.path && std::none_of(match.copies.begin(), match.copies.end(), known))
    {
        match.copies.push_back(copy);
    }
}

// `file` and its copies are copies of `match` too
static void takeCopies(Match& match, const Match& file)
{
    AddCopy(match, {file.path, file.size});
    for (const Copy& copy : file.copies)
    {
        AddCopy(match, copy);
    }
}

// who sat down, however the ports fell
static std::vector<std::string> seated(const Match& match)
{
    std::vector<std::string> players;
    for (const Port& port : match.ports)
    {
        if (port.slot != Port::Slot::Empty)
        {
            players.push_back(port.slot == Port::Slot::Cpu ? std::string("\x01") : port.name);
        }
    }
    std::sort(players.begin(), players.end());
    return players;
}

static bool sameCharacters(const Match& a, const Match& b)
{
    for (int port = 0; port < 4; port++)
    {
        if (a.ports[port].character != b.ports[port].character)
        {
            return false;
        }
    }
    return true;
}

void SortAndDeduplicate(std::vector<Match>& matches)
{
    // without a position there's nothing to compare the others by
    const auto rest = std::stable_partition(matches.begin(), matches.end(),
                                            [](const Match& match) { return match.located; });
    std::vector<Match> unlocated(std::make_move_iterator(rest), std::make_move_iterator(matches.end()));
    matches.erase(rest, matches.end());
    std::sort(unlocated.begin(), unlocated.end(), [](const Match& a, const Match& b) {
        return a.recordedAt != b.recordedAt ? a.recordedAt < b.recordedAt : a.path < b.path;
    });
    std::sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
        return a.start != b.start ? a.start < b.start : a.path < b.path;
    });
    std::vector<Match> kept;
    for (Match& match : matches)
    {
        if (kept.empty() || match.start - kept.back().start > kSameMatchRecords)
        {
            kept.push_back(std::move(match));
            continue;
        }
        Match& other = kept.back();
        // both were found at the same place in the recording by their inputs
        const bool copy = match.start - other.start <= kSamePlaceRecords && match.stage == other.stage && seated(match) == seated(other) &&
            sameCharacters(match, other);
        if (match.length > other.length)
        {
            if (copy)
            {
                takeCopies(match, other);
            }
            other = std::move(match);
        }
        else if (copy)
        {
            takeCopies(other, match);
        }
    }
    matches.clear();
    auto next = unlocated.begin();
    for (Match& match : kept)
    {
        while (next != unlocated.end() && next->recordedAt < match.recordedAt)
        {
            matches.push_back(std::move(*next++));
        }
        matches.push_back(std::move(match));
    }
    std::move(next, unlocated.end(), std::back_inserter(matches));
}

// the players' clocks may differ
constexpr std::uint64_t kClocksApart = 10 * 60 * 1000;
// ...but by less than this for a file to be certainly a copy
constexpr std::uint64_t kCertainClocksApart = 5 * 60 * 1000;
// no match, its countdown included, is over this soon
constexpr std::uint64_t kSameStart = 5 * 1000;

static std::uint64_t between(const ReplayEntry& a, const ReplayEntry& b)
{
    return a.recordedAt > b.recordedAt ? a.recordedAt - b.recordedAt : b.recordedAt - a.recordedAt;
}

bool IsSameMatch(const ReplayEntry& a, const ReplayEntry& b)
{
    const std::uint64_t apart = between(a, b);
    if (apart > kClocksApart || a.game != b.game || seated(a.match) != seated(b.match) ||
        a.match.stage != b.match.stage)
    {
        return false;
    }
    // matches nobody presses in all look alike
    if (a.pressed && b.pressed && !a.inputs.empty() && a.inputs == b.inputs)
    {
        return true;
    }
    // a copy cut short has fewer inputs
    return sameCharacters(a.match, b.match) && apart <= kSameStart;
}

static bool charactersKnown(const Match& match)
{
    return std::all_of(match.ports.begin(), match.ports.end(), [](const Port& port) {
        return port.slot == Port::Slot::Empty || !port.character.empty();
    });
}

bool IsTrueCopy(const ReplayEntry& a, const ReplayEntry& b, const BeginsWith& beginsWith)
{
    if (between(a, b) > kCertainClocksApart || a.game.empty() || a.game != b.game || a.match.stage.empty() ||
        a.match.stage != b.match.stage || seated(a.match) != seated(b.match) ||
        !charactersKnown(a.match) || !sameCharacters(a.match, b.match) || !a.pressed || !beginsWith)
    {
        return false;
    }
    const bool aShorter = a.match.length < b.match.length;
    const ReplayEntry& shorter = aShorter ? a : b;
    const ReplayEntry& longer = aShorter ? b : a;
    if (a.match.length == b.match.length ? a.inputs.empty() || a.inputs != b.inputs : !shorter.match.aborted)
    {
        return false;
    }
    return beginsWith(longer.match.path, shorter.match.path);
}

std::vector<ReplayEntry> DropCopies(std::vector<ReplayEntry> loose, const std::vector<ReplayEntry>& claimed,
                                    std::vector<ClaimedCopy>* claimedCopies, const BeginsWith& beginsWith)
{
    const auto earlier = [](const ReplayEntry& a, const ReplayEntry& b) {
        return a.recordedAt != b.recordedAt ? a.recordedAt < b.recordedAt : a.match.path < b.match.path;
    };
    std::sort(loose.begin(), loose.end(), earlier);
    std::vector<ReplayEntry> others = claimed;
    std::sort(others.begin(), others.end(), earlier);

    // copies are within minutes of each other, so only the neighbours are tried
    constexpr std::uint64_t kNear = 10 * 60 * 1000;
    std::vector<ReplayEntry> kept;
    for (ReplayEntry& entry : loose)
    {
        const std::uint64_t from = entry.recordedAt > kNear ? entry.recordedAt - kNear : 0;
        bool copy = false;
        for (auto other = std::lower_bound(others.begin(), others.end(), from,
                 [](const ReplayEntry& e, std::uint64_t at) { return e.recordedAt < at; });
             other != others.end() && other->recordedAt <= entry.recordedAt + kNear; ++other)
        {
            const bool certain = IsTrueCopy(entry, *other, beginsWith);
            copy = certain || IsSameMatch(entry, *other) || copy;
            // every recording's match of it has to hear of the file
            if (claimedCopies != nullptr && certain)
            {
                claimedCopies->push_back({other->match.path, {entry.match.path, entry.match.size}});
            }
        }
        for (auto other = kept.rbegin(); !copy && other != kept.rend() && other->recordedAt >= from; ++other)
        {
            const bool certain = IsTrueCopy(entry, *other, beginsWith);
            if (certain || IsSameMatch(entry, *other))
            {
                copy = true;
                // the fuller of the two, where its first was
                if (entry.match.length > other->match.length)
                {
                    Match taken = entry.match;
                    if (certain)
                    {
                        takeCopies(taken, other->match);
                    }
                    other->match = std::move(taken);
                    other->inputs = entry.inputs;
                    other->pressed = entry.pressed;
                }
                else if (certain)
                {
                    takeCopies(other->match, entry.match);
                }
            }
        }
        if (!copy)
        {
            kept.push_back(std::move(entry));
        }
    }
    return kept;
}

std::string KrecName(std::string name)
{
    constexpr std::size_t kBytes = 31;
    if (name.size() > kBytes)
    {
        name.resize(kBytes);
    }
    // drop a character cut short: its first byte says how long it should be
    std::size_t first = name.size();
    while (first > 0 && (static_cast<unsigned char>(name[first - 1]) & 0xC0) == 0x80)
    {
        first--;
    }
    if (first > 0 && static_cast<unsigned char>(name[first - 1]) >= 0xC0)
    {
        const auto lead = static_cast<unsigned char>(name[first - 1]);
        const std::size_t length = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        if (name.size() - (first - 1) < length)
        {
            name.resize(first - 1);
        }
    }
    return name;
}

std::vector<int> PlaceByTime(const std::vector<ReplayEntry>& files, const std::vector<RecordingInfo>& recordings)
{
    std::vector<std::set<std::string>> players, folders;
    for (const RecordingInfo& recording : recordings)
    {
        std::set<std::string> names;
        for (const std::string& name : recording.players)
        {
            names.insert(KrecName(name));
        }
        players.push_back(std::move(names));
        folders.push_back(recording.sessionFolders);
    }
    const auto played = [&](const ReplayEntry& file, std::size_t r) {
        return players[r].empty() ||
            std::all_of(file.match.ports.begin(), file.match.ports.end(), [&](const Port& port) {
                return port.slot != Port::Slot::Human || port.name.empty() ||
                    players[r].count(KrecName(port.name)) != 0;
            });
    };
    // of the recordings that fit, the one that started last before the match,
    // or with none the one starting soonest after it
    const auto choose = [&](const ReplayEntry& file, const auto& fits) {
        const auto at = static_cast<std::int64_t>(file.recordedAt / 1000);
        int best = -1;
        for (std::size_t r = 0; r < recordings.size(); r++)
        {
            const RecordingInfo& recording = recordings[r];
            if (recording.unrecordable ||
                !IsInTimeSpan(file.recordedAt, recording.timestamp, recording.records) ||
                (!recording.game.empty() && recording.game != file.game) || !fits(r))
            {
                continue;
            }
            const std::int64_t start = recording.timestamp;
            const std::int64_t chosen = best < 0 ? 0 : recordings[best].timestamp;
            if (best < 0 || (start <= at ? chosen > at || start > chosen : chosen > at && start < chosen))
            {
                best = static_cast<int>(r);
            }
        }
        return best;
    };

    std::vector<int> placed;
    for (const ReplayEntry& file : files)
    {
        const int r = choose(file, [&](std::size_t r) { return played(file, r); });
        placed.push_back(r);
        if (r >= 0 && !file.sessionFolder.empty())
        {
            folders[r].insert(file.sessionFolder);
        }
    }
    // the rest of a recorder's session goes where its other matches are
    for (std::size_t i = 0; i < files.size(); i++)
    {
        if (placed[i] < 0 && !files[i].sessionFolder.empty())
        {
            placed[i] = choose(files[i], [&](std::size_t r) { return folders[r].count(files[i].sessionFolder) != 0; });
        }
    }
    return placed;
}

std::vector<LooseSession> GroupLooseMatches(std::vector<ReplayEntry> loose,
                                            const std::vector<ReplayEntry>& claimed,
                                            std::vector<ClaimedCopy>* claimedCopies,
                                            const BeginsWith& beginsWith)
{
    return GroupSessions(DropCopies(std::move(loose), claimed, claimedCopies, beginsWith));
}

std::vector<LooseSession> GroupSessions(std::vector<ReplayEntry> files)
{
    struct Open
    {
        std::size_t session = 0;
        std::uint64_t end = 0;
    };
    std::vector<LooseSession> sessions;
    std::map<std::string, std::size_t> folders;
    std::map<std::pair<std::string, std::vector<std::string>>, Open> elsewhere;
    for (ReplayEntry& entry : files)
    {
        const auto begin = [&]() {
            // paths come from Qt, which separates them with /
            const std::string folder = entry.match.path.substr(0, entry.match.path.find_last_of('/'));
            sessions.push_back({folder, static_cast<std::int64_t>(entry.recordedAt / 1000), entry.game, {}});
            return sessions.size() - 1;
        };
        std::size_t session = 0;
        if (!entry.sessionFolder.empty())
        {
            const auto found = folders.find(entry.sessionFolder);
            session = found != folders.end() ? found->second
                                             : folders.emplace(entry.sessionFolder, begin()).first->second;
        }
        else
        {
            const auto key = std::make_pair(entry.game, seated(entry.match));
            const std::uint64_t end =
                entry.recordedAt + static_cast<std::uint64_t>(entry.match.length) * 1000 / 60;
            auto found = elsewhere.find(key);
            if (found == elsewhere.end() || entry.recordedAt > found->second.end + kSessionGapMillis)
            {
                found = elsewhere.insert_or_assign(key, Open{begin(), end}).first;
            }
            found->second.end = std::max(found->second.end, end);
            session = found->second.session;
        }
        sessions[session].matches.push_back(std::move(entry.match));
    }
    return sessions;
}

// How each port's player is named: by name across port changes, and with the
// port where one match has two players of that name.
static std::vector<std::array<std::string, 4>> labelPlayers(const std::vector<Match>& matches,
                                                            const std::string& cpuName)
{
    std::vector<std::array<std::string, 4>> labels(matches.size());
    std::set<std::string> shared;
    for (size_t m = 0; m < matches.size(); m++)
    {
        for (int port = 0; port < 4; port++)
        {
            const Port& p = matches[m].ports[port];
            if (p.slot == Port::Slot::Empty)
            {
                continue;
            }
            std::string& label = labels[m][port];
            label = p.slot == Port::Slot::Cpu ? cpuName
                : p.name.empty() ? "P" + std::to_string(port + 1) : p.name;
            for (int other = 0; other < port; other++)
            {
                if (labels[m][other] == label)
                {
                    shared.insert(label);
                }
            }
        }
    }
    for (auto& match : labels)
    {
        for (int port = 0; port < 4; port++)
        {
            if (shared.count(match[port]) != 0)
            {
                match[port] += " (P" + std::to_string(port + 1) + ")";
            }
        }
    }
    return labels;
}

static void decide(const Match& match, MatchTally& tally)
{
    // a time match is scored by KOs, which the file doesn't keep
    if (match.aborted || match.gameType == 1 || tally.sides.size() < 2)
    {
        return;
    }
    std::vector<int> stocks;
    for (const std::vector<int>& side : tally.sides)
    {
        int left = 0;
        for (int port : side)
        {
            if (match.ports[port].stocks < 0)
            {
                return;
            }
            left += match.ports[port].stocks;
        }
        stocks.push_back(left);
    }
    // the one side left, or when time ran out the one with the most stocks
    const auto most = std::max_element(stocks.begin(), stocks.end());
    if (*most <= 0 || std::count(stocks.begin(), stocks.end(), *most) > 1)
    {
        tally.outcome = Outcome::Tie;
        return;
    }
    tally.outcome = Outcome::Won;
    tally.winner = static_cast<int>(most - stocks.begin());
    tally.stocksLeft = *most;
}

SessionTally TallyMatches(const std::vector<Match>& matches, const std::string& cpuName)
{
    SessionTally session;
    const auto labels = labelPlayers(matches, cpuName);

    // each match's sides, and those that have played a match through, by their names
    std::vector<std::vector<std::string>> keys;
    for (size_t m = 0; m < matches.size(); m++)
    {
        MatchTally tally;
        tally.labels = labels[m];
        std::vector<int> teams;
        for (int port = 0; port < 4; port++)
        {
            const Port& p = matches[m].ports[port];
            if (p.slot == Port::Slot::Empty)
            {
                continue;
            }
            const auto team = p.team >= 0 ? std::find(teams.begin(), teams.end(), p.team) : teams.end();
            if (team != teams.end())
            {
                tally.sides[team - teams.begin()].push_back(port);
                continue;
            }
            teams.push_back(p.team);
            tally.sides.push_back({port});
        }
        decide(matches[m], tally);

        for (const std::vector<int>& side : tally.sides)
        {
            if (tally.outcome == Outcome::NoResult)
            {
                break;
            }
            std::vector<std::string> names;
            for (int port : side)
            {
                names.push_back(tally.labels[port]);
            }
            std::sort(names.begin(), names.end());
            if (std::find(keys.begin(), keys.end(), names) == keys.end())
            {
                keys.push_back(std::move(names));
            }
        }
        session.matches.push_back(std::move(tally));
    }

    // a player on two different sides: the teams changed, so count each alone
    std::set<std::string> players;
    bool mixed = false;
    for (const auto& key : keys)
    {
        for (const std::string& name : key)
        {
            mixed = !players.insert(name).second || mixed;
        }
    }
    if (mixed)
    {
        std::vector<std::vector<std::string>> alone;
        for (const auto& key : keys)
        {
            for (const std::string& name : key)
            {
                if (std::find(alone.begin(), alone.end(), std::vector<std::string>{name}) == alone.end())
                {
                    alone.push_back({name});
                }
            }
        }
        keys = std::move(alone);
    }

    for (const auto& key : keys)
    {
        session.sides.push_back({key, 0});
    }
    for (const MatchTally& tally : session.matches)
    {
        if (tally.outcome != Outcome::Won)
        {
            continue;
        }
        std::vector<std::string> winners;
        for (int port : tally.sides[tally.winner])
        {
            winners.push_back(tally.labels[port]);
        }
        std::sort(winners.begin(), winners.end());
        for (Side& side : session.sides)
        {
            if (mixed ? std::find(winners.begin(), winners.end(), side.names.front()) != winners.end()
                      : side.names == winners)
            {
                side.wins++;
            }
        }
    }
    if (session.sides.size() > 2)
    {
        std::stable_sort(session.sides.begin(), session.sides.end(),
                         [](const Side& a, const Side& b) { return a.wins > b.wins; });
    }
    return session;
}

std::string SideName(const std::vector<std::string>& names)
{
    std::string joined;
    for (const std::string& name : names)
    {
        joined += (joined.empty() ? "" : " & ") + name;
    }
    return joined;
}

std::string FormatScore(const std::vector<Side>& sides)
{
    if (sides.size() == 2)
    {
        return SideName(sides[0].names) + " " + std::to_string(sides[0].wins) + " \xE2\x80\x93 " +
            std::to_string(sides[1].wins) + " " + SideName(sides[1].names);
    }
    std::string score;
    for (const Side& side : sides)
    {
        score += (score.empty() ? "" : ", ") + SideName(side.names) + " " + std::to_string(side.wins);
    }
    return score;
}

} // namespace ReplayMatches
