// A match's tape written as a recording and read back by the recording parser.
#include "MatchKrec.hpp"
#include "Utilities/KailleraExport/KrecParser.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

static int g_Failures = 0;

static void Check(bool ok, const char* expression, int line)
{
    if (!ok)
    {
        std::fprintf(stderr, "line %d: %s\n", line, expression);
        g_Failures++;
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

static KailleraExport::KrecData ReadBack(const std::string& bytes)
{
    const auto path = std::filesystem::temp_directory_path() / "rmgk_test_match_krec.krec";
    std::ofstream(path, std::ios::binary) << bytes;
    KailleraExport::KrecData data;
    std::string error;
    CHECK(KailleraExport::ParseKrecFile(path, data, &error));
    std::filesystem::remove(path);
    return data;
}

static std::uint32_t Word(const KailleraExport::KrecData& data, std::size_t record, std::size_t port)
{
    std::uint32_t word = 0;
    std::memcpy(&word, data.inputData.data() + (record * data.header.numPlayers + port) * 4, 4);
    return word;
}

int main()
{
    const std::vector<std::array<std::uint32_t, 4>> tape = {
        {0x80000000u, 0x000050B0u, 3u, 4u},
        {0x10000102u, 0u, 5u, 6u},
    };

    MatchKrec::Setup setup;
    setup.game = "SmashRemix2.0.1";
    setup.names = {"Alice", "A name that is far too long for the header's field", "", ""};
    setup.players = 2;
    setup.saveData = std::string("save\0data", 9);
    setup.gameOptions = "options";
    setup.romSettings = "settings";
    setup.gameFixes = "fixes";
    setup.cheats = "cheats";

    const KailleraExport::KrecData data = ReadBack(MatchKrec::Build(setup, tape, 3));
    CHECK(data.header.magic == "KRC1");
    CHECK(data.header.gameName == setup.game);
    CHECK(data.header.playerNumber == 1 && data.header.numPlayers == 2);
    CHECK(data.header.playerNames[0] == "Alice");
    CHECK(data.header.playerNames[1] == setup.names[1].substr(0, 31));
    CHECK(data.saveData == setup.saveData);
    CHECK(data.gameOptions == setup.gameOptions);
    CHECK(data.romSettings == setup.romSettings);
    CHECK(data.gameFixes == setup.gameFixes);
    CHECK(data.cheats == setup.cheats);
    // on the controllers as they're plugged in
    CHECK(!data.sessionControllers && data.joinState.empty());
    // record n is tape entry n, the players' ports only, then neutral ones
    CHECK(data.totalInputFrames == 5);
    CHECK(data.inputData.size() == 5u * 2 * 4);
    if (data.inputData.size() == 5u * 2 * 4)
    {
        CHECK(Word(data, 0, 0) == 0x80000000u && Word(data, 0, 1) == 0x000050B0u);
        CHECK(Word(data, 1, 0) == 0x10000102u && Word(data, 1, 1) == 0u);
        CHECK(Word(data, 4, 0) == 0u && Word(data, 4, 1) == 0u);
    }

    // nothing recorded, no record
    MatchKrec::Setup bare;
    bare.game = "game";
    bare.players = 4;
    const KailleraExport::KrecData plain = ReadBack(MatchKrec::Build(bare, tape, 0));
    CHECK(plain.saveData.empty() && plain.romSettings.empty() && plain.cheats.empty());
    CHECK(plain.totalInputFrames == 2 && plain.inputData.size() == 2u * 4 * 4);

    if (g_Failures != 0)
    {
        std::fprintf(stderr, "test_match_krec: %d check(s) failed\n", g_Failures);
        return EXIT_FAILURE;
    }
    std::printf("test_match_krec: all checks passed\n");
    return EXIT_SUCCESS;
}
