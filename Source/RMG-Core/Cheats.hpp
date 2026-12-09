/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_CHEATS_HPP
#define CORE_CHEATS_HPP

#include <string>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <utility>

struct CoreCheatCode
{
    // Cheat Code Address
    uint32_t Address = 0;

    // Cheat Code Address Value
    int32_t  Value   = 0;

    bool UseOptions  = false;
    int  OptionIndex = 0;
    int  OptionSize  = 0;

    bool operator==(const CoreCheatCode& other) const
    {
        return Address == other.Address &&
                Value == other.Value &&
                UseOptions == other.UseOptions &&
                OptionIndex == other.OptionIndex &&
                OptionSize == other.OptionSize;
    }
};

struct CoreCheatOption
{
    // Cheat Option Name
    std::string Name;

    // Cheat Option Value
    uint32_t    Value = 0;

    // Cheat Option Value Size
    int32_t     Size  = 0;

    bool operator==(const CoreCheatOption& other) const
    {
        return Name == other.Name &&
                Value == other.Value &&
                Size == other.Size;
    }
};

struct CoreCheat
{
    // Cheat Name
    std::string Name;

    // Cheat Author
    std::string Author;

    // Cheat Note
    std::string Note;

    // Whether Cheat Has Options
    bool                         HasOptions = false;
    // Cheat Options
    std::vector<CoreCheatOption> CheatOptions;

    // Cheat Codes
    std::vector<CoreCheatCode> CheatCodes;

    bool operator==(const CoreCheat& other) const
    {
        return Name == other.Name &&
                Author == other.Author &&
                Note == other.Note &&
                HasOptions == other.HasOptions &&
                CheatOptions == other.CheatOptions &&
                CheatCodes == other.CheatCodes;
    }
};

#ifdef CORE_INTERNAL
struct CoreCheatFile
{
    uint32_t CRC1 = 0;
    uint32_t CRC2 = 0;
    uint32_t CountryCode = 0;

    std::string MD5;

    std::string Name;

    std::vector<CoreCheat> Cheats;
};
#endif // CORE_INTERNAL

// attempts to retrieve the cheats for the currently opened ROM
bool CoreGetCurrentCheats(std::filesystem::path file, std::vector<CoreCheat>& cheats);

// attempts to parse cheat from lines
bool CoreParseCheat(const std::vector<std::string>& lines, CoreCheat& cheat);

// attemps to convert the cheat into parsable code lines & option lines
bool CoreGetCheatLines(CoreCheat cheat, std::vector<std::string>& codeLines, std::vector<std::string>& optionLines);

// attempts to add the cheat
bool CoreAddCheat(std::filesystem::path file, CoreCheat cheat);

// attemps to update given cheat
bool CoreUpdateCheat(std::filesystem::path file, CoreCheat oldCheat, CoreCheat newCheat);

// returns whether you can remove the cheat
bool CoreCanRemoveCheat(CoreCheat cheat);

// attempts to remove the given cheat
bool CoreRemoveCheat(std::filesystem::path file, CoreCheat cheat);

// attempt to enable the cheat
bool CoreEnableCheat(std::filesystem::path file, CoreCheat cheat, bool enabled);

// returns whether cheat is enabled
bool CoreIsCheatEnabled(std::filesystem::path file, CoreCheat cheat);

// returns whether an option has been set for the given cheat
bool CoreHasCheatOptionSet(std::filesystem::path file, CoreCheat cheat);

// attempts to set the cheat's option
bool CoreSetCheatOption(std::filesystem::path file, CoreCheat cheat, CoreCheatOption option);

// attempts to retrieve the currently's set cheat's option
bool CoreGetCheatOption(std::filesystem::path file, CoreCheat cheat, CoreCheatOption& option);

// attempts to reset the cheat option
bool CoreResetCheatOption(std::filesystem::path file, CoreCheat cheat);

// attempts to apply the enabled cheats to the currently opened ROM
bool CoreApplyCheats(void);

// attempts to remove all cheats from the currently opened ROM
bool CoreClearCheats(void);

// attempts to set netplay cheats
bool CoreSetNetplayCheats(const std::vector<CoreCheat>& cheats);

// attempts to retrieve enabled local cheats in netplay-ready form
bool CoreGetEnabledNetplayCheats(std::filesystem::path file, std::vector<CoreCheat>& cheats);

// attempts to serialize netplay cheats
bool CoreSerializeNetplayCheats(const std::vector<CoreCheat>& cheats, std::string& data);

// attempts to deserialize netplay cheats
bool CoreDeserializeNetplayCheats(const std::string& data, std::vector<CoreCheat>& cheats);

// attempts to apply the enabled netplay cheats
bool CoreApplyNetplayCheats(void);

// attempts to retrieve the netplay cheats set with CoreSetNetplayCheats
const std::vector<CoreCheat>& CoreGetNetplayCheats(void);

// the (address, value) code pairs a netplay cheat adds to the core, with its
// chosen option filled in; false for a cheat that adds none (no codes, or an
// option it needs that is missing or doesn't fit), which CoreApplyNetplayCheats
// leaves out as well
bool CoreGetNetplayCheatCodes(const CoreCheat& cheat, std::vector<std::pair<uint32_t, int32_t>>& codes);

// What it takes to switch cheats on and off in some core: Add adds a cheat
// turned on, or replaces the codes of one of that name and turns it on, and
// Disable turns one off.
struct CoreCheatSink
{
    std::function<bool(const std::string& name, const std::vector<std::pair<uint32_t, int32_t>>& codes)> Add;
    std::function<bool(const std::string& name)> Disable;
};

// makes exactly `wanted` the cheats that are on, in a core where `active` are
// on now, and leaves `active` as what is on afterwards. Cheats that are on
// and unchanged are left alone. False if the sink failed or a cheat was left
// out (see CoreGetNetplayCheatCodes) for any of them; the rest is done.
bool CoreSwitchCheats(const std::vector<CoreCheat>& wanted, std::vector<CoreCheat>& active, const CoreCheatSink& sink);

// makes the cheats of a serialized list (CoreSerializeNetplayCheats, a krec's
// 0x19 record) exactly the ones that are on in the running core, whatever
// cheats were on before, those of CoreApplyNetplayCheats included. The list
// is applied as is, so an empty one turns every cheat off.
bool CoreApplyReplayCheats(const std::string& data);

// attemps to press the gameshark button
bool CorePressGamesharkButton(bool enabled);

// one GameShark code currently applied to the core
struct CoreAppliedCheatCode
{
    // index of the cheat this code belongs to, in the order the cheats were
    // applied (codes of one cheat are consecutive and keep their order)
    uint32_t CheatIndex = 0;

    // the address and value exactly as handed to the core (cheat options
    // already combined into the value)
    uint32_t Address = 0;
    uint32_t Value   = 0;
};

// retrieves the codes of the cheats currently applied (read-only, applies
// nothing); empty when no cheats are in effect. Not synchronized with the
// functions that apply/clear cheats.
bool CoreGetAppliedCheatCodes(std::vector<CoreAppliedCheatCode>& codes);

#endif // CORE_CHEATS_HPP
