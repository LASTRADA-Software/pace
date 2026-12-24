// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>

namespace Pace::Cc
{

/// The directory holding an absolute `/`-separated path, `/` being its own.
/// @param path An absolute path without a trailing separator.
/// @return Its parent.
[[nodiscard]] inline std::string DirectoryAbove(std::string_view path)
{
    auto const slash = path.rfind('/');
    return std::string { slash == std::string_view::npos || slash == 0 ? std::string_view { "/" } : path.substr(0, slash) };
}

/// `directory/name`, where @p directory may be `/` itself.
/// @param directory A directory.
/// @param name      One entry of it.
/// @return The entry's path.
[[nodiscard]] inline std::string Under(std::string_view directory, std::string_view name)
{
    std::string path { directory };
    if (!path.ends_with('/'))
        path += '/';
    path += name;
    return path;
}

/// What `JoinPhysically` found.
struct PhysicalJoin
{
    /// The joined path, without `.` or `..`.
    std::string path;

    /// How much of the tail runs up to and including the last `..` that climbed out of a
    /// symbolic link, or 0 when none did -- and then collapsing the spelling is right.
    std::size_t crossed = 0;
};

/// The path `directory/tail` names on a POSIX filesystem, which follows a symbolic link BEFORE it
/// climbs out of it: `alias/../x.h` lies beside the directory `alias` points at (#1792, #1828).
///
/// Win32 collapses `..` by spelling before it reads any link, so this is never asked about a
/// Windows layout. A climb that crossed no link keeps the spelling it was given, so a build under a
/// symlinked prefix is not respelled out of its own roots.
/// @param directory An absolute directory, without `.`, `..` or a trailing separator.
/// @param tail      A `/`-separated path relative to it. A leading `/` is ignored.
/// @param resolved  `optional<string>(string const&)`: a directory's path with no link in it, or
///                  nothing when it is not a directory. Asked only where @p tail climbs.
/// @return The path, or nothing when it climbs out of something @p resolved does not answer for.
template <typename Resolved>
[[nodiscard]] std::optional<PhysicalJoin> JoinPhysically(std::string_view directory,
                                                         std::string_view tail,
                                                         Resolved const& resolved)
{
    PhysicalJoin joined { .path = std::string { directory } };
    std::size_t end = 0;
    for (auto const piece: tail | std::views::split('/'))
    {
        std::string_view const component { piece.begin(), piece.end() };
        end += component.size() + 1;
        if (component.empty() || component == ".")
            continue;
        if (component != "..")
        {
            joined.path = Under(joined.path, component);
            continue;
        }
        std::optional<std::string> const target = resolved(joined.path);
        if (!target.has_value())
            return std::nullopt;
        auto physical = DirectoryAbove(*target);
        joined.path = DirectoryAbove(joined.path);
        if (resolved(joined.path) != physical)
        {
            joined.path = std::move(physical);
            joined.crossed = end - 1;
        }
    }
    return joined;
}

} // namespace Pace::Cc
