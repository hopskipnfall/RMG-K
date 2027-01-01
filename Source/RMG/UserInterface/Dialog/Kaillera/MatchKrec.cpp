/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 * Copyright (C) 2020 Rosalie Wanders <rosalie@mailbox.org>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 3.
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#include "MatchKrec.hpp"

#include "n02_client.h"

#include <algorithm>
#include <cstring>

namespace MatchKrec
{

namespace
{

// the KRC1 header: "KRC1", app and game names, time, local player, player
// count and four names
constexpr std::size_t kHeaderBytes = 400;
constexpr std::size_t kNameBytes = 32;

void put(std::string& out, std::size_t offset, const std::string& text, std::size_t field)
{
    // the rest of the field, its terminator included, stays zero
    out.replace(offset, std::min(text.size(), field - 1), text, 0, field - 1);
}

} // namespace

std::string Build(const Setup& setup, const std::vector<std::array<std::uint32_t, 4>>& tape, std::size_t tail)
{
    const std::int32_t players = std::clamp(setup.players, 1, 4);
    const std::int32_t localPlayer = 1;

    std::string out(kHeaderBytes, '\0');
    out.replace(0, 4, "KRC1");
    put(out, 4, "RMG-K", 128);
    put(out, 132, setup.game, 128);
    std::memcpy(out.data() + 264, &localPlayer, 4);
    std::memcpy(out.data() + 268, &players, 4);
    for (std::size_t i = 0; i < setup.names.size(); i++)
    {
        put(out, 272 + i * kNameBytes, setup.names[i], kNameBytes);
    }

    // in the order the playback reads them
    const std::pair<unsigned char, const std::string*> records[] = {
        {n02::KREC_SAVE_DATA_RECORD, &setup.saveData},
        {n02::KREC_GAME_OPTIONS_RECORD, &setup.gameOptions},
        {n02::KREC_ROM_SETTINGS_RECORD, &setup.romSettings},
        {n02::KREC_GAME_FIXES_RECORD, &setup.gameFixes},
        {n02::KREC_CHEATS_RECORD, &setup.cheats},
    };
    for (const auto& [type, contents] : records)
    {
        if (contents->empty())
        {
            continue;
        }
        const std::uint32_t length = static_cast<std::uint32_t>(contents->size());
        out.push_back(static_cast<char>(type));
        out.append(reinterpret_cast<const char*>(&length), 4);
        out += *contents;
    }

    const std::uint16_t size = static_cast<std::uint16_t>(players * 4);
    const auto append = [&](const std::array<std::uint32_t, 4>& inputs) {
        out.push_back(0x12);
        out.append(reinterpret_cast<const char*>(&size), 2);
        out.append(reinterpret_cast<const char*>(inputs.data()), size);
    };
    for (const auto& inputs : tape)
    {
        append(inputs);
    }
    for (std::size_t i = 0; i < tail; i++)
    {
        append({});
    }
    return out;
}

} // namespace MatchKrec
