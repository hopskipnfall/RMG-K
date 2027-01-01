#include "RmgrPlaybackFile.hpp"

#include <QByteArray>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <rmgk_replays.h>

#include <algorithm>
#include <bit>

namespace KailleraExport
{

namespace
{

// as high as the setting and the core go
constexpr int kMaxCountPerOpDenomPot = 31;

static std::uint8_t byteValue(const QJsonObject& object, const char* name)
{
    return static_cast<std::uint8_t>(object.value(name).toInt());
}

static std::uint32_t wordValue(const QJsonValue& value)
{
    return static_cast<std::uint32_t>(value.toInteger());
}

static std::vector<std::uint32_t> words(const QJsonValue& value)
{
    std::vector<std::uint32_t> out;
    for (const QJsonValue& item : value.toArray())
    {
        out.push_back(wordValue(item));
    }
    return out;
}

static std::uint64_t hexValue(const QJsonValue& value)
{
    return value.toString().toULongLong(nullptr, 16);
}

static QByteArray hexBytes(const QJsonValue& value)
{
    return QByteArray::fromHex(value.toString().toLatin1());
}

// The core keeps SRAM and FlashRAM in host word order.
static std::vector<std::uint8_t> saveBytes(int kind, const QByteArray& cartridge)
{
    std::vector<std::uint8_t> out(cartridge.begin(), cartridge.end());
    if (kind != static_cast<int>(CoreSaveDataKind::Eeprom) && std::endian::native == std::endian::little)
    {
        for (std::size_t i = 0; i + 4 <= out.size(); i += 4)
        {
            std::reverse(out.begin() + i, out.begin() + i + 4);
        }
    }
    return out;
}

static void readSetup(const QJsonObject& json, rmgk::replay::smash64::MatchPlaybackSetup& setup)
{
    const QJsonObject settings = json.value("settings").toObject();
    setup.goodName = json.value("goodName").toString().toStdString();
    setup.sceneSeed = wordValue(settings.value("sceneSeed"));
    setup.sceneFrameCounter = wordValue(settings.value("sceneFrameCounter"));
    setup.itemToggles = hexValue(settings.value("itemToggles"));
    setup.stageId = byteValue(settings, "stage");
    setup.gameType = byteValue(settings, "gameType");
    setup.timeLimitMinutes = byteValue(settings, "timeLimit");
    setup.stockCountSetting = byteValue(settings, "stockSetting");
    setup.handicapMode = byteValue(settings, "handicapMode");
    setup.damageRatio = byteValue(settings, "damageRatio");
    setup.itemFrequency = byteValue(settings, "itemFrequency");
    setup.teamsEnabled = settings.value("teams").toBool();
    setup.teamAttack = settings.value("teamAttack").toBool();

    const QJsonArray ports = json.value("ports").toArray();
    for (int i = 0; i < 4; i++)
    {
        const QJsonObject port = ports.at(i).toObject();
        setup.ports[i] = {byteValue(port, "slot"), byteValue(port, "character"), byteValue(port, "costume"),
                          byteValue(port, "team"), byteValue(port, "teamColor"), byteValue(port, "handicap"),
                          byteValue(port, "cpuLevel")};
    }

    const QJsonObject remix = json.value("remix").toObject();
    setup.remixToggles = words(remix.value("toggles"));
    setup.remixCssPanels = words(remix.value("cssMenu"));
    setup.remixModeGlobals = words(remix.value("modeGlobals"));

    const QByteArray tape = hexBytes(json.value("tape"));
    setup.tape.resize(static_cast<std::size_t>(tape.size()) / 16);
    for (std::size_t record = 0; record < setup.tape.size(); record++)
    {
        for (std::size_t port = 0; port < 4; port++)
        {
            std::uint32_t word = 0;
            for (std::size_t i = 0; i < 4; i++)
            {
                word = word << 8 | static_cast<std::uint8_t>(tape.at(static_cast<qsizetype>(record * 16 + port * 4 + i)));
            }
            setup.tape[record][port] = word;
        }
    }
    setup.countdownRecords = static_cast<std::size_t>(json.value("countdown").toInteger());
    setup.anchorRecord = static_cast<std::size_t>(json.value("anchor").toInteger());
}

} // namespace

bool ReadRmgrPlaybackFile(const std::filesystem::path& path, RmgrPlaybackFile& file, std::string& error)
{
    QFile input(path);
    if (!input.open(QIODevice::ReadOnly))
    {
        error = "Couldn't open the replay";
        return false;
    }
    const QByteArray data = input.readAll();

    char* result = rmgk_replays_playback(reinterpret_cast<const uint8_t*>(data.constData()),
                                         static_cast<size_t>(data.size()));
    if (result == nullptr)
    {
        error = "Couldn't read the replay";
        return false;
    }
    QJsonParseError parsed;
    const QJsonObject json = QJsonDocument::fromJson(result, &parsed).object();
    rmgk_replays_string_free(result);
    if (parsed.error != QJsonParseError::NoError || json.isEmpty())
    {
        error = "Couldn't read the replay";
        return false;
    }
    if (json.contains("error"))
    {
        error = "Can't play this replay: " + json.value("error").toString().toStdString();
        return false;
    }

    // 4 ports of 8 hex digits a record
    const qint64 records = json.value("records").toInteger(-1);
    const QString tape = json.value("tape").toString();
    if (records < 0 || tape.size() != records * 32 || hexBytes(json.value("tape")).size() != records * 16)
    {
        error = "Can't play this replay: its inputs are damaged";
        return false;
    }
    const QJsonObject session = json.value("session").toObject();
    const qint64 denomPot = session.value("countPerOpDenomPot").toInteger();
    if (denomPot < 0 || denomPot > kMaxCountPerOpDenomPot)
    {
        error = "Can't play this replay: its overclocking factor is out of range";
        return false;
    }

    file = {};
    readSetup(json, file.setup);
    file.replayability = json.value("replayability").toString().toStdString();
    for (const QJsonValue& reason : json.value("reasons").toArray())
    {
        file.reasons.push_back(reason.toString().toStdString());
    }
    file.aborted = json.value("aborted").toBool();
    file.recordedAtEpochMillis = static_cast<std::uint64_t>(json.value("recordedAt").toInteger());

    const QJsonArray ports = json.value("ports").toArray();
    for (int i = 0; i < 4; i++)
    {
        const QJsonObject port = ports.at(i).toObject();
        file.playerNames[i] = port.value("name").toString().toStdString();
        // the menus are driven with players 1 and 2
        if (file.setup.ports[i].slotType != 2)
        {
            file.controllers = std::max(file.controllers, i + 1);
        }
    }

    file.romSettings.SaveType = static_cast<uint16_t>(session.value("saveType").toInt());
    file.romSettings.DisableExtraMem = !session.value("expansionPak").toBool();
    file.romSettings.CountPerOp = session.value("countPerOp").toInt();
    file.romSettings.SiDMADuration = session.value("siDmaDuration").toInt();
    file.countPerOpDenomPot = static_cast<int>(denomPot);

    for (const QJsonValue& value : json.value("saveData").toArray())
    {
        const int kind = value.toObject().value("kind").toInt();
        if (kind >= 0 && kind < CoreSaveDataKindCount)
        {
            file.saveData.Kinds[kind] = saveBytes(kind, hexBytes(value.toObject().value("data")));
        }
    }

    int cheatIndex = -1;
    for (const QJsonValue& value : json.value("cheats").toArray())
    {
        const QJsonObject code = value.toObject();
        if (file.cheats.empty() || code.value("index").toInt() != cheatIndex)
        {
            cheatIndex = code.value("index").toInt();
            CoreCheat cheat;
            cheat.Name = "Replay cheat " + std::to_string(cheatIndex + 1);
            file.cheats.push_back(std::move(cheat));
        }
        CoreCheatCode cheatCode = {};
        cheatCode.Address = wordValue(code.value("address"));
        cheatCode.Value = static_cast<int32_t>(wordValue(code.value("value")));
        file.cheats.back().CheatCodes.push_back(cheatCode);
    }

    for (const QJsonValue& value : json.value("romPatches").toArray())
    {
        const QJsonObject patch = value.toObject();
        if (patch.value("kind").toInt() == 1)
        {
            const std::uint32_t fix = 1u << patch.value("fixNumber").toInt();
            file.gameFixes |= fix;
            file.gameFixHashes.emplace_back(fix, hexValue(patch.value("hash")));
        }
        else
        {
            CoreNetplayGameOption option;
            option.Id = patch.value("id").toString().toStdString();
            option.Label = option.Id;
            option.Param = patch.value("param").toString().toStdString();
            option.Hash = hexValue(patch.value("hash"));
            file.gameOptions.Options.push_back(std::move(option));
        }
    }
    return true;
}

} // namespace KailleraExport
