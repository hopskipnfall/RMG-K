/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2025 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */
#ifndef CORE_REPLAY_FILEPUBLISH_HPP
#define CORE_REPLAY_FILEPUBLISH_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace rmgk::replay
{
// Result of PublishFile(): either the published destination path or an error reason.
struct PublishResult
{
    std::optional<std::filesystem::path> path;
    std::string error;
};

// Writes head followed by optional body to a unique temporary file in dir,
// fsyncs/flushes and checks close, and publishes it at dir/<stem><ext>
// (retrying -2, -3, ... on collision) without ever overwriting an existing file.
PublishResult PublishFile(
    const std::filesystem::path& dir,
    std::string_view stem,
    std::string_view ext,
    std::span<const std::uint8_t> head,
    std::span<const std::uint8_t> body = {});
} // namespace rmgk::replay

#endif // CORE_REPLAY_FILEPUBLISH_HPP
