// SPDX-License-Identifier: Apache-2.0
#include "FileBytes.hpp"
#include "HitVerification.hpp"
#include "ObjectEquivalence.hpp"

#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace Pace::Cc
{

namespace
{
    /// FNV-1a over the key, spelled here rather than reached for.
    ///
    /// `std::hash` is deliberately not used: the standard leaves it unspecified, so
    /// two machines in one fleet could sample different translation units and a
    /// reproduction on one would not reproduce on the other -- which is the single
    /// thing somebody chasing a wrong object needs. `Core/MurmurHash3` would do, and
    /// is not reachable: `pace-cc` does not link `Pace`, compiling in only a
    /// few dependency-free leaves, and a sampling rule is not worth widening that set
    /// for. Four lines of a fully specified hash is the cheaper of the two.
    ///
    /// Not a cryptographic choice and not one that needs to be. Nothing is being
    /// authenticated; the key is not adversarial, and the property wanted is that
    /// similar keys land in different buckets.
    /// @param text What to hash.
    /// @return The digest.
    [[nodiscard]] std::uint64_t Fnv1a(std::string_view text) noexcept
    {
        constexpr std::uint64_t Offset = 14'695'981'039'346'656'037ULL;
        constexpr std::uint64_t Prime = 1'099'511'628'211ULL;

        auto hash = Offset;
        for (auto const byte: text)
        {
            hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(byte));
            hash *= Prime;
        }
        return hash;
    }

    /// What an image comparison means for a hit.
    ///
    /// A table rather than a cast, because the two enumerations answer different
    /// questions and only happen to have neighbouring sizes: `Identical` and
    /// `EquivalentApartFromVolatile` are one verdict, and folding them the other way
    /// -- reporting the ordinary Windows hit as a wrong object -- is #493 itself.
    /// No `default:`, so a new outcome is a compile error here rather than a silent
    /// arm.
    /// @param outcome What comparing the two images found.
    /// @return The verdict to report.
    [[nodiscard]] HitVerdict VerdictOf(ObjectComparison outcome) noexcept
    {
        switch (outcome)
        {
            case ObjectComparison::Identical:
            case ObjectComparison::EquivalentApartFromVolatile:
                return HitVerdict::Matched;
            // A path-record difference is a mismatch until `JudgePathRecordDifference`
            // has asked whose paths they are -- the comparison alone cannot tell a hit
            // built elsewhere from a stale one built here.
            case ObjectComparison::Different:
            case ObjectComparison::PathRecordsOnly:
                return HitVerdict::Mismatched;
            case ObjectComparison::Unsupported:
                return HitVerdict::Unsupported;
        }
        return HitVerdict::Inconclusive;
    }
} // namespace

bool ShouldVerifyHit(std::string_view key, unsigned rate) noexcept
{
    if (rate == VerificationOff)
        return false;
    // Rate 1 verifies everything, which is what somebody reproducing a report sets --
    // and the modulo would say so anyway. Written out because "one in one" is the case
    // a reader checks first.
    if (rate == 1)
        return true;
    return Fnv1a(key) % rate == 0;
}

unsigned ParseVerificationRate(std::string_view text) noexcept
{
    if (text.empty())
        return VerificationOff;

    // Spelled out rather than handed to `from_chars`, and the reason is the contract
    // rather than the call: EVERY character has to be a digit. `from_chars` reports
    // where it stopped, so the caller has to check that too -- and a caller that
    // forgot would read `100x` as 100, which is the launcher silently doing something
    // other than what was written. Ten lines that cannot be got wrong beat four that
    // can.
    std::uint64_t rate = 0;
    for (auto const c: text)
    {
        if (c < '0' || c > '9')
            return VerificationOff;
        rate = (rate * 10) + static_cast<std::uint64_t>(c - '0');
        // A rate nobody could mean. Refused rather than wrapped, because a wrapped
        // value would be a rate the operator did not ask for and could not predict.
        if (rate > std::numeric_limits<unsigned>::max())
            return VerificationOff;
    }
    return static_cast<unsigned>(rate);
}

HitComparison JudgePathRecordDifference(std::string detail, bool freshNamesCheckout, bool servedNamesCheckout)
{
    auto const mismatched = [&detail](std::string_view why) {
        return HitComparison { .verdict = HitVerdict::Mismatched,
                               .comparison = ObjectComparison::PathRecordsOnly,
                               .detail = std::format("{}; {}", detail, why) };
    };
    if (servedNamesCheckout)
        return mismatched("but the cached object's debug records name this checkout too, so it was built HERE and the "
                          "entry is stale");
    if (!freshNamesCheckout)
        return mismatched("but this compile's debug records name no part of this checkout, so where it was built "
                          "cannot be what separates the two");
    return { .verdict = HitVerdict::ForeignBuildPath,
             .comparison = ObjectComparison::PathRecordsOnly,
             .detail = std::move(detail) };
}

HitComparison CompareObjectFiles(std::filesystem::path const& served,
                                 std::filesystem::path const& fresh,
                                 CheckoutWitness const& namesCheckout)
{
    auto const servedBytes = ReadFileBytes(served);
    auto const freshBytes = ReadFileBytes(fresh);
    // Inconclusive rather than Mismatched. A file that cannot be read says nothing
    // about whether the cache is right, and failing a build over a full disk would
    // make this feature the thing operators turn off.
    if (!servedBytes.has_value() || !freshBytes.has_value())
        return { .verdict = HitVerdict::Inconclusive, .comparison = std::nullopt, .detail = {} };

    auto comparison = CompareObjectImages(*servedBytes, *freshBytes);
    // No witness: two objects compiled HERE, so where they were built is no question at all
    // and the difference is reported as found -- `Mismatched`, with no reason appended.
    if (comparison.outcome == ObjectComparison::PathRecordsOnly && namesCheckout)
    {
        // The served side first: when it names this checkout the verdict is decided, and the
        // fresh object's debug records -- megabytes under `/Z7` -- need not be read at all.
        auto const servedNames = namesCheckout(*servedBytes);
        auto const freshNames = !servedNames && namesCheckout(*freshBytes);
        return JudgePathRecordDifference(std::move(comparison.detail), freshNames, servedNames);
    }
    return { .verdict = VerdictOf(comparison.outcome),
             .comparison = comparison.outcome,
             .detail = std::move(comparison.detail) };
}

HitComparison ConfirmMismatch(HitComparison served, HitComparison const& freshAgain)
{
    if (served.verdict != HitVerdict::Mismatched || freshAgain.verdict != HitVerdict::Mismatched)
        return served;
    return { .verdict = HitVerdict::Nondeterministic,
             .comparison = freshAgain.comparison,
             .detail = freshAgain.detail.empty() ? std::string {}
                                                 : std::format("two fresh compiles differ: {}", freshAgain.detail) };
}

std::string DescribeVerdict(HitComparison const& comparison, std::string_view key)
{
    // One place decides whether a detail is appended, so a new verdict cannot ship a
    // sentence that trails a bare full stop or swallows what the comparison found.
    auto const withDetail = [&comparison](std::string sentence) {
        return comparison.detail.empty() ? std::move(sentence) : std::format("{} -- {}", sentence, comparison.detail);
    };

    switch (comparison.verdict)
    {
        case HitVerdict::NotChecked:
        case HitVerdict::Matched:
            return {};
        case HitVerdict::Mismatched:
            // Says what was done about it, not only what was found. A line reporting a
            // wrong object without saying which one was linked leaves a reader unable
            // to decide whether the build they are holding is trustworthy.
            return withDetail(
                std::format("pace-cc: WRONG OBJECT served for key {} -- the cache's object differs from what "
                            "this compiler produces from this source. Using the freshly compiled one; the cached "
                            "entry is wrong and this build is unaffected",
                            key));
        case HitVerdict::Inconclusive:
            return withDetail(std::format("pace-cc: could not verify the hit for key {} -- the fresh compile or the "
                                          "comparison did not complete. Nothing is known about the cached object either way",
                                          key));
        case HitVerdict::Unsupported:
            // NOT phrased as a finding about the cache, and that is the whole point of
            // the state: an operator who reads this as a mismatch turns verification
            // off, and the class it guards goes invisible again.
            return withDetail(std::format("pace-cc: cannot verify hits for this toolchain, so the hit for key "
                                          "{} was neither confirmed nor faulted",
                                          key));
        case HitVerdict::FreshCompileFailed:
            return withDetail(std::format("pace-cc: VERIFY FAILED for key {} -- the fresh compile of this source "
                                          "failed, so the served object cannot be what this compiler produces from it; "
                                          "the served object was kept for this build, and the entry is suspect",
                                          key));
        case HitVerdict::ForeignBuildPath:
            // Reported, never silent -- the outcome is still a verify mismatch -- and
            // never called wrong: the place it was built is the whole difference, and the
            // cache serves that across checkouts on purpose (#1787). Phrased so a script
            // can tell it from WRONG OBJECT.
            return withDetail(std::format("pace-cc: CROSS-CHECKOUT hit for key {} -- the cached object was built in "
                                          "another checkout or on another machine, which the cache shares by design "
                                          "(#203). Using the freshly compiled one; the cached entry is kept",
                                          key));
        case HitVerdict::WrongDependencies:
            return withDetail(std::format("pace-cc: WRONG DEPENDENCIES served for key {} -- the cached dependency "
                                          "record lacks a file this compile reads, so a change to it would not have "
                                          "rebuilt this object. Using the freshly compiled object and its record; the "
                                          "cached entry is wrong and this build is unaffected",
                                          key));
        case HitVerdict::OutputDiffers:
            return withDetail(std::format("pace-cc: DIFFERENT OUTPUT replayed for key {} -- the cached object and its "
                                          "dependencies are right, and the compiler's messages are not the ones this "
                                          "compile prints. The cached entry is kept",
                                          key));
        case HitVerdict::Nondeterministic:
            // Not a finding about the cache either (#1758): the compiler disagreed with
            // ITSELF, so the served object's difference proves nothing. Said, so a reader
            // does not mistake it for a clean verification, and phrased so a script can
            // tell it from WRONG OBJECT.
            return withDetail(std::format("pace-cc: NONDETERMINISTIC compiler for key {} -- two fresh compiles of "
                                          "this source differ, so the hit was neither confirmed nor faulted and the "
                                          "cached entry is kept",
                                          key));
    }
    return {};
}

HitComparison RestoreServedObject(std::filesystem::path const& aside,
                                  std::filesystem::path const& served,
                                  IAtomicWriteFiles& files)
{
    auto const inconclusive = [](std::string detail) {
        return HitComparison { .verdict = HitVerdict::Inconclusive,
                               .comparison = std::nullopt,
                               .detail = std::move(detail) };
    };
    auto const bytes = ReadFileBytes(aside);
    if (!bytes.has_value())
        return inconclusive(std::format("the served object could not be read back, so it was not put back; it is kept at {}",
                                        aside.string()));
    if (auto const written = WriteFileAtomically(served, *bytes, CurrentProcessId(), files); !written.has_value())
        return inconclusive(std::format("the served object could not be put back at {} (the {} failed); it is kept at {}",
                                        served.string(),
                                        AtomicWriteStepName(written.error()),
                                        aside.string()));
    files.Remove(aside);
    return inconclusive({});
}

HitComparison RestoreServedOutputs(std::span<SetAside const> files, IAtomicWriteFiles& disk)
{
    HitComparison restored { .verdict = HitVerdict::Inconclusive, .comparison = std::nullopt, .detail = {} };
    for (auto const& file: files)
    {
        restored = RestoreServedObject(file.aside, file.served, disk);
        if (!restored.detail.empty())
            break;
    }
    return restored;
}

} // namespace Pace::Cc
