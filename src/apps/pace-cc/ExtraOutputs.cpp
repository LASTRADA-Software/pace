// SPDX-License-Identifier: Apache-2.0
#include "ExtraOutputs.hpp"
#include "FileBytes.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <format>
#include <system_error>
#include <utility>

#include <core/Ranges.hpp>

namespace Pace::Cc
{
namespace
{

    /// One kind of file a compile can write beside its object.
    struct ExtraOutputRow
    {
        ExtraOutputKind kind;              ///< Its stored-value tag.
        OutputRole role;                   ///< Its restore role.
        std::string ParsedCommand::* path; ///< Where the command writes it; empty when it does not.
    };

    /// Every file a hit can restore beside the object. A new row is a new `ExtraOutputKind`,
    /// which is a generation bump.
    constexpr std::array ExtraOutputRows {
        ExtraOutputRow {
            .kind = ExtraOutputKind::GcovNotes, .role = OutputRole::CoverageNotes, .path = &ParsedCommand::gcnoPath },
        ExtraOutputRow { .kind = ExtraOutputKind::ClangModuleInterface,
                         .role = OutputRole::ModuleInterface,
                         .path = &ParsedCommand::bmiPath },
    };

} // namespace

std::vector<ExtraOutputFile> ExtraOutputFilesOf(ParsedCommand const& cmd)
{
    std::vector<ExtraOutputFile> files;
    for (auto const& row: ExtraOutputRows)
        if (auto const& path = cmd.*row.path; !path.empty())
            files.push_back(ExtraOutputFile { .kind = row.kind, .role = row.role, .path = path });
    return files;
}

std::expected<std::vector<SideFile>, std::string> PlaceExtraOutputs(std::span<ExtraOutputFile const> wanted,
                                                                    std::span<ExtraOutput const> carried)
{
    // Every carried file must be wanted: one the compile does not write has nowhere to go,
    // and a value carrying it was not stored by a compile of this command line.
    for (auto const& extra: carried)
        if (!std::ranges::contains(wanted, extra.kind, &ExtraOutputFile::kind))
            return std::unexpected(
                std::format("the cached value carries {} this compile does not write", ExtraOutputKindName(extra.kind)));

    std::vector<SideFile> sides;
    sides.reserve(wanted.size());
    for (auto const& file: wanted)
    {
        auto const* const extra = core::findOrNull(carried, file.kind, &ExtraOutput::kind);
        if (extra == nullptr)
            return std::unexpected(std::format("the cached value lacks the {} this compile writes beside its object",
                                               OutputRoleName(file.role)));
        sides.push_back(
            SideFile { .role = file.role,
                       .file = RestoredFile { .path = std::filesystem::path { file.path }, .bytes = extra->bytes } });
    }
    return sides;
}

std::expected<void, std::string> ClearExtraOutputs(std::span<ExtraOutputFile const> files)
{
    for (auto const& file: files)
    {
        // `remove` answers false without an error for a path that is not there, which is
        // the ordinary case: a first build.
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path { file.path }, ec);
        if (ec)
            return std::unexpected(std::format("{} at {} could not be removed before the compile ({})",
                                               OutputRoleName(file.role),
                                               file.path,
                                               ec.message()));
    }
    return {};
}

std::expected<std::vector<ExtraOutput>, std::string> ReadBackExtraOutputs(std::span<ExtraOutputFile const> files,
                                                                          bool cleared)
{
    std::vector<ExtraOutput> extras;
    if (files.empty())
        return extras;
    if (!cleared)
        return std::unexpected(std::format("{} at {} was not cleared before the compile, so it is not proven this "
                                           "compile's",
                                           OutputRoleName(files.front().role),
                                           files.front().path));
    for (auto const& file: files)
    {
        auto bytes = ReadFileBytes(file.path);
        if (!bytes.has_value())
            return std::unexpected(std::format("{} missing after compile ({})", OutputRoleName(file.role), file.path));
        extras.push_back(ExtraOutput { .kind = file.kind, .bytes = std::move(*bytes) });
    }
    return extras;
}

std::uint64_t RestoredValueBytes(CompileValue const& value) noexcept
{
    std::uint64_t bytes = value.objectBlob.size();
    for (auto const& extra: value.extraOutputs)
        bytes += extra.bytes.size();
    return bytes;
}

} // namespace Pace::Cc
