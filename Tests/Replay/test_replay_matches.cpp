// Who won the matches of a recording, and which match replays belong to it.
#include "ReplayMatches.hpp"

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
    CHECK(EstimateRecord(at(10), kStart) == 600);
}

void TestSameMatchTwice()
{
    const auto make = [](const char* path, std::int64_t start, std::int64_t length, bool approximate) {
        Match match;
        match.path = path;
        match.start = start;
        match.length = length;
        match.approximate = approximate;
        return match;
    };
    std::vector<Match> matches = {
        make("b", 5000, 900, false), make("a", 100, 900, true), make("live", 130, 800, false),
        make("converted", 101, 790, false), make("c", 5121, 300, false),
    };
    SortAndDeduplicate(matches);
    CHECK(matches.size() == 3u);
    CHECK(matches.size() == 3u && matches[0].path == "live" && matches[1].path == "b" && matches[2].path == "c");
}

} // namespace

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
    if (g_Failures != 0)
    {
        std::fprintf(stderr, "test_replay_matches: %d check(s) failed\n", g_Failures);
        return EXIT_FAILURE;
    }
    std::printf("test_replay_matches: all checks passed\n");
    return EXIT_SUCCESS;
}
