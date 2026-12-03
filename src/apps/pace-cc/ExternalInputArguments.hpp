// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "CmdLine.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

/// @file ExternalInputArguments.hpp
/// The arguments that make a compile's OUTPUT depend on a file outside its preprocessed input --
/// read by BOTH ends, so such a compile is neither dispatched nor cached.
///
/// **Header-only, beside `ArgumentDenials.hpp`, for the reason that one is**: the launcher does not
/// link `Pace`, and a table two processes must agree on is one table. The LAUNCHER consults it in
/// `ParseCommand`, which makes the line uncacheable -- no FETCH, no STORE, and so no dispatch, since
/// a line the launcher does not cache it does not dispatch -- and again in `RemoteCompileArgs`. The
/// WORKER consults it in `CompileJobRunner::Run` over the whole job, because the two ends can be
/// different builds and the launcher is not the only thing that can reach a worker's port.
///
/// **Why neither half may have it.** A worker holds the preprocessed text and nothing else, so a
/// compiler that reopens the ORIGINAL source by the path a `#line` marker names finds no file and
/// writes something else into the object. And the cache key hashes that same preprocessed text, so
/// two sources that preprocess alike but read differently -- a comment or a macro inside a contract
/// condition -- would share a key while their objects differ. A cache tier cannot refuse these
/// itself: a STORE carries a key and a value, never the arguments, so the refusal lives where the
/// arguments are.
///
/// **Whole-line, not per-argument.** Whether a feature is in effect is decided by the LAST switch
/// that names it, and a language standard may turn it on by default: GCC 16 enables contracts under
/// `-std=c++26` with no `-fcontracts` at all, and `-fno-contracts` turns them off again. So a row
/// states its EFFECT, and `ExternalInputDependence` folds the line.

namespace Pace::Cc
{

/// A compiler feature whose output reads a file outside the preprocessed input.
enum class ExternalInputFeature : std::uint8_t
{
    /// GCC 16's C++26 contracts (P2900): the text of a violated condition is recorded in the
    /// object, and GCC reads it from the ORIGINAL source at the `#line` marker's path. Measured
    /// (gcc 16.2.1): `pre(POS(x))` compiled from its source records `((x) > 0)`; compiled from its
    /// preprocessed text beside the source it records the wrong columns (`POS(x)) {`), and away from
    /// it a pretty-printed `(((int)((const int)x)) > 0)`.
    ContractSourceText,
};

/// The number of `ExternalInputFeature` enumerators.
inline constexpr std::size_t ExternalInputFeatureCount = 1;

/// How a row's spelling is matched against an argument.
enum class ExternalInputMatch : std::uint8_t
{
    Exact,  ///< The whole argument.
    Prefix, ///< The argument begins with the spelling.
};

/// What a row's argument does to its feature.
enum class ExternalInputEffect : std::uint8_t
{
    /// A language standard under which the feature is on by default. An explicit row of the same
    /// feature overrides it in either direction, and any other standard switch replaces it.
    StandardDefault,
    /// Turns the feature on, or tunes it -- a tuning option names a compile of the feature and is
    /// refused even where it would be inert, because a model more permissive than the driver
    /// produces wrong agreement.
    Enables,
    /// Turns the feature off.
    Disables,
};

/// One argument that bears on a feature reading a file outside the preprocessed input.
struct ExternalInputArgument
{
    std::string_view spelling; ///< The argument, introducer included.
    ExternalInputMatch match;  ///< How `spelling` is matched.
    DriverFamily families;     ///< Which driver families spell it this way.
    /// The one driver the row is about, when another driver of `families` accepts the same
    /// spelling and means nothing by it here. Disengaged: every driver of `families`.
    std::optional<Flavor> onlyFlavor;
    ExternalInputFeature feature; ///< The feature it bears on.
    ExternalInputEffect effect;   ///< What it does to that feature.
    std::string_view reason;      ///< Said in the launcher's note when the row decides.
};

/// The spellings that select a language standard: any of them REPLACES an earlier one, so one that
/// is no `StandardDefault` row turns the default off.
inline constexpr std::array<std::string_view, 2> StandardSwitchPrefixes { "-std=", "--std=" };

namespace detail
{
    inline constexpr std::string_view ContractsReason =
        "GCC records a contract condition's text by reading the original source file, which neither "
        "a worker nor the cache key has";
    inline constexpr std::string_view ContractsByStandardReason =
        "this C++ standard turns on GCC's contracts, which record a condition's text by reading the "
        "original source file, which neither a worker nor the cache key has";

    /// A row for a GNU language standard under which GCC turns contracts on by default.
    [[nodiscard]] consteval ExternalInputArgument ContractsStandard(std::string_view spelling) noexcept
    {
        return ExternalInputArgument { .spelling = spelling,
                                       .match = ExternalInputMatch::Exact,
                                       .families = DriverFamily::Gnu,
                                       .onlyFlavor = Flavor::Gcc,
                                       .feature = ExternalInputFeature::ContractSourceText,
                                       .effect = ExternalInputEffect::StandardDefault,
                                       .reason = ContractsByStandardReason };
    }

    /// A row for a GNU contracts switch.
    [[nodiscard]] consteval ExternalInputArgument ContractsSwitch(std::string_view spelling,
                                                                  ExternalInputMatch match,
                                                                  ExternalInputEffect effect) noexcept
    {
        return ExternalInputArgument { .spelling = spelling,
                                       .match = match,
                                       .families = DriverFamily::Gnu,
                                       .onlyFlavor = std::nullopt,
                                       .feature = ExternalInputFeature::ContractSourceText,
                                       .effect = effect,
                                       .reason = ContractsReason };
    }
} // namespace detail

/// Every argument that bears on a feature reading a file outside the preprocessed input.
///
/// The contracts switches are scoped to the GNU family rather than to GCC: clang 22 rejects them,
/// and a clang that grows them is refused until measured rather than admitted on a guess. The
/// standards are GCC's alone, since clang turns nothing on under them. Measured with gcc 16.2.1:
/// `-std=c++26`, `-std=c++2c` and `-std=gnu++26` record the text with no `-fcontracts`;
/// `-std=c++26 -fno-contracts` and `-std=c++26 -std=c++23` do not.
inline constexpr std::array ExternalInputArguments {
    detail::ContractsSwitch("-fcontracts", ExternalInputMatch::Exact, ExternalInputEffect::Enables),
    detail::ContractsSwitch("-fno-contracts", ExternalInputMatch::Exact, ExternalInputEffect::Disables),
    // The tuning options: `-fcontract-evaluation-semantic=`, `-fcontract-checks-outlined`,
    // `-fcontract-disable-optimized-checks`, `-fcontracts-client-check=`,
    // `-fcontracts-conservative-ipa`, `-fcontracts-definition-check=` (`g++ --help=c++`).
    detail::ContractsSwitch("-fcontract-", ExternalInputMatch::Prefix, ExternalInputEffect::Enables),
    detail::ContractsSwitch("-fcontracts-", ExternalInputMatch::Prefix, ExternalInputEffect::Enables),
    detail::ContractsStandard("-std=c++26"),
    detail::ContractsStandard("-std=c++2c"),
    detail::ContractsStandard("-std=gnu++26"),
    detail::ContractsStandard("-std=gnu++2c"),
    detail::ContractsStandard("--std=c++26"),
    detail::ContractsStandard("--std=c++2c"),
    detail::ContractsStandard("--std=gnu++26"),
    detail::ContractsStandard("--std=gnu++2c"),
};

static_assert(std::ranges::all_of(ExternalInputArguments,
                                  [](ExternalInputArgument const& row) {
                                      return !row.spelling.empty()
                                             && static_cast<std::size_t>(row.feature) < ExternalInputFeatureCount;
                                  }),
              "every ExternalInputArguments row names a spelling and a counted feature");

/// True when a row speaks for this argument under this driver.
/// @param row    The row.
/// @param arg    One argument.
/// @param driver The driver's row.
/// @return Whether the row matches.
[[nodiscard]] constexpr bool Matches(ExternalInputArgument const& row,
                                     std::string_view arg,
                                     DriverSpec const& driver) noexcept
{
    if (!Overlaps(row.families, driver.family))
        return false;
    if (row.onlyFlavor.has_value() && *row.onlyFlavor != driver.flavor)
        return false;
    return row.match == ExternalInputMatch::Exact ? arg == row.spelling : arg.starts_with(row.spelling);
}

/// The row that puts a feature reading a file outside the preprocessed input in effect on this
/// line, or null when none is.
///
/// Per feature, the LAST `Enables`/`Disables` row decides; with none, the LAST standard switch does
/// -- a `StandardDefault` row turns the feature on, any other standard leaves it off.
/// @param args   The compile's arguments (the driver itself may be among them; it matches no row).
/// @param driver The driver's row.
/// @return The deciding row, or null.
[[nodiscard]] inline ExternalInputArgument const* ExternalInputDependence(std::span<std::string const> args,
                                                                          DriverSpec const& driver) noexcept
{
    struct FeatureState
    {
        ExternalInputArgument const* explicitRow = nullptr;
        ExternalInputArgument const* standardRow = nullptr;
    };
    std::array<FeatureState, ExternalInputFeatureCount> states {};

    for (std::string const& arg: args)
    {
        bool const selectsStandard =
            std::ranges::any_of(StandardSwitchPrefixes, [&](std::string_view prefix) { return arg.starts_with(prefix); });
        if (selectsStandard)
            for (FeatureState& state: states)
                state.standardRow = nullptr;
        for (ExternalInputArgument const& row: ExternalInputArguments)
        {
            if (!Matches(row, arg, driver))
                continue;
            auto& state = states.at(static_cast<std::size_t>(row.feature));
            if (row.effect == ExternalInputEffect::StandardDefault)
                state.standardRow = &row;
            else
                state.explicitRow = &row;
        }
    }

    for (FeatureState const& state: states)
    {
        if (state.explicitRow != nullptr)
        {
            if (state.explicitRow->effect == ExternalInputEffect::Enables)
                return state.explicitRow;
            continue;
        }
        if (state.standardRow != nullptr)
            return state.standardRow;
    }
    return nullptr;
}

} // namespace Pace::Cc
