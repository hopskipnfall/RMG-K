// Who won the matches of a recording, and which match replays belong to it.
#include "ReplayMatches.hpp"

#include <set>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace ReplayMatches;

namespace
{

int g_Failures = 0;

void Check(bool condition, const char* expr, int line)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        g_Failures++;
    }
}
#define CHECK(expr) Check((expr), #expr, __LINE__)

struct Seat
{
    const char* name;
    int stocks;
    int team = -1;
    bool cpu = false;
    int port = -1;
};

Match MakeMatch(std::vector<Seat> seats)
{
    Match match;
    match.gameType = 2;
    for (std::size_t i = 0; i < seats.size(); i++)
    {
        Port& port = match.ports[seats[i].port >= 0 ? seats[i].port : static_cast<int>(i)];
        port.slot = seats[i].cpu ? Port::Slot::Cpu : Port::Slot::Human;
        port.name = seats[i].name;
        port.stocks = seats[i].stocks;
        port.team = seats[i].team;
    }
    return match;
}

std::string Score(const std::vector<Match>& matches)
{
    return FormatScore(TallyMatches(matches, "CPU").sides);
}

void TestTwoPlayers()
{
    const std::vector<Match> matches = {
        MakeMatch({{"Alice", 2}, {"Bob", 0}}),
        // ports swapped between matches: by name, not by port
        MakeMatch({{"Bob", 0}, {"Alice", 1}}),
        MakeMatch({{"Alice", 0}, {"Bob", 3}}),
        MakeMatch({{"Alice", 1}, {"Bob", 0}}),
    };
    CHECK(Score(matches) == "Alice 3 \xE2\x80\x93 1 Bob");
    const SessionTally tally = TallyMatches(matches, "CPU");
    CHECK(tally.matches[0].outcome == Outcome::Won && tally.matches[0].stocksLeft == 2);
}

void TestNoWinner()
{
    Match aborted = MakeMatch({{"Alice", 2}, {"Bob", 0}});
    aborted.aborted = true;
    Match timed = MakeMatch({{"Alice", 2}, {"Bob", 0}});
    timed.gameType = 1;
    const Match unknown = MakeMatch({{"Alice", 2}, {"Bob", -1}});
    const Match level = MakeMatch({{"Alice", 2}, {"Bob", 2}});
    const Match both = MakeMatch({{"Alice", 0}, {"Bob", 0}});
    const SessionTally tally = TallyMatches({aborted, timed, unknown, level, both}, "CPU");
    CHECK(tally.matches[0].outcome == Outcome::NoResult);
    CHECK(tally.matches[1].outcome == Outcome::NoResult);
    CHECK(tally.matches[2].outcome == Outcome::NoResult);
    CHECK(tally.matches[3].outcome == Outcome::Tie);
    CHECK(tally.matches[4].outcome == Outcome::Tie);
    CHECK(FormatScore(tally.sides) == "Alice 0 \xE2\x80\x93 0 Bob");

    // who only played matches without a result isn't in the score
    Match watched = MakeMatch({{"", 4, -1, true}, {"", 4, -1, true}});
    watched.gameType = 1;
    CHECK(Score({MakeMatch({{"Alice", 1}, {"Bob", 0}}), watched}) == "Alice 1 \xE2\x80\x93 0 Bob");
    CHECK(TallyMatches({aborted, timed}, "CPU").sides.empty());
}

void TestTimeRanOut()
{
    // both still in: the one with more stocks
    const SessionTally tally = TallyMatches({MakeMatch({{"Alice", 1}, {"Bob", 3}})}, "CPU");
    CHECK(tally.matches[0].outcome == Outcome::Won && tally.matches[0].winner == 1);
    CHECK(tally.matches[0].stocksLeft == 3);
}

void TestMoreSides()
{
    CHECK(Score({MakeMatch({{"Alice", 1}, {"Bob", 0}, {"Carl", 0}}),
                 MakeMatch({{"Alice", 0}, {"Bob", 1}, {"Carl", 0}}),
                 MakeMatch({{"Alice", 2}, {"Bob", 0}, {"Carl", 0}})}) == "Alice 2, Bob 1, Carl 0");
    // players taking turns
    CHECK(Score({MakeMatch({{"Alice", 1}, {"Bob", 0}}), MakeMatch({{"Carl", 1}, {"Alice", 0}})}) ==
          "Alice 1, Carl 1, Bob 0");
}

void TestTeams()
{
    const std::vector<Match> matches = {
        MakeMatch({{"Alice", 0, 0}, {"Carl", 0, 1}, {"Bob", 1, 0}, {"Dan", 0, 1}}),
        MakeMatch({{"Alice", 2, 0}, {"Carl", 0, 1}, {"Bob", 0, 0}, {"Dan", 0, 1}}),
        MakeMatch({{"Alice", 0, 0}, {"Carl", 1, 1}, {"Bob", 0, 0}, {"Dan", 0, 1}}),
    };
    CHECK(Score(matches) == "Alice & Bob 2 \xE2\x80\x93 1 Carl & Dan");

    // the teams change: each player's wins
    CHECK(Score({MakeMatch({{"Alice", 1, 0}, {"Bob", 1, 0}, {"Carl", 0, 1}, {"Dan", 0, 1}}),
                 MakeMatch({{"Alice", 1, 0}, {"Carl", 0, 0}, {"Bob", 0, 1}, {"Dan", 0, 1}})}) ==
          "Alice 2, Bob 1, Carl 1, Dan 0");
}

void TestNames()
{
    // two of the same name are told apart by port, in every match
    CHECK(Score({MakeMatch({{"Sam", 1}, {"Sam", 0}}), MakeMatch({{"Sam", 0}, {"Sam", 1}})}) ==
          "Sam (P1) 1 \xE2\x80\x93 1 Sam (P2)");
    CHECK(Score({MakeMatch({{"Alice", 1}, {"", 0, -1, true}})}) == "Alice 1 \xE2\x80\x93 0 CPU");
    CHECK(Score({MakeMatch({{"", 0}, {"", 1}})}) == "P1 0 \xE2\x80\x93 1 P2");
}

void TestTimeSpan()
{
    constexpr std::int64_t kStart = 1800000000;
    constexpr std::int64_t kRecords = 60 * 600; // ten minutes
    const auto at = [&](std::int64_t seconds) { return static_cast<std::uint64_t>(kStart + seconds) * 1000; };
    CHECK(IsInTimeSpan(at(0), kStart, kRecords));
    CHECK(IsInTimeSpan(at(-200), kStart, kRecords));
    CHECK(IsInTimeSpan(at(1500), kStart, kRecords)); // made longer by pauses and lag
    CHECK(!IsInTimeSpan(at(-600), kStart, kRecords));
    CHECK(!IsInTimeSpan(at(4000), kStart, kRecords));
    CHECK(!IsInTimeSpan(at(0), 0, kRecords));
}

void TestSameMatchTwice()
{
    const auto make = [](const char* path, std::int64_t start, std::int64_t length) {
        Match match;
        match.path = path;
        match.start = start;
        match.length = length;
        return match;
    };
    std::vector<Match> matches = {
        make("b", 5000, 900), make("a", 100, 780), make("live", 130, 800),
        make("converted", 101, 790), make("c", 5121, 300),
    };
    SortAndDeduplicate(matches);
    CHECK(matches.size() == 3u);
    CHECK(matches.size() == 3u && matches[0].path == "live" && matches[1].path == "b" && matches[2].path == "c");
}

ReplayEntry Entry(const char* path, std::uint64_t seconds, const char* inputs, const char* folder = "",
                  const char* first = "Alice", const char* second = "Bob")
{
    ReplayEntry entry;
    entry.match = MakeMatch({{first, 0}, {second, 1}});
    entry.match.path = path;
    entry.match.length = 3600;
    entry.recordedAt = 1800000000000ULL + seconds * 1000;
    entry.game = "ssb";
    entry.inputs = inputs;
    entry.sessionFolder = folder;
    return entry;
}

std::string Paths(const std::vector<LooseSession>& sessions)
{
    std::string text;
    for (const LooseSession& session : sessions)
    {
        text += "[";
        for (const Match& match : session.matches)
        {
            text += match.path.substr(match.path.rfind('/') + 1);
        }
        text += "]";
    }
    return text;
}

ReplayEntry File(const char* path, std::uint64_t seconds, const char* inputs, std::int64_t length = 3600)
{
    ReplayEntry entry = Entry(path, seconds, inputs);
    entry.pressed = true;
    entry.match.size = 7;
    entry.match.length = length;
    entry.match.aborted = length < 3600;
    entry.match.stage = "Dream Land";
    for (Port& port : entry.match.ports)
    {
        port.character = port.slot == Port::Slot::Empty ? "" : "Fox";
    }
    return entry;
}

void TestLooseSessions()
{
    // a session folder is one session, however long its breaks and whoever sat down
    CHECK(Paths(GroupLooseMatches({Entry("r/2027/s/b", 9000, "2", "2027/s", "Alice", "Carl"),
                                   Entry("r/2027/s/a", 0, "1", "2027/s")}, {})) == "[ab]");

    // elsewhere: the same players within the gap
    const std::uint64_t gap = kSessionGapMillis / 1000;
    CHECK(Paths(GroupLooseMatches({Entry("o/a", 0, "1"), Entry("o/b", 60 + gap, "2"),
                                   Entry("o/c", 120 + 2 * gap + 1, "3")}, {})) == "[ab][c]");
    // sets of players never mix, in turns or not, and ports don't matter
    CHECK(Paths(GroupLooseMatches({Entry("o/a", 0, "1"), Entry("o/b", 100, "2", "", "Alice", "Carl"),
                                   Entry("o/c", 200, "3", "", "Bob", "Alice")}, {})) == "[ac][b]");
    ReplayEntry remix = Entry("o/b", 100, "2");
    remix.game = "remix";
    CHECK(Paths(GroupLooseMatches({Entry("o/a", 0, "1"), remix}, {})) == "[a][b]");

    const std::vector<LooseSession> one = GroupLooseMatches({Entry("o/a", 7, "1")}, {});
    CHECK(one.size() == 1u && one[0].folder == "o" && one[0].timestamp == 1800000007 && one[0].game == "ssb");
}

void TestCopies()
{
    // another player's file: the same inputs, a clock a minute off
    CHECK(IsSameMatch(File("a", 0, "1"), File("b", 60, "1")));
    CHECK(!IsSameMatch(File("a", 0, "1"), File("b", 60, "2")));
    CHECK(!IsSameMatch(File("a", 0, "1"), File("b", 3600, "1")));
    CHECK(!IsSameMatch(Entry("a", 0, "1"), Entry("b", 60, "1", "", "Alice", "Carl")));
    // cut short: other inputs, but it began at the same moment
    CHECK(IsSameMatch(Entry("a", 0, "1"), Entry("b", 2, "2")));

    // one of a recording's matches is never loose as well
    CHECK(GroupLooseMatches({File("o/a", 30, "1")}, {File("r/a", 0, "1")}).empty());

    ReplayEntry fuller = Entry("y/b", 1, "2");
    fuller.match.length = 4000;
    CHECK(Paths(GroupLooseMatches({Entry("x/a", 0, "1"), fuller}, {})) == "[b]");
}

std::string CopiesOf(const Match& match)
{
    std::string names;
    for (const Copy& copy : match.copies)
    {
        names += copy.path.substr(copy.path.find_last_of('/') + 1) + ":" + std::to_string(copy.size) + " ";
    }
    return names;
}

// stands in for reading the files: whose inputs start whose
BeginsWith Starts(std::set<std::pair<std::string, std::string>> pairs)
{
    return [pairs](const std::string& longer, const std::string& shorter) {
        return pairs.count({longer, shorter}) != 0;
    };
}

void TestTrueCopies()
{
    const BeginsWith yes = [](const std::string&, const std::string&) { return true; };
    const BeginsWith no = [](const std::string&, const std::string&) { return false; };
    CHECK(IsTrueCopy(File("a", 0, "1"), File("b", 60, "1"), yes));
    CHECK(IsTrueCopy(File("a", 0, "1"), File("b", 60, "2", 900), yes));
    CHECK(!IsTrueCopy(File("a", 0, "1"), File("b", 60, "2", 900), no));
    // as long, with other inputs
    CHECK(!IsTrueCopy(File("a", 0, "1"), File("b", 2, "2"), yes));
    // shorter, having run to its own end
    ReplayEntry ended = File("b", 2, "2", 900);
    ended.match.aborted = false;
    CHECK(!IsTrueCopy(File("a", 0, "1"), ended, yes));
    // too long apart, or something not known
    CHECK(!IsTrueCopy(File("a", 0, "1"), File("b", 6 * 60, "1"), yes));
    CHECK(!IsTrueCopy(File("a", 0, "1"), File("b", 60, "1"), {}));
    ReplayEntry unknown = File("b", 60, "1");
    unknown.match.stage.clear();
    CHECK(!IsTrueCopy(File("a", 0, "1"), unknown, yes));
    // left alone, two matches look the same
    ReplayEntry idle = File("a", 0, "1");
    ReplayEntry later = File("b", 60, "1");
    idle.pressed = later.pressed = false;
    CHECK(!IsTrueCopy(idle, later, yes));
    CHECK(!IsSameMatch(idle, later));
    CHECK(GroupLooseMatches({idle, later}, {}, nullptr, yes)[0].matches.size() == 2u);
}

void TestCopiesKept()
{
    // two files under one recording; one that starts a little later is left
    // out of the list, not listed with it
    const Match first = File("r/a", 0, "1").match;
    Match longer = File("r/b", 0, "1", 4000).match;
    Match nearby = File("r/c", 0, "3").match;
    nearby.start = kSamePlaceRecords + 1;
    std::vector<Match> matches{first, longer, nearby};
    SortAndDeduplicate(matches);
    CHECK(matches.size() == 1u && matches[0].path == "r/b" && CopiesOf(matches[0]) == "a:7 ");

    // two in loose sessions, the fuller second
    const auto loose = GroupLooseMatches({File("x/a", 0, "1", 900), File("y/b", 1, "2"), File("z/c", 2, "2"),
                                          File("w/d", 3, "9")}, {}, nullptr,
                                         Starts({{"y/b", "x/a"}, {"y/b", "z/c"}, {"z/c", "y/b"}}));
    CHECK(loose.size() == 1u && loose[0].matches.size() == 1u);
    CHECK(!loose.empty() && loose[0].matches[0].path == "y/b" && CopiesOf(loose[0].matches[0]) == "a:7 c:7 ");

    // a rematch straight after an abort, and two short matches that start the
    // same way, stay two
    const auto rematch = GroupLooseMatches({File("o/a", 0, "1", 300), File("o/b", 8, "2")}, {}, nullptr, Starts({}));
    CHECK(rematch.size() == 1u && rematch[0].matches.size() == 2u && rematch[0].matches[0].copies.empty());

    // one under a recording, one loose
    std::vector<ClaimedCopy> claimed;
    CHECK(GroupLooseMatches({File("o/b", 60, "1")}, {File("r/a", 0, "1")}, &claimed,
                            Starts({{"o/b", "r/a"}, {"r/a", "o/b"}})).empty());
    CHECK(claimed.size() == 1u && claimed[0].of == "r/a" && claimed[0].copy.path == "o/b" &&
          claimed[0].copy.size == 7u);
}

void TestRating()
{
    Match match;
    CHECK(match.rating == Match::Rating::Unknown);
    CHECK(match.ratingReasons.empty());
    CHECK(match.desync == Match::Desync::NotChecked && match.desyncFrame == -1);
}

// made-up times in seconds after 22:00 on the evening
constexpr std::uint64_t At(int hours, int minutes)
{
    return static_cast<std::uint64_t>((hours - 22) * 3600 + minutes * 60);
}

RecordingInfo Recorded(std::uint64_t seconds, int minutes, std::vector<std::string> players,
                       const char* game = "ssb")
{
    return {1800000000 + static_cast<std::int64_t>(seconds), std::int64_t(minutes) * 3600, game,
            std::move(players), {}};
}

void TestPlacedByTimeEvening()
{
    // 22:04, 22:59 (23 min) and 23:22 (2 h 38 min), players taking turns in the last
    const std::vector<RecordingInfo> recordings = {
        Recorded(At(22, 4), 40, {"Alice", "Bob"}),
        Recorded(At(22, 59), 23, {"Alice", "Bob"}),
        Recorded(At(23, 22), 158, {"Alice", "Bob", "Carl"}),
    };
    std::vector<ReplayEntry> files;
    const auto add = [&](std::uint64_t at, const char* first, const char* second) {
        const std::string path = "r/" + std::to_string(files.size());
        files.push_back(Entry(path.c_str(), at, path.c_str(), "", first, second));
    };
    // ten from 23:00 on, the last of them close enough to the next recording to fit it too
    for (int i = 0; i < 10; i++)
    {
        add(At(23, 0) + i * 135, "Alice", "Bob");
    }
    add(At(23, 23), "Alice", "Bob");
    add(At(24, 24), "Carl", "Alice");
    add(At(24, 56), "Bob", "Carl");
    add(At(25, 30), "Alice", "Carl");
    const std::vector<int> placed = PlaceByTime(files, recordings);
    CHECK(placed == (std::vector<int>{1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2}));
    // the order the recordings are listed in doesn't matter
    CHECK(PlaceByTime(files, {recordings[2], recordings[1], recordings[0]}) ==
          (std::vector<int>{1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0}));
}

void TestPlacedByTimeRules()
{
    const std::vector<RecordingInfo> two = {Recorded(At(22, 0), 10, {"Alice", "Bob"}),
                                            Recorded(At(23, 0), 10, {"Alice", "Bob"})};
    const auto place = [](const ReplayEntry& file, const std::vector<RecordingInfo>& recordings) {
        return PlaceByTime({file}, recordings)[0];
    };
    // adjacent recordings, the same players
    CHECK(place(Entry("a", At(22, 5), "1"), two) == 0);
    CHECK(place(Entry("a", At(23, 5), "1"), two) == 1);
    // just before one starts, with nothing started earlier that fits
    CHECK(place(Entry("a", At(22, 57), "1"), two) == 1);
    CHECK(place(Entry("a", At(21, 50), "1"), two) == -1);
    // none had started: the one starting soonest after
    CHECK(place(Entry("a", At(21, 58), "1"),
                {Recorded(At(22, 2), 10, {}), Recorded(At(22, 1), 10, {})}) == 1);

    // someone who wasn't in the recording, unless they joined it later
    CHECK(place(Entry("a", At(22, 5), "1", "", "Alice", "Dan"), two) == -1);
    CHECK(place(Entry("a", At(22, 5), "1", "", "Alice", "Dan"),
                {Recorded(At(22, 0), 10, {"Alice", "Bob", "Dan"})}) == 0);
    // a recording that names nobody takes anyone
    CHECK(place(Entry("a", At(22, 5), "1", "", "Alice", "Dan"), {Recorded(At(22, 0), 10, {})}) == 0);
    // nor is a port with no name
    CHECK(place(Entry("a", At(22, 5), "1", "", "Alice", ""), two) == 0);
    // CPUs are nobody
    ReplayEntry cpu = Entry("a", At(22, 5), "1");
    cpu.match = MakeMatch({{"Alice", 1}, {"", 0, -1, true}});
    CHECK(place(cpu, two) == 0);

    // another game, unless the recording's isn't known
    CHECK(place(Entry("a", At(22, 5), "1"), {Recorded(At(22, 0), 10, {"Alice", "Bob"}, "remix")}) == -1);
    CHECK(place(Entry("a", At(22, 5), "1"), {Recorded(At(22, 0), 10, {"Alice", "Bob"}, "")}) == 0);
    // and never in one of a ROM that no match is recorded from
    RecordingInfo other = Recorded(At(22, 0), 10, {"Alice", "Bob"}, "");
    other.unrecordable = true;
    CHECK(place(Entry("a", At(22, 5), "1"), {other}) == -1);
    CHECK(PlaceByTime({Entry("a", At(22, 5), "1", "s")}, {other}) == std::vector<int>{-1});

    // names longer than the 31 bytes a .krec keeps, cut between characters
    const std::string longName(40, 'x');
    const std::string accented = std::string(30, 'y') + "\xC3\xA9" + "z";
    CHECK(KrecName(longName) == std::string(31, 'x'));
    CHECK(KrecName(accented) == std::string(30, 'y'));
    CHECK(KrecName(accented.substr(0, 31)) == std::string(30, 'y'));
    CHECK(KrecName("Zo\xC3\xA9") == "Zo\xC3\xA9");
    CHECK(place(Entry("a", At(22, 5), "1", "", longName.c_str(), accented.c_str()),
                {Recorded(At(22, 0), 10, {std::string(31, 'x'), std::string(30, 'y')})}) == 0);
}

void TestPlacedBySessionFolder()
{
    std::vector<RecordingInfo> recordings = {Recorded(At(22, 0), 30, {"Alice", "Bob"}),
                                             Recorded(At(23, 0), 30, {"Alice", "Bob"})};
    const auto in = [](const char* folder, std::uint64_t at, const char* second) {
        return Entry(folder, at, "1", folder, "Alice", second);
    };
    // beside one placed by names
    CHECK(PlaceByTime({in("s", At(22, 5), "Dan"), in("s", At(22, 6), "Bob")}, recordings) ==
          (std::vector<int>{0, 0}));
    CHECK(PlaceByTime({in("s", At(22, 5), "Dan"), in("t", At(22, 6), "Bob")}, recordings) ==
          (std::vector<int>{-1, 0}));
    // beside one found by its inputs
    recordings[0].sessionFolders = {"s"};
    CHECK(PlaceByTime({in("s", At(22, 5), "Dan")}, recordings) == std::vector<int>{0});
    // still only within the recording's time and game
    CHECK(PlaceByTime({in("s", At(23, 5), "Dan")}, {recordings[0]}) == std::vector<int>{-1});
    recordings[0].game = "remix";
    CHECK(PlaceByTime({in("s", At(22, 5), "Dan")}, recordings) == std::vector<int>{-1});
}

void TestUnlocatedOrderAndCopies()
{
    const auto make = [](const char* path, std::uint64_t at, std::int64_t start, bool located = true) {
        Match match;
        match.path = path;
        match.recordedAt = at;
        match.start = start;
        match.located = located;
        return match;
    };
    // by time, and none merged for having no position
    std::vector<Match> matches = {make("d", 40, 9000), make("c", 30, 0, false), make("b", 20, 100),
                                  make("e", 50, 0, false), make("a", 10, 0, false), make("c2", 31, 0, false)};
    SortAndDeduplicate(matches);
    std::string order;
    for (const Match& match : matches)
    {
        order += match.path + " ";
    }
    CHECK(order == "a b c c2 d e ");

    const auto unlocated = [](const char* path, std::uint64_t seconds, const char* inputs) {
        ReplayEntry entry = File(path, seconds, inputs);
        entry.match.located = false;
        return entry;
    };
    // a file of a located match is left to it, and listed as its copy when certain
    std::vector<ClaimedCopy> copies;
    CHECK(DropCopies({unlocated("o/b", 60, "1")}, {File("r/a", 0, "1")}, &copies,
                     Starts({{"o/b", "r/a"}, {"r/a", "o/b"}})).empty());
    CHECK(copies.size() == 1u && copies[0].of == "r/a" && copies[0].copy.path == "o/b");
    // two of one match with no position: one, with the other as its copy
    const auto kept = DropCopies({unlocated("o/a", 0, "1"), unlocated("o/b", 60, "1"), unlocated("o/c", 70, "2")},
                                 {}, nullptr, Starts({{"o/a", "o/b"}, {"o/b", "o/a"}}));
    CHECK(kept.size() == 2u && CopiesOf(kept[0].match) == "b:7 " && kept[1].match.path == "o/c");
    CHECK(!kept.empty() && !kept[0].match.located);
}

void TestProject64kRecording()
{
    const auto is = [](const char* magic, std::size_t where, const char* name, const char* client = "") {
        std::vector<std::uint8_t> head(kRecordingHeadBytes, 0);
        std::memcpy(head.data(), magic, 4);
        std::memcpy(head.data() + 4, client, std::strlen(client));
        std::memcpy(head.data() + where, name, std::strlen(name));
        return IsProject64kRecording(head.data(), head.size());
    };
    CHECK(is("KRC0", 4, "Project 64k"));
    CHECK(is("KRC1", 4, "Project 64k"));
    CHECK(is("KRC1", 0x8c, "Project 64k"));
    CHECK(!is("KRC1", 4, "RMG-K v1.0"));
    CHECK(!is("KRC1", 0x8c, "Project 64k", "RMG-K v1.0"));
    CHECK(!is("KRC1", 4, "Project 65"));
    CHECK(!is("RMGR", 4, "Project 64k"));
    CHECK(!IsProject64kRecording(nullptr, 0));
}

} // namespace

static void TestPlaySource()
{
    using Rating = Match::Rating;
    // replayable: the file, with or without a recording, which is the fallback
    PlayChoice choice = ChoosePlaySource(Rating::Replayable, true, true);
    CHECK(choice.source == PlaySource::ReplayFile && choice.fallback && !choice.mayDiffer);
    choice = ChoosePlaySource(Rating::Replayable, false, true);
    CHECK(choice.source == PlaySource::ReplayFile && !choice.fallback && !choice.mayDiffer);
    // other ratings: the recording while it has the match
    for (const Rating rating : {Rating::Unknown, Rating::Unsupported})
    {
        for (const bool rom : {false, true})
        {
            choice = ChoosePlaySource(rating, true, rom);
            CHECK(choice.source == PlaySource::Recording && !choice.fallback && !choice.mayDiffer);
        }
    }
    // without one, an unknown match plays from its file with a warning
    choice = ChoosePlaySource(Rating::Unknown, false, true);
    CHECK(choice.source == PlaySource::ReplayFile && !choice.fallback && choice.mayDiffer);
    CHECK(ChoosePlaySource(Rating::Unsupported, false, true).source == PlaySource::None);
    // without the ROM its file needs
    CHECK(ChoosePlaySource(Rating::Replayable, true, false).source == PlaySource::Recording);
    CHECK(ChoosePlaySource(Rating::Replayable, false, false).source == PlaySource::None);
    CHECK(ChoosePlaySource(Rating::Unknown, false, false).source == PlaySource::None);
}

int main()
{
    TestTwoPlayers();
    TestNoWinner();
    TestTimeRanOut();
    TestMoreSides();
    TestTeams();
    TestNames();
    TestTimeSpan();
    TestSameMatchTwice();
    TestLooseSessions();
    TestCopies();
    TestRating();
    TestTrueCopies();
    TestCopiesKept();
    TestPlacedByTimeEvening();
    TestPlacedByTimeRules();
    TestPlacedBySessionFolder();
    TestUnlocatedOrderAndCopies();
    TestProject64kRecording();
    TestPlaySource();
    if (g_Failures != 0)
    {
        std::fprintf(stderr, "test_replay_matches: %d check(s) failed\n", g_Failures);
        return EXIT_FAILURE;
    }
    std::printf("test_replay_matches: all checks passed\n");
    return EXIT_SUCCESS;
}
