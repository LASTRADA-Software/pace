// SPDX-License-Identifier: Apache-2.0
//
// pace-cc — an sccache-style compiler launcher over the pace-kv 0xFC
// compile-cache protocol.
//
// Invoked as `pace-cc <compiler> <args...>` (e.g. via
// CMAKE_CXX_COMPILER_LAUNCHER). On a cache HIT it reproduces the object file
// and replays the compiler's stdout/stderr (localizing /showIncludes header
// paths to this machine's layout) so the build behaves as if it compiled. On a
// MISS it has a worker compile it when a scheduler is configured and otherwise
// runs the real compiler, stores the canonicalized result, and passes the output
// through. A cache error does not end the invocation — the compile is still
// dispatched, because a cache and a compile fleet are two services and an answer
// about one is not an answer about the other — and (when PACE_VERBOSE is
// set) it prints a one-line diagnostic. The build never breaks because the cache
// is unavailable, and it does not stop distributing either.
//
// Config (environment):
//   PACE_ADDR       host:port of the cache; defaults to 127.0.0.1:6674,
//                        empty disables caching
//   PACE_SOURCE_DIR checkout source root (for keying + canonicalization)
//   PACE_BINARY_DIR build output root
//   PACE_PREFETCH_GROUP     optional prefetch group id (default "default")
//   PACE_VERBOSE    if set, print fall-back diagnostics to stderr
//   PACE_NO_STATS   if set, do not record invocations to the statistics log
//   PACE_NO_DIRECT  if set, disable direct mode (always preprocess)
//   PACE_TIMEOUT    deadline for one WHOLE cache exchange, request to last
//                        byte of the reply (default 10s; 0s = unbounded)
//   PACE_DISPATCH_TIMEOUT
//                        deadline for one whole COMPILE exchange with a worker
//                        (default 10min; 0s = unbounded). Separate from the
//                        one above because a compile is bounded by how long a
//                        compiler runs, not by a round trip (#223).
//   PACE_DISPATCH_IDLE
//                        deadline on SILENCE during that exchange (default 30s;
//                        0s = unbounded). All three are durations. A running compile pulses at its
//                        client every few seconds, so this bounds how long the
//                        worker may say NOTHING -- the one failure keepalive
//                        cannot see (#245).
//
// The statistics log is located from the usual per-user state variables rather
// than one of our own: LOCALAPPDATA on Windows, else XDG_STATE_HOME or HOME.
//
// Run `pace-cc --help` for the flag and environment reference, and
// `--show-stats` for the recorded per-machine cache statistics. The accepted
// flags live in one table in LauncherCli.cpp, which also renders that help.
//
// Contains no project-specific data; it compiles whatever it is pointed at.

#include "AtomicFile.hpp"
#include "CacheDecision.hpp"
#include "CacheKey.hpp"
#include "CacheProtocol.hpp"
#include "CmdLine.hpp"
#include "CompilerEnvironment.hpp"
#include "DependencyOutput.hpp"
#include "DependencyProbe.hpp"
#include "DirectManifest.hpp"
#include "Dispatch.hpp"
#include "ExtraOutputs.hpp"
#include "FileBytes.hpp"
#include "HitVerification.hpp"
#include "IProcessRunner.hpp"
#include "InputFiles.hpp"
#include "InputWitness.hpp"
#include "LauncherCli.hpp"
#include "LocalCeiling.hpp"
#include "MarkerDiscovery.hpp"
#include "MissFlow.hpp"
#include "NotePathCollapse.hpp"
#include "OomVictimExec.hpp"
#include "ParallelFor.hpp"
#include "PathResolve.hpp"
#include "ReachabilityMemo.hpp"
#include "ReactorExchange.hpp"
#include "RefusalNotice.hpp"
#include "ReplayGuard.hpp"
#include "ReplayVerification.hpp"
#include "ResponseFiles.hpp"
#include "RootBinding.hpp"
#include "RootReconciler.hpp"
#include "ShadowCensus.hpp"
#include "Stats.hpp"
#include "StreamGrammar.hpp"
#include "TicketCredentials.hpp"
#include "ToolchainHost.hpp"
#include "ToolchainProbe.hpp"

#include <Pace/CompileCache/CompileValue.hpp>
#include <Pace/CompileCache/PathCanon.hpp>
#include <Pace/Core/EnumTable.hpp>
#include <Pace/Platform/CgroupV2.hpp>
#include <Pace/Platform/Environment.hpp>
#include <Pace/Platform/NarrowText.hpp>
#include <Pace/Platform/Terminal.hpp>
#include <Pace/Protocol/CompileCacheWire.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <ranges>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <core/Ranges.hpp>
#include <core/net/TcpClient.hpp>

#if defined(_WIN32)
    #include <winsock2.h>

    #include <windows.h>

    #include <fcntl.h>
    #include <io.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "Ws2_32.lib")
#endif

namespace
{
using namespace Pace;

// Supplied by the build; defaulted so the tool still compiles standalone.
#if !defined(PACE_CC_VERSION)
    #define PACE_CC_VERSION "unknown"
#endif

namespace Wire = Pace::CompileCacheWire;

// --- config ----------------------------------------------------------------

/// Default deadline for one whole CACHE exchange, overridable with
/// PACE_TIMEOUT.
///
/// Impatient on purpose: a daemon answers a FETCH or a STORE out of memory, so one
/// that has not finished in ten seconds is one this build is better off without.
/// That is what keeps a miss cheap. It is deliberately NOT what bounds a remote
/// compile -- see `Cc::DefaultDispatchTotal` and issue #223.
///
/// Taken FROM `ExchangeBudget`'s own default rather than restated beside it: that
/// default is what `DispatchBudgets::control` and every test that constructs a
/// budget run under, so a number changed here and not there would leave the whole
/// suite asserting the old policy with nothing failing.
constexpr std::chrono::milliseconds DefaultIoTimeout = Cc::ExchangeBudget {}.total;

/// Default ceiling on OPENING a connection, name resolution included.
///
/// A second rather than the I/O timeout's ten, because they bound different
/// things: a cache that has not accepted within a second is one this build is
/// better off without, and a name lookup that hangs would otherwise stall every
/// translation unit with nothing to say why. They used to be one value passed
/// twice.
/// Taken from `ExchangeBudget`'s own default, for the reason above.
constexpr std::chrono::milliseconds DefaultConnectTimeout = Cc::ExchangeBudget {}.connect;

struct Config
{
    std::string addr;
    std::string srcRoot;
    std::string buildTree;
    std::string depsRoot; ///< `PACE_DEPS_DIR`; empty when the build names none.
    std::string prefetchGroup { "default" };
    bool verbose { false };
    bool stats { true };  ///< Record each invocation to the per-user log.
    bool direct { true }; ///< Try the manifest shortcut before preprocessing.

    /// Where `showIncludesMarker` came from.
    ///
    /// Provenance, recorded by the resolution -- never recovered by comparing the value
    /// to the default, which cannot see the operator who typed the default. That is the
    /// config rule from `AGENT.md`, and the cost of breaking it here is specific: an
    /// English toolchain being explicit, or a value correctly copied out of an English
    /// `build.ninja`, would be told "the default; set PACE_MSVC_DEPS_PREFIX" --
    /// advice they have already followed, on the one line this whole setting exists to
    /// emit.
    ///
    /// Three-valued rather than a bool since
    /// [#878](https://github.com/LASTRADA-Software/pace/issues/878) gave the
    /// launcher a way to ASK: "the operator said so", "the compiler said so" and
    /// "nobody said, so English" are three different things to tell an operator
    /// investigating a build that stopped rebuilding, and a bool can carry two.
    ///
    /// `Operator` means a USABLE value was named: a set-but-empty variable collapses to
    /// the default here as it does everywhere else in this file, because an empty prefix
    /// is not one Ninja could match a note against.
    Cc::MarkerSource showIncludesMarkerSource { Cc::MarkerSource::Default };

    /// Verify one hit in every this many, or `VerificationOff` to verify none.
    ///
    /// Off by default and deliberately so: a verified hit costs a whole compile, so
    /// this is for CI, a nightly, or somebody reproducing a report -- never for every
    /// build (#423).
    unsigned verifyRate { Cc::VerificationOff };
    /// Scheduler endpoint for a LEASE when no queue answers, empty when not configured.
    ///
    /// Not the switch for distribution: the queue at `addr` places compiles whether or not
    /// this is set (Ruling 16), and `distribute` turns both off. A scheduler that cannot be
    /// reached costs one failed connect on a miss and then a local compile, which is the
    /// same shape every other cache failure has here.
    std::string schedulerAddr;

    /// `PACE_DISTRIBUTE`: `Off` keeps every miss here, asking no scheduler and no worker (#1745).
    Cc::DistributeSetting distribute { Cc::DistributeSetting::On };

    /// The PASSWORD configured for the cache at `addr` (`PACE_TOKEN`), empty when none
    /// is. Presented to that one endpoint alone: every other machine is shown a machine
    /// ticket this machine's node mints per exchange (`Tickets`), and a token sent there
    /// would stand in for a ticket and admit nobody. Held here rather than read at each
    /// exchange so every round trip on one invocation presents the same thing.
    Cc::Credential credential;
    /// Deadline for one whole exchange with the daemon or the scheduler. The
    /// default keeps a wedged peer from hanging a build while staying far
    /// above any healthy round-trip, including multi-megabyte objects.
    std::chrono::milliseconds ioTimeout { DefaultIoTimeout };
    /// Deadline for one whole COMPILE exchange with a worker, which is bounded by
    /// how long a compiler runs rather than by a round trip. Separate from
    /// `ioTimeout` because the two are different shapes of conversation and one
    /// number served neither (#223).
    std::chrono::milliseconds dispatchTimeout { Cc::DefaultDispatchTotal };

    /// How long a dispatched compile may go SILENT before this client gives up.
    ///
    /// Separate from `dispatchTimeout` because they bound different things: that one
    /// is how slow a compile may legitimately be, this one is how long a worker may
    /// say nothing. Only the second can be short, and only since the worker pulses
    /// (#245).
    std::chrono::milliseconds dispatchIdle { Cc::DefaultDispatchIdle };
    std::chrono::milliseconds connectTimeout { DefaultConnectTimeout };
    /// Largest encoded value the launcher will offer to the daemon; 0 = no
    /// limit. See Cc::IsStorableSize for why this is a client-side policy.
    std::size_t maxStoreBytes { Cc::DefaultMaxStoreBytes };

    /// The prefix a DISPATCHED compile's synthesised `/showIncludes` notes carry --
    /// the build's `msvc_deps_prefix`, not the launcher's own reading marker. Why
    /// those are different questions, and what emitting the wrong one costs, is on
    /// `Cc::RenderShowIncludes`.
    ///
    /// Defaulted to `Cc::IncludeNoteMarker` HERE, which is the only place the two
    /// values ever meet: that keeps one definition of the literal in the tree while
    /// letting the renderer take the marker as a required, undefaulted parameter.
    ///
    /// ONE value with one place that decides it: `Cc::ResolveIncludeNoteMarker` asks the
    /// three sources in `Cc::MarkerSource`'s own order -- the operator's
    /// `PACE_MSVC_DEPS_PREFIX`, then a probe that ASKS the compiler
    /// ([#878](https://github.com/LASTRADA-Software/pace/issues/878)), then this
    /// English default -- and the first that answers lands here, with
    /// `showIncludesMarkerSource` recording which. The enumerator ORDER is the
    /// precedence and `MarkerSourceTable` carries the labels; the resolver spells one
    /// arm per source rather than walking the table, because each source asks a
    /// different question.
    std::string showIncludesMarker { Cc::IncludeNoteMarker };
};

/// Read an environment variable, or a fallback when unset/empty.
///
/// A set-but-empty variable is treated as unset here: every setting below wants
/// "the user gave me something usable", and an empty PACE_ADDR is not an
/// address.
/// @param name The variable to read.
/// @param fallback Returned when the variable is unset or empty.
/// @return The value, or `fallback`.
[[nodiscard]] std::string EnvOr(std::string_view name, std::string_view fallback)
{
    auto value = Pace::ReadEnvironmentVariable(name);
    return value.has_value() && !value->empty() ? std::move(*value) : std::string { fallback };
}

/// Whether an environment variable is set (to any non-empty value).
[[nodiscard]] bool EnvSet(std::string_view name)
{
    return !EnvOr(name, "").empty();
}

/// Read a non-negative integer from the environment.
///
/// Anything unparseable, negative, or carrying trailing junk falls back to
/// `fallback` rather than failing the compile: a typo in a build-system variable
/// must not break the build, which is the same principle as every other cache
/// fall-back. An explicit `0` is honoured, and each caller documents what it
/// means for that setting.
/// @param name Variable to read.
/// @param fallback Value to use when unset or malformed.
/// @return The parsed number, or `fallback`.
[[nodiscard]] std::uint64_t EnvUnsigned(std::string_view name, std::uint64_t fallback)
{
    auto const raw = EnvOr(name, "");
    if (raw.empty())
        return fallback;
    auto value = std::int64_t { 0 };
    auto const* const begin = raw.data();
    auto const* const end = std::next(begin, static_cast<std::ptrdiff_t>(raw.size()));
    auto const [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc {} || ptr != end || value < 0)
        return fallback;
    return static_cast<std::uint64_t>(value);
}

/// Read a duration from the environment (`500ms`, `10min`). `0s` means "no timeout".
/// @param name Variable to read.
/// @param fallback Value to use when unset or malformed -- see `Cc::EnvironmentDuration`.
/// @return The parsed duration, or `fallback`.
[[nodiscard]] std::chrono::milliseconds EnvDuration(std::string_view name, std::chrono::milliseconds fallback)
{
    return Cc::EnvironmentDuration(EnvOr(name, ""), fallback);
}

/// The path-identity seam every root comparison in this file depends on.
///
/// Created once and memoized, so the per-directory cost the resolver documents is
/// paid once per compile rather than once per lookup.
[[nodiscard]] Cc::IPathResolver& PathResolver()
{
    static std::unique_ptr<Cc::IPathResolver> const resolver = Cc::MakePathResolver();
    return *resolver;
}

/// Read the environment into a `Config`.
///
/// @param namedMarker What `PACE_MSVC_DEPS_PREFIX` holds, read once by `main` --
///        which also has to ask about it, and must ask the same value.
/// @param probe The `/showIncludes` marker probe, or nullptr when this invocation must
///        not spawn one, which is almost all of them. `WantsMarkerProbe` decides.
/// @return The configuration this invocation runs under.
[[nodiscard]] Config LoadConfig(std::string_view namedMarker, Cc::IMarkerDiscovery* probe)
{
    Config c;
    // Three-valued on purpose, unlike every other setting here. UNSET means "use
    // the default", which is localhost -- so the launcher caches with no
    // configuration at all against whichever of `pace-kv` or
    // `pace-node` a developer is running, and the node's
    // `--listen-node` defaults to the same address for exactly that reason. SET
    // BUT EMPTY still means *off*, which is the documented opt-out
    // `cmake/portable/CompileCache.cmake` exports, so `EnvOr` -- which collapses the
    // two -- cannot be used here without turning that opt-out into the default.
    //
    // Defaulting to a REMOTE address would be indefensible: every translation unit
    // on a machine with nothing listening would pay a connect timeout in silence.
    // Loopback is not that -- a closed port refuses immediately, no timeout and no
    // round trip -- which is the whole argument for this default and why it could
    // not be any other address.
    auto const configuredAddr = Pace::ReadEnvironmentVariable(Cc::EnvName::Addr);
    c.addr = configuredAddr.has_value() ? *configuredAddr : std::string { Cc::DefaultAddr };
    // Deliberately NOT resolved here. These are the spelling the build system
    // exported, and they stay that way: they are the roots that go on the wire,
    // that the key tokenizes against, and that a hit's replayed paths are built
    // from. RootReconciler holds the resolved forms and uses them only to
    // translate INTO these — see the class comment for why emitting anything else
    // breaks the depfile a build system reads back.
    c.srcRoot = Cc::WithoutTrailingSeparator(EnvOr(Cc::EnvName::SourceDir, ""));
    c.buildTree = Cc::WithoutTrailingSeparator(EnvOr(Cc::EnvName::BinaryDir, ""));
    c.depsRoot = Cc::WithoutTrailingSeparator(EnvOr(Cc::EnvName::DepsDir, ""));
    c.prefetchGroup = EnvOr(Cc::EnvName::PrefetchGroup, "default");
    c.verbose = EnvSet(Cc::EnvName::Verbose);
    c.stats = !EnvSet(Cc::EnvName::NoStats);
    c.direct = !EnvSet(Cc::EnvName::NoDirect);
    c.verifyRate = Cc::ParseVerificationRate(EnvOr(Cc::EnvName::Verify, ""));
    c.ioTimeout = EnvDuration(Cc::EnvName::Timeout, DefaultIoTimeout);
    c.dispatchTimeout = EnvDuration(Cc::EnvName::DispatchTimeout, Cc::DefaultDispatchTotal);
    c.dispatchIdle = EnvDuration(Cc::EnvName::DispatchIdle, Cc::DefaultDispatchIdle);
    c.connectTimeout = EnvDuration(Cc::EnvName::ConnectTimeout, DefaultConnectTimeout);
    // A username without a token is not a credential, and `Credential::Configured`
    // keys on the secret alone — so an operator who sets only PACE_USER gets
    // the same unauthenticated behaviour they had before, rather than an AUTH
    // frame carrying an empty secret that every server would refuse.
    c.schedulerAddr = EnvOr(Cc::EnvName::Scheduler, "");
    c.distribute = Cc::ParseDistribute(EnvOr(Cc::EnvName::Distribute, ""));
    c.credential.username = EnvOr(Cc::EnvName::User, "");
    c.credential.secret = EnvOr(Cc::EnvName::Token, "");
    // Resolved ONCE, through the one table, with the provenance recorded by the
    // resolution rather than inferred later by comparing the value to the default --
    // which cannot see the operator who typed the default, and would tell an English
    // build that explicitly named the English prefix to go and set the variable it had
    // just set.
    //
    // Set-but-empty collapses to the default, as everywhere else here, and that is
    // right rather than merely consistent: an empty `msvc_deps_prefix` is not a prefix
    // Ninja could match a note against -- it would match every line -- so there is no
    // reading of the empty value that is better than the default. The table's
    // `Operator` row asks exactly that question.
    //
    // `MarkerDiscoveryRequest` names no prefix -- it ASKS for one -- and the resolver is
    // what knows that, so the value goes through unmapped. `probe` is null unless
    // `WantsMarkerProbe` said this invocation should pay for one, which is where the cost
    // is kept down: the answer itself must NOT be remembered across invocations (#878).
    auto resolved = Cc::ResolveIncludeNoteMarker(namedMarker, probe);
    c.showIncludesMarker = std::move(resolved.marker);
    c.showIncludesMarkerSource = resolved.source;
    // Clamped, not merely cast: the reader is 64-bit and `std::size_t` need not
    // be, and a truncating cast turns a ceiling somebody raised into a tiny one
    // that silently stops caching almost everything.
    //
    // `max` is parenthesized to defeat windows.h's function-style max() macro,
    // for the same reason Stats.cpp is: this target deliberately does not link
    // the Pace library, and NOMINMAX is defined on that library's target.
    // `std::min<...>` needs no such guard -- the explicit template argument puts
    // a `<` where the macro would need a `(` -- but it is spelled the same way
    // so that dropping the argument later cannot quietly reintroduce this.
    constexpr auto SizeMax = (std::numeric_limits<std::size_t>::max)();
    c.maxStoreBytes = static_cast<std::size_t>(
        (std::min<std::uint64_t>) (EnvUnsigned(Cc::EnvName::MaxStoreBytes, Cc::DefaultMaxStoreBytes), SizeMax));
    return c;
}

/// Whether this launcher has a fleet to ask at all.
///
/// One predicate with one spelling, because two call sites ask it and they must
/// agree: the miss path uses it to decide whether to attempt a dispatch, and the
/// statistics seed uses it to decide between "no scheduler" and "not attempted".
/// Answered differently, a launcher would either report a fleet it never had or
/// stay silent about one it did.
/// @param cfg The launcher configuration.
/// @return True when a scheduler endpoint is configured and distribution is not switched off.
[[nodiscard]] bool DispatchConfigured(Config const& cfg) noexcept
{
    return Cc::GateDistribution(cfg.distribute, Cc::LauncherEndpoints { .cache = cfg.addr, .scheduler = cfg.schedulerAddr })
        .leaseFallback;
}

/// What this invocation ended up doing, for the statistics log.
///
/// Accumulated as the flow proceeds rather than returned through the call chain,
/// so the cache flow keeps its "exit code or fall back" shape; main() writes the
/// record once, at the end. One process handles exactly one compile, so this is
/// per-invocation state rather than shared state — but it is still reached by
/// name instead of passed, so it lives in a single object where every write to
/// the eventual record is visible in one declaration.
struct InvocationRecord
{
    // The three byte-wide members lead, in one run. Not reading order: a byte-wide
    // member between two 8-aligned ones costs seven bytes of padding, which is this
    // tree's layout rule and the one `DispatchRow` states for itself a file away.
    bool verbose = false; ///< PACE_VERBOSE; gates every diagnostic here.

    Cc::Outcome outcome = Cc::Outcome::Unavailable; ///< What `--show-stats` buckets this compile as.

    /// What this invocation did about DISTRIBUTION — a second axis, never a
    /// refinement of `outcome` above. A dispatch failure and a cache failure are two
    /// facts about one compile and an operator fixes them in two different places;
    /// see `Cc::DispatchOutcome`, and #427 for what recording only the first cost.
    ///
    /// Seeded in `main()` from whether a scheduler is configured at all, so a
    /// launcher that never distributes says *no fleet* rather than defaulting into
    /// a claim about one. `TryRemoteCompile` overwrites it on every path out.
    Cc::DispatchOutcome dispatch = Cc::DispatchOutcome::Unknown;

    /// How this invocation's FETCH ended; disengaged when it made none. What a later admission asks
    /// before dialling the node the FETCH just learned is not there.
    std::optional<Cc::CacheOutcomeKind> fetched;

    /// What defended the compile this launcher last ran itself against memory (#1770); disengaged when it ran none.
    std::optional<Cc::LocalDefenseReport> localDefense;

    /// Fall-back reason. Empty on a hit; usually empty on a miss, but see
    /// `ReportCrossedReply` for the one miss that carries one.
    std::string outcomeDetail;
    /// Why distribution did not help, under `RecordFallback`'s fixed-string rule.
    /// Empty when there is nothing to explain.
    std::string dispatchDetail;
    /// What to act on about `dispatchDetail` -- the refused argument, in the refusing
    /// end's own words. Recorded and never tallied; see `Cc::Record::dispatchSpecifics`.
    std::string dispatchSpecifics;
    std::uint64_t valueBytes = 0; ///< Cached payload size; 0 when nothing moved.

    /// How long the fleet queue held this compile, in milliseconds. Disengaged when no queue did: no
    /// reading, which is not a wait of zero.
    std::optional<std::uint64_t> queuedMs;
    /// The peak memory the compile measured, children included. Disengaged when it was not measured.
    std::optional<std::uint64_t> peakMemoryBytes;

    std::uint64_t preprocessMs = 0; ///< Deriving the key (preprocess + compiler id).
    std::uint64_t cacheMs = 0;      ///< Talking to the daemon (connect + transfer).

    /// Direct-mode accounting: how long the manifest shortcut took, and whether it
    /// succeeded (so the report can separate a direct hit from a preprocessed one).
    std::uint64_t directMs = 0;
    bool directHit = false;
};

/// Milliseconds elapsed since `start`, for the phase counters above.
[[nodiscard]] std::uint64_t MsSince(std::chrono::steady_clock::time_point start)
{
    auto const delta = std::chrono::steady_clock::now() - start;
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(delta).count());
}

/// Print a one-line fall-back diagnostic when PACE_VERBOSE is set, without
/// touching the recorded outcome. For diagnostics issued AFTER the outcome is
/// already decided — a miss that compiled successfully but could not be stored
/// is still a miss, and recording it as a cache failure would inflate the
/// "unavailable" bucket in `--show-stats` and hide the real cause.
/// @param verbose Whether PACE_VERBOSE was set; `InvocationRecord::verbose`.
/// @param reason The diagnostic text.
///
/// Takes the FLAG and not the record, deliberately. This reads one bool and writes
/// to stderr -- it contributes nothing to the eventual statistics line -- and
/// `Notice` below parks its sink in a function-local `static`, where a captured
/// `InvocationRecord const&` would outlive the call that supplied it. Trading the
/// ambient global for a dangling reference is not a fix; a `bool` captured by value
/// has no such hazard (#60).
void Note(bool verbose, std::string_view reason)
{
    if (verbose)
        std::cerr << "pace-cc: " << reason << '\n';
}

/// The fixed `--show-stats` reason for a stored value this build could not decode.
///
/// Two reasons rather than one, for the same argument `DescribeOutcome` makes about
/// a daemon's refusal words: a value written under another generation is not a
/// damaged one, and an operator does different things about them. A mixed-version
/// fleet is a rolling upgrade in progress and ends by itself, while a malformed
/// value is a defect somebody has to look at — and a fleet is permanently
/// mid-upgrade, so this is the ordinary case rather than the exotic one (#483).
/// Lumping them together makes the tally say "the cache is broken" for a cache that
/// is merely being upgraded.
///
/// Both are FIXED strings under `RecordFallback`'s rule. Which generations were
/// involved varies per compile, so it goes in a `Note` beside the call rather than
/// into a tally that would then hold a row per invocation.
///
/// The classification is `IsForeignGeneration`, never a comparison against an error
/// code spelled out here: the decoder owns which refusal means what, and a launcher
/// restating it is the second place for that rule to drift.
///
/// @param error What `DecodeCompileValue` refused with.
/// @return The reason to record.
[[nodiscard]] std::string_view DecodeFailureReason(ProtocolError const& error) noexcept
{
    return IsForeignGeneration(error) ? "fetch decoded another generation's value" : "fetch decoded malformed";
}

/// Say, under `PACE_VERBOSE`, that a stored value would not decode.
///
/// A rolling upgrade otherwise presents as an endlessly cold cache with no
/// diagnostic, which is the shape this wire has already recorded paying for once.
/// The decode error's own context names both generations, so nothing here has to
/// restate them.
///
/// @param record The invocation record; read here, never written.
/// @param what  Which fetch this was, so two sites are told apart in a build log.
/// @param error What `DecodeCompileValue` refused with.
void NoteUndecodableValue(InvocationRecord const& record, std::string_view what, ProtocolError const& error)
{
    Note(record.verbose, std::format("{} could not be decoded ({})", what, error.context));
}

/// The ways the cache can fail to serve a compile, as far as anybody outside this
/// file can tell them apart.
///
/// A row per kind BESIDE the three reporting functions, not instead of them, and
/// the split is deliberate: the row carries the three facts that have to move
/// together and used to be paired by hand, while the wrapper carries the one thing
/// a table cannot -- its RETURN TYPE, which is what stops a call site announcing
/// one continuation and taking the other. A fall-back reason distinguishes "deliberately not cacheable" from "the
/// cache let us down" — an operator acts on the second and cannot act on the first,
/// so `--show-stats` separates them — and the sentence has to say the same thing
/// the outcome does at both ends of it. "cache unavailable" is a claim about the
/// cache and is simply untrue of a refusal, which is the "a refusal reported under
/// the wrong reason sends an operator to fix something that was never wrong" rule
/// this tree records elsewhere; and "running real compiler" is a claim about what
/// happens next, which stopped being true of a cache failure at issue #236.
///
/// The classification used to be derived by sniffing the reason text for a
/// `uses __TIME__` prefix, which cannot survive a second deliberate reason: the
/// next one is counted as a cache failure, inflating the very bucket somebody
/// investigates.
enum class Fallback : std::uint8_t
{
    /// The cache let us down and the cache flow ends here.
    Unavailable,
    /// The cache let us down and the invocation carries on — a worker may still
    /// compile this, and the local compiler is only what happens if none does.
    UnavailableCarryOn,
    /// This translation unit is one the launcher deliberately will not cache.
    Uncacheable,
    Last
};

/// How one fall-back kind is reported and recorded.
///
/// The two byte-wide members sit together at the end rather than in reading order,
/// which is this tree's layout rule wherever a struct mixes them with pointers.
struct FallbackRow
{
    std::string_view leadIn;       ///< What kind of non-answer this is.
    std::string_view continuation; ///< What happens next, ending the same line.
    Fallback kind {};              ///< Which case this row describes.
    Cc::Outcome outcome {};        ///< How `--show-stats` buckets it.
};

constexpr EnumTable<Fallback, FallbackRow> FallbackTable { {
    FallbackRow { .leadIn = "cache unavailable",
                  .continuation = "running real compiler",
                  .kind = Fallback::Unavailable,
                  .outcome = Cc::Outcome::Unavailable },
    FallbackRow { .leadIn = "cache unavailable",
                  .continuation = "compiling this translation unit anyway",
                  .kind = Fallback::UnavailableCarryOn,
                  .outcome = Cc::Outcome::Unavailable },
    FallbackRow { .leadIn = "not caching",
                  .continuation = "running real compiler",
                  .kind = Fallback::Uncacheable,
                  .outcome = Cc::Outcome::Uncacheable },
} };
static_assert(RowsInEnumeratorOrder(FallbackTable, &FallbackRow::kind),
              "FallbackTable must hold exactly one row per Fallback kind, in enumerator order");

/// @param kind The fall-back kind. @return Its row.
[[nodiscard]] constexpr FallbackRow const& RowFor(Fallback kind) noexcept
{
    return FallbackTable[static_cast<std::size_t>(kind)];
}

/// Record that the cache did not serve this compile, and say why.
///
/// OVERWRITES the recorded outcome, so it is only for a compile the cache has not
/// answered for. Once a HIT or MISS has been traced, use Note() instead.
///
/// @param record The invocation record this updates.
/// @param kind   Which fall-back this is; its row supplies everything but the reason.
/// @param reason The fall-back reason, recorded as the statistics detail. A FIXED
///               string wherever one will do: `--show-stats` tallies these, so one
///               carrying a path or a key produces a row per compile instead of a
///               row per cause, and variable detail goes in a Note() beside the
///               call. A daemon's own refusal words are the admitted exception,
///               for the reason `DescribeOutcome` gives: they are bounded by
///               cause, and lumping a version mismatch in with an unreachable
///               daemon is what makes the tally useless.
void RecordFallback(InvocationRecord& record, Fallback kind, std::string_view reason)
{
    auto const& row = RowFor(kind);
    record.outcome = row.outcome;
    record.outcomeDetail = reason;
    if (record.verbose)
        std::cerr << "pace-cc: " << row.leadIn << " (" << reason << "); " << row.continuation << '\n';
}

/// **The question both spellings answer: does the cache now hold a value that must
/// be REPLACED?**
///
/// That is the whole distinction, and it is a property of the OUTCOME rather than a
/// preference of the call site (#910):
///
///   * **Nothing to replace** -> `Warn`. The cache was never reached, or reached and
///     holds nothing this build must overwrite. Returning `std::nullopt` reaches
///     `RunPassthrough`: a plain compile with NO STORE, which is correct precisely
///     because there is nothing to store over.
///   * **An unusable value is sitting under this key** -> `WarnAndCarryOn`. Falling
///     through to the MISS path is what lets its STORE overwrite the bad value.
///
/// Getting it backwards once cost a **permanently dead cache**: a
/// `CompileValueVersion` bump does not move the key, so a foreign-generation value
/// stays under the key the new build computes -- fetched, refused, and with
/// `Warn` never overwritten. After a bump that is every key in the cache, presenting
/// as a slow build with a `--show-stats` reason nobody reads.
///
/// The audit that made this a rule rather than one line, over every call site:
///
/// | site                        | cache holds        | spelling         |
/// |-----------------------------|--------------------|------------------|
/// | cache not configured        | nothing            | `Warn`           |
/// | preprocess failed           | nothing (no key)   | `Warn`           |
/// | object could not be written | a GOOD entry       | `Warn`           |
/// | daemon refused the fetch    | unknown, unreached | `WarnAndCarryOn` |
/// | fetch exchange failed       | unknown, unreached | `WarnAndCarryOn` |
/// | fetched value undecodable   | an UNUSABLE value  | `WarnAndCarryOn` |
///
/// Neither the compiler nor the suite can check this -- both spellings type-check,
/// and `main.cpp` is in no test target (#909). `check-cache-flow-continuations.sh`
/// therefore requires every call site to be CLASSIFIED, so a new outcome cannot
/// choose by omission.

/// Report that the cache could not serve this compile, and end the cache flow.
///
/// **The return value is the continuation, so the line cannot lie about it.** The
/// row above promises the operator that the real compiler runs next; returning
/// `std::nullopt` is how that happens, and making it this function's result means
/// the only spelling at a call site is `return Warn(...)`. Announcing one
/// continuation and taking the other was previously a thing a caller could do by
/// accident, and issue #236 is what it costs.
/// @param record The invocation record this updates.
/// @param reason The fall-back reason, under `RecordFallback`'s fixed-string rule.
/// @return Always `std::nullopt` — "fall back to a plain real compile".
[[nodiscard]] std::optional<int> Warn(InvocationRecord& record, std::string_view reason)
{
    RecordFallback(record, Fallback::Unavailable, reason);
    return std::nullopt;
}

/// Report that the cache is out of the picture for the rest of this invocation,
/// which continues without it.
///
/// The same bucket `Warn` records — an operator still has to see that the cache is
/// broken, and `--show-stats` still ranks the reason — with a different line,
/// because the two facts came apart. A daemon that refused, and one that was never
/// reached, both leave this launcher holding a key and a fleet that knows nothing
/// about either, so the compile goes on being attempted, remotely first. It
/// returns nothing for the same reason `Warn` returns `std::nullopt`.
/// @param record The invocation record this updates.
/// @param reason The fall-back reason, under `RecordFallback`'s fixed-string rule.
void WarnAndCarryOn(InvocationRecord& record, std::string_view reason)
{
    RecordFallback(record, Fallback::UnavailableCarryOn, reason);
}

/// Report that this compile is deliberately not cacheable.
///
/// The refusal half: the cache is working, and this translation unit is one the
/// launcher will not cache — because it could never hit (a time macro), or
/// because caching it could not be made truthful (a path that is neither keyed
/// nor guarded, issue #104).
/// @param record The invocation record this updates.
/// @param reason The refusal reason, under `RecordFallback`'s fixed-string rule.
/// @return Always `std::nullopt`, as `Warn` does and for the same reason.
[[nodiscard]] std::optional<int> Decline(InvocationRecord& record, std::string_view reason)
{
    RecordFallback(record, Fallback::Uncacheable, reason);
    return std::nullopt;
}

/// Record what this invocation did about DISTRIBUTION.
///
/// A separate recorder from `RecordFallback` rather than a parameter on it, because
/// the two axes are independent: a compile that missed the cache and then failed to
/// dispatch has to say BOTH, and a single recorder would make each call overwrite
/// the other's half. Before this axis existed, every non-answer from `Dispatch`
/// reached only a verbose-gated `Note` and the record said nothing at all -- so a
/// fleet in which every dispatch failed produced an ordinary miss rate and total
/// silence ([#427](https://github.com/LASTRADA-Software/pace/issues/427)).
/// @param record The invocation record this updates.
/// @param recording The state and its FIXED tally reason; see `Cc::RecordingFor`.
void ApplyDispatchRecording(InvocationRecord& record, Cc::DispatchRecording const& recording)
{
    record.dispatch = recording.outcome;
    record.dispatchDetail = recording.reason;
}

/// What a refusal to dispatch answers, whatever the caller was asked for.
///
/// "Compile it where you are" is the same answer to every caller of `DeclineDispatch` -- no compile
/// from a worker, no refusal to hand back to a queue -- so the one value converts to what they return
/// rather than each caller spelling its own empty. `PlanDispatch` is not one: its refusal is a value
/// the caller records when it is true to (`PlanRefusal`).
struct Declined
{
    /// @return An admitted dispatch that produced no compile and no refusal for the queue.
    [[nodiscard]] constexpr operator Cc::AdmittedDispatch() const noexcept
    {
        return {};
    }
};

/// Record that distribution did not serve this compile, and end the attempt.
///
/// **The return value is the continuation, so a call site cannot record one thing
/// and do another.** The cache axis learnt this: `Warn` returns `std::nullopt`
/// precisely so the only spelling is `return Warn(...)`, and issue #236 is what the
/// loose shape cost. Recording and returning as separate statements is the same trap
/// one axis over — a branch added later that forgets the record does not leave a
/// blank, it leaves the `main()` seed, so a refusal THIS launcher made is reported
/// as `NotAttempted`. That is a false claim rather than a gap, and an invisible one:
/// `NotAttempted` neither prints a line of its own nor moves the dispatch rate.
///
/// @param record The invocation record this updates.
/// @param recording What to record.
/// @param note The verbose line, or `std::nullopt` when the caller has already
///        announced this itself. The line's variable half — an offending flag, a
///        worker's endpoint, an exit code — lives HERE and never in the tally
///        reason, which is what keeps the tally one row per cause rather than one
///        row per machine. The exact wordings are asserted by `dist-compile-e2e`.
/// @return Always a `Declined` — "compile this translation unit locally".
[[nodiscard]] Declined DeclineDispatch(InvocationRecord& record,
                                       Cc::DispatchRecording const& recording,
                                       std::optional<std::string> note)
{
    ApplyDispatchRecording(record, recording);
    if (note.has_value())
        Note(record.verbose, *note);
    return {};
}

/// The dispatch recording for a refusal this LAUNCHER made, before the fleet was
/// ever asked.
///
/// `Refused`, never `Declined`: the fleet was not involved, so this says nothing
/// about it and is fixed on this machine. Reported as a fleet refusal it would send
/// an operator to look at capacity for a command line that was never sent.
/// @param reason The FIXED tally reason. @return The recording.
[[nodiscard]] constexpr Cc::DispatchRecording RefusedHere(std::string_view reason) noexcept
{
    return Cc::DispatchRecording { .reason = reason, .outcome = Cc::DispatchOutcome::Refused };
}

/// The dispatch recording for a compile a worker RAN and this client threw away.
///
/// `Discarded` rather than `Dispatched` with a caveat in the reason: the reports
/// rate `Dispatched` against what was asked of the fleet, so a fleet whose every
/// result was discarded would headline 100% dispatched. See `Cc::DispatchOutcome`.
/// @param reason The FIXED tally reason. @return The recording.
[[nodiscard]] constexpr Cc::DispatchRecording Discarded(std::string_view reason) noexcept
{
    return Cc::DispatchRecording { .reason = reason, .outcome = Cc::DispatchOutcome::Discarded };
}

/// The fixed reason `--show-stats` tallies a crossed worker reply under.
///
/// Fixed, under `RecordFallback`'s rule: the endpoint and the two digests are what
/// an operator acts on but they differ per compile, so tallying them would produce
/// a row per translation unit instead of a row per cause. They ride the announced
/// line instead.
constexpr std::string_view CrossedReplyReason = "a worker answered about a different compile";

/// The reason recorded for a dispatched compile whose reply the worker its grant named did not
/// sign (W-4): `UnauthenticatedReplyReason`'s place beside `CrossedReplyReason`, for its reason.
constexpr std::string_view UnauthenticatedReplyReason = "a reply was not signed by the worker its grant named";

/// The dispatch statuses that are a DEFECT rather than a fleet declining, each with the reason
/// recorded on the cache axis and said unconditionally: a table, so a third such status is a row.
struct RefusedReplyRow
{
    Cc::DispatchStatus status; ///< What `Dispatch` returned.
    std::string_view reason;   ///< What the record and the stderr line say.
};

/// One row per refused-reply status.
constexpr std::array RefusedReplyRows {
    RefusedReplyRow { .status = Cc::DispatchStatus::Mismatched, .reason = CrossedReplyReason },
    RefusedReplyRow { .status = Cc::DispatchStatus::Unauthenticated, .reason = UnauthenticatedReplyReason },
};

/// Report that a worker's reply did not belong to the request that asked for it,
/// and that this client refused it (#280).
///
/// **Announced unconditionally, unlike every other fall-back here.** The rest are a
/// fleet declining to help — a scheduler with nobody free, a worker that went away —
/// and an operator has nothing to fix; those are `--verbose` material. This one says
/// a machine produced an object for work nobody asked it to do, which is a defect,
/// and it is the failure class this project fears most: accepted, it would be a
/// wrong object under a correct key, stored, and then served to every other machine
/// that fetches that key. A correctness alarm and a "distribution did not help
/// today" note must not share a verbosity level.
///
/// **This line and `--show-stats` are the complete set of places the fact can live,
/// and no fleet-wide aggregate of it exists or can.** Only the client can detect a
/// crossed reply — a worker that knew its reply was crossed would not have sent it,
/// so the server has nothing to count — and the client is `pace-cc`, one
/// short-lived process per translation unit with no metrics sink. A
/// `MetricsCatalog` row would therefore be a `/metrics` series reading a permanent
/// zero *while the defect fires*, which misinforms an operator rather than merely
/// failing to inform one. Do not add one; add a way for a client to report it, or
/// leave it here.
///
/// **The outcome is deliberately not touched.** The cache answered honestly and
/// this translation unit is still a MISS that the local compiler will serve and the
/// daemon will store; what failed was a worker. Recording it as `Unavailable` would
/// blame the cache and file the source under "never cached", both untrue.
/// @param record The invocation record this updates.
/// @param detail What the dispatch saw — the worker and the two correlations.
/// @param reason Which defect: a `RefusedReplyRows` row's reason.
void ReportRefusedReply(InvocationRecord& record, std::string_view reason, std::string_view detail)
{
    record.outcomeDetail = reason;
    std::cerr << "pace-cc: " << reason << " (" << detail
              << "); refusing that object and compiling this translation unit locally\n";
}

/// Emit the outcome trace line (stderr) when PACE_VERBOSE is set. Useful in
/// real use to see the cache working, and the signal the E2E harness asserts on.
///
/// The word printed is the one the statistics log records, `Cc::ToStringView`'s, so
/// the trace and `--show-stats` cannot name one compile two ways.
/// @param record The invocation record this updates.
/// @param outcome What this compile was: a hit, a miss, or a hit the verifier rejected.
/// @param key The key it was decided under.
/// @param qualifier Said after the key, or empty.
void TraceOutcome(InvocationRecord& record, Cc::Outcome outcome, std::string_view key, std::string_view qualifier)
{
    record.outcome = outcome;
    record.outcomeDetail.clear();
    if (record.verbose)
        std::cerr << "pace-cc: " << Cc::ToStringView(outcome) << " key=" << key << qualifier << '\n';
}

/// Report a daemon refusal on a best-effort side-channel operation.
///
/// Only a refusal is worth a line. A miss is the normal case, and a transport
/// failure is already covered by the caller's own fall-back reason; a refusal is
/// the one outcome meaning the daemon is reachable, answered, and declined —
/// including the version mismatch that would otherwise leave the cache silently
/// useless for an entire build with nothing at all to show for it.
/// @param record The invocation record; read here, never written.
/// @param outcome The completed exchange.
/// @param missing Why that exchange presented no ticket, when one was due; `RecordedReason` says
///        it in place of the refusal it caused.
/// @param what Short label for the operation, e.g. "STORE (raw)".
/// @param key The key involved.
void WarnIfRejected(InvocationRecord const& record,
                    Cc::CacheOutcome const& outcome,
                    std::optional<Cc::MintFailure> missing,
                    std::string_view what,
                    std::string_view key)
{
    if (outcome.kind != Cc::CacheOutcomeKind::Rejected)
        return;
    Note(record.verbose, std::format("{} key={} {}", what, key, Cc::RecordedReason(outcome, missing)));
}

/// Report a compile whose roots do not describe it at all.
///
/// Gated on PACE_VERBOSE like every other launcher diagnostic, and that is a
/// deliberate reversal: this started ungated, on the reasoning that issue #66's
/// defect is invisible and a diagnostic nobody enables is as silent as none. Two
/// rounds of narrowing failed to find a condition that means "broken" reliably
/// enough to justify four unsilenceable lines on the compiler's stderr for every
/// translation unit. A source outside both roots is an ordinary CMake layout —
/// `add_subdirectory(../shared shared)`, a superbuild, ExternalProject — not a
/// misconfiguration, and a message that cries wolf on a healthy build is the one
/// that gets ignored when it is right. What tipped it: `RootReconciler` now
/// REPAIRS the mismatch rather than merely detecting it, so this is a backstop for
/// a spelling the resolver could not reconcile, not the mechanism.
///
/// The condition is still narrower than "nothing was keyed", and the difference is
/// the SOURCE. `/showIncludes` never names the primary source, so on MSVC a
/// translation unit including only third-party headers outside the roots reports
/// paths and keys none of them while being perfectly healthy; `0 of 0` is a driver
/// that reported nothing on the preprocess line, a different fault this message
/// would misdescribe.
///
/// @param record The invocation record; read here, never written.
/// @param cfg          Launcher config, for the roots to name.
/// @param sourcePath   The translation unit, as the build system spelled it.
/// @param dependencies The classified dependency set, which carries both counts
///                     this condition needs. Passed whole rather than as a keyed
///                     count beside the raw path vector, so the two cannot be
///                     derived twice and come to disagree — the reason
///                     `DependencySet::Reported` exists at all.
/// @param reconciler   Decides whether the source has a portable form at all.
void NoteIfRootsDoNotDescribeCompile(InvocationRecord const& record,
                                     Config const& cfg,
                                     std::string_view sourcePath,
                                     Cc::DependencySet const& dependencies,
                                     Cc::RootReconciler& reconciler)
{
    if (!dependencies.keyed.empty() || dependencies.Reported() == 0 || reconciler.IsInTree(sourcePath))
        return;

    // The roots next to the source they fail to contain: the mismatch is only
    // visible as a pair, and a list of every reported path would bury it.
    Note(record.verbose,
         std::format("the configured roots do not contain this translation unit, so nothing about this compile is"
                     " portable -- the checkout path stays in the key, a moved header cannot re-key, and the replay"
                     " guard is checking nothing (source root: {}, build tree: {}, source: {})",
                     cfg.srcRoot,
                     cfg.buildTree,
                     sourcePath));
}

// --- process exec -----------------------------------------------------------

/// The one place a "your credential went unchecked" line comes from.
///
/// Constructed here because this file is the composition root, and reached by the
/// same accessor idiom as `ProcessRunner()` and `ToolchainHost()` below. What
/// changed in [#363](https://github.com/LASTRADA-Software/pace/issues/363) is
/// not that the guard exists but WHERE: it used to be a `static bool` inside a
/// function only the cache path called, so the six dispatch consumers -- three in
/// other translation units, one in another executable -- had nothing to report
/// through. The notice now travels with the exchange, so every path reports and none
/// of them has to remember to.
/// @return The process's credential notice.
[[nodiscard]] Cc::CredentialNotice& Notice(bool verbose)
{
    // Captured BY VALUE into a function-local `static`: the notice outlives this
    // call, so a reference to the caller's record would dangle. `verbose` is
    // settled in `main` before any exchange runs, so the snapshot is the same
    // answer the record would have given -- and one process serves one compile,
    // so there is no second record for the first-call-wins rule to get wrong.
    static Cc::CredentialNotice notice { [verbose](std::string_view text) { Note(verbose, text); } };
    return notice;
}

/// The process runner used by every spawn in this file. Created once; the
/// concrete implementation (CreateProcess on Windows, posix_spawn elsewhere)
/// is chosen behind the IProcessRunner seam.
[[nodiscard]] Cc::IProcessRunner& ProcessRunner()
{
    static std::unique_ptr<Cc::IProcessRunner> const runner = Cc::MakeProcessRunner();
    return *runner;
}

/// The real compiler probe, behind the seam `LoadConfig` takes.
///
/// A thin adapter rather than logic: everything it knows is `ProbeIncludeNoteMarker`'s,
/// and it exists so `ResolveIncludeNoteMarker` can be driven in a test with no compiler
/// on the machine.
class CompilerMarkerProbe: public Cc::IMarkerDiscovery
{
  public:
    CompilerMarkerProbe(std::string compiler, Cc::Flavor flavor):
        _compiler { std::move(compiler) },
        _flavor { flavor }
    {
    }

    [[nodiscard]] std::optional<std::string> Discover() override
    {
        return Cc::ProbeIncludeNoteMarker(
            ProcessRunner(), _compiler, Cc::DriverOf(_flavor), Pace::HostNarrowTextPolicy().toolCodePage);
    }

  private:
    std::string _compiler;
    Cc::Flavor _flavor;
};

/// Whether this invocation should ask the compiler for its note prefix.
///
/// **Opt-in, and that is the whole cost control.** A launcher process serves ONE
/// translation unit, and under CMake + Ninja + MSVC `/showIncludes` sits on every compile
/// line -- so "probe whenever nobody named a prefix" means spawning a second compiler for
/// every file in the build, paid on CACHE HITS too, where the entire value of the hit is
/// that no compiler ran. On an English install that buys a rediscovery of
/// `Cc::IncludeNoteMarker`, which is exactly what the default already says.
///
/// Nor can the answer be remembered to amortise it: installing a language pack moves the
/// prefix without moving anything a cache stamp covers, which is `AGENT.md`'s
/// not-cacheable shape -- a stale answer here is a wrong answer that looks right. So the
/// cost is not paid by default and is not spread; an operator whose notes are not English
/// asks for it, by setting `PACE_MSVC_DEPS_PREFIX` to `Cc::MarkerDiscoveryRequest`.
///
/// The other three clauses are facts `ResolveIncludeNoteMarker` cannot know: whether the
/// line parsed at all, whether this compile deals in `/showIncludes` (the only thing the
/// prefix is for -- a GNU driver reports through a depfile and never reads it), and
/// whether this driver can be asked. That last one reads `DriverSpec::family` rather than
/// naming the two MSVC flavors, because the table's own comment says a second spelling of
/// "this is an MSVC driver" is a second thing to keep in step.
///
/// @param cmd The parsed command line.
/// @param named What `PACE_MSVC_DEPS_PREFIX` holds, read once by the caller.
/// @return True when a probe is worth spawning.
[[nodiscard]] bool WantsMarkerProbe(Cc::ParsedCommand const& cmd, std::string_view named) noexcept
{
    if (named != Cc::MarkerDiscoveryRequest)
        return false;
    if (!cmd.ParsedOk() || !cmd.wantShowIncludes)
        return false;
    return Cc::Overlaps(Cc::DriverOf(cmd.flavor).family, Cc::DriverFamily::Msvc);
}

/// The machine's filesystem, registry and environment, as the toolchain probe
/// reaches them. Created once, alongside the process runner and for the same
/// reason: this file is the composition root, so the seams are constructed here
/// and everything below takes them as parameters.
[[nodiscard]] Cc::IToolchainHost& ToolchainHost()
{
    static std::unique_ptr<Cc::IToolchainHost> const host = Cc::MakeToolchainHost();
    return *host;
}

using Cc::CompileRun;

/// Run `argv` with stdout and stderr captured separately.
/// @param argv Full invocation; argv[0] is the compiler.
/// @return Exit code plus both captured streams.
[[nodiscard]] CompileRun RunCaptureSplit(std::span<std::string const> argv)
{
    return ProcessRunner().RunCaptureSplit(argv);
}

/// The compiles this launcher runs itself, under the compile-OOM defense where it can reach it (#1770): inside the
/// local node's compile ceiling where this user may place a compiler there, under the OOM-victim shim wherever there
/// is one. Created once, as `ProcessRunner` is; the preprocess and the probes stay on that one, since the ceiling is
/// for what a compile holds and a launcher's own short spawns hold next to nothing.
/// @return The runner.
[[nodiscard]] Cc::LocalCompileRunner& LocalCompiles()
{
    static auto const victim = Cc::ThisProcessOomVictim();
    static Cc::RendezvousLocator const locator {
        [](std::string_view name) { return ReadEnvironmentVariable(name); },
        [](std::filesystem::path const& path) -> std::optional<std::string> {
            std::ifstream in { path, std::ios::binary };
            if (!in)
                return std::nullopt;
            std::ostringstream text;
            text << in.rdbuf();
            return std::move(text).str();
        },
    };
    static Cc::LocalCompileRunner runner {
        locator,
        [](std::filesystem::path const& compiles) -> std::shared_ptr<Platform::IJobCgroupSource> {
            auto host = std::make_shared<Platform::SystemCgroupHost>();
            // Per process: two launchers' compiles share the node's `compiles/`, and the node's own are `job-<n>`.
            auto prefix = std::format("pace-cc-{}-", host->OwnProcessId());
            return std::make_shared<Platform::CgroupJobSource>(
                std::move(host),
                Platform::CgroupLayout {
                    .delegated = {}, .leaf = {}, .compiles = compiles, .notApplied = {}, .oomdOmitRefused = std::nullopt },
                Platform::CgroupTeardownPolicy {},
                std::move(prefix));
        },
        [](std::shared_ptr<Platform::IJobCgroupSource> cgroups) {
            auto shim = victim.has_value() ? std::optional<Cc::OomVictim> { *victim } : std::nullopt;
            return cgroups != nullptr
                       ? Cc::MakeProcessRunner(std::move(cgroups), std::move(shim), Cc::PeakSource::ResourceUsage)
                       : Cc::MakeProcessRunner(Cc::PeakSource::ResourceUsage, std::move(shim));
        },
        victim.has_value() ? Cc::ShimState::Shimmed : Cc::ShimState::NoShim,
        Cc::CanSpawnIntoCgroups(),
    };
    return runner;
}

/// Run the compile here, under whatever defense this launcher can give it, and record and say which (#1770).
/// @param record The invocation record: what defended the compile lands here.
/// @param argv The compiler's command line.
/// @param placement Whether it may join the local node's ceiling.
/// @return The compile.
[[nodiscard]] CompileRun RunLocalCompile(InvocationRecord& record,
                                         std::span<std::string const> argv,
                                         Cc::LocalPlacement placement)
{
    auto local = LocalCompiles().Run(argv, placement);
    record.localDefense = local.defense;
    auto const& miss = Cc::CeilingMissTable[static_cast<std::size_t>(local.defense.miss)];
    switch (local.defense.defense)
    {
        case Cc::LocalDefense::Ceiling:
            Note(record.verbose, "compiled inside the local node's compile ceiling");
            break;
        case Cc::LocalDefense::ShimOnly:
            Note(record.verbose,
                 std::format("compiled as the first OOM victim only, outside any ceiling: {}", miss.sentence));
            break;
        case Cc::LocalDefense::Unprotected:
        case Cc::LocalDefense::Last:
            Note(record.verbose, std::format("compiled with no memory defense: {}", miss.sentence));
            break;
    }
    return std::move(local.run);
}

/// Say a step a kill for memory made the miss path take (#1770), and record the one the dispatch axis tallies.
///
/// A compile that ends KILLED is said unconditionally: its 137 fails the build, and read as a compiler error it is
/// exactly the misreading the defense exists to prevent.
/// @param record The invocation record. @param step The step.
void NoteKillStep(InvocationRecord& record, Cc::KillStep step)
{
    auto const& row = Cc::KillStepTable[static_cast<std::size_t>(step)];
    if (step == Cc::KillStep::LocalKilledOutside)
        std::cerr << "pace-cc: " << row.sentence << '\n';
    else
        Note(record.verbose, row.sentence);
    if (step == Cc::KillStep::WorkerKilledTwice)
        ApplyDispatchRecording(record, Cc::RecordingFor(Cc::DispatchStatus::Declined, Cc::DeclineCause::KilledTwice));
}

/// Run `argv` with the streams captured separately, asking the compiler to speak
/// English.
///
/// **Only for a spawn whose output nobody but this process reads.** `VSLANG` selects
/// `cl`'s diagnostic language, so this is what makes a compiler's `/showIncludes`
/// notes parseable by a launcher that matches them against an English literal -- and
/// it would just as happily anglicize the warnings a developer reads. A separate
/// entry point rather than a flag on the one above, so that distinction is made at
/// the call site and can be seen there (issue #692).
///
/// `1033` is `en-US`. Best effort by nature: `cl` falls back to whichever language
/// pack IS installed when the requested one is absent, so a caller must still be
/// able to tell from the OUTPUT that the request did not take --
/// `Cc::CarriesUnreadableIncludeNotes` is how.
///
/// **NOT for a spawn that asks what the BUILD's own compiles print.** That is the
/// opposite question, and this helper is the obvious thing to reach for while asking it:
/// the build's compiles are not VSLANG-forced, so a probe routed through here would
/// discover English on every machine on earth and report it with confidence -- a
/// confident wrong signal, which is worse than no signal. `Cc::ProbeIncludeNoteMarker`
/// (#878) is the one caller that had to decline it, and it uses the ordinary runner for
/// exactly this reason. The rule is: English-force a spawn whose output only THIS
/// process reads, never one whose output is a model of what somebody else's will say.
/// @param argv Full invocation; argv[0] is the compiler.
/// @return Exit code plus both captured streams.
[[nodiscard]] CompileRun RunCaptureSplitInEnglish(std::span<std::string const> argv)
{
    std::array<Cc::EnvironmentAssignment, 1> const english { {
        { .name = "VSLANG", .value = "1033" },
    } };
    return ProcessRunner().RunCaptureSplit(argv, english);
}

/// Replay captured child bytes on one of our own streams verbatim.
///
/// Writes through the C `FILE*` in binary mode rather than `std::cout`/`std::cerr`:
/// the captured bytes already contain the compiler's own CRLF line endings, and a
/// text-mode stream would translate each '\n' again, emitting CR CR LF. That shows
/// up as a blank line between every real line and corrupts the /showIncludes bytes
/// Ninja parses for dependencies.
void ReplayVerbatim(std::string_view bytes, std::FILE* stream)
{
    if (bytes.empty())
        return;
#if defined(_WIN32)
    int const previousMode = _setmode(_fileno(stream), _O_BINARY);
#endif
    std::fwrite(bytes.data(), 1, bytes.size(), stream);
    std::fflush(stream);
#if defined(_WIN32)
    if (previousMode != -1)
        _setmode(_fileno(stream), previousMode);
#endif
}

/// Replay a captured stdout/stderr pair verbatim on our own streams.
void ReplayStreams(std::string_view out, std::string_view err)
{
    // Flush the iostreams first: our own diagnostics go through std::cerr, and
    // mixing them with these raw writes would otherwise reorder the output.
    std::cout.flush();
    std::cerr.flush();
    ReplayVerbatim(out, stdout);
    ReplayVerbatim(err, stderr);
}

/// Replay a plain compile's streams on this process's own and return its exit code.
///
/// The notes are collapsed here too, and that is not belt-and-braces: one caller is a fully PARSED
/// compile that `RunCached` declined (a `__TIME__`, a drive-relative path, an over-size value, a dead
/// daemon), which emits exactly the notes the cached path would have and fails the build the same
/// way if one of them is over Ninja's limit.
///
/// @param run     The compile.
/// @param grammar The grammar this driver's captured text carries.
/// @param marker  The prefix this build's `/showIncludes` notes carry.
/// @return The exit code, a spawn failure normalized to 1.
[[nodiscard]] int ReplayPlainCompile(Cc::CompileRun const& run, PathCanon::Grammar grammar, std::string_view marker)
{
    ReplayStreams(Cc::CollapseNotePaths(run.out, grammar, marker), Cc::CollapseNotePaths(run.err, grammar, marker));
    return run.exitCode == Cc::NotSpawned ? 1 : run.exitCode;
}

/// Add one admission's wait to what the invocation has already recorded.
/// @param total What is recorded; disengaged when no queue held this compile yet.
/// @param more Another admission's wait; disengaged when none held it.
void AddQueued(std::optional<std::uint64_t>& total, std::optional<std::uint64_t> more) noexcept
{
    if (more.has_value())
        total = total.value_or(0) + *more;
}

/// What a hit replayed beside its object, and what it takes to put a fresh compile's record in
/// the same spelling (#1707).
struct ReplayContext
{
    CompileValue const& value;                     ///< The value the hit was served from.
    PathCanon::Layout const& layout;               ///< This machine's roots.
    std::filesystem::path const& workingDirectory; ///< What relative paths resolve against.
    Cc::RootReconciler& reconciler;                ///< Translates the driver's spelling of a root.
    std::string_view showIncludesMarker;           ///< The prefix this build's include notes carry.
};

/// Judge what a hit replayed against what the fresh compile that just succeeded wrote, and let a
/// build that reads its dependencies off the output see the right ones.
///
/// The fresh regions take the road a stored one takes -- marker, reconciler, canonical, localized
/// -- so a spelling only that road changes is never a difference.
/// @param object What comparing the objects found.
/// @param cmd The parsed command line; its depfile is the fresh compile's by now.
/// @param run The fresh compile.
/// @param replay What the hit replayed.
/// @return The verdict over everything the hit reproduced.
[[nodiscard]] Cc::HitComparison VerifyReplay(Cc::HitComparison object,
                                             Cc::ParsedCommand const& cmd,
                                             Cc::CompileRun const& run,
                                             ReplayContext const& replay)
{
    auto const grammar = Cc::StreamGrammar(cmd.flavor);
    std::vector<TextRegion> fresh;
    for (auto const* stream: { &run.out, &run.err })
        fresh.push_back(
            { .grammar = grammar, .bytes = PathCanon::NormalizeIncludeNoteMarker(*stream, replay.showIncludesMarker) });
    if (!cmd.depPath.empty())
        if (auto const bytes = Cc::ReadFileBytes(std::filesystem::path { cmd.depPath }))
            fresh.push_back({ .grammar = PathCanon::Grammar::GccDepfile,
                              .bytes = std::string { reinterpret_cast<char const*>(bytes->data()), bytes->size() } });
    for (auto& region: fresh)
        region.bytes = PathCanon::LocalizeRegion(
            PathCanon::CanonicalizeRegion(
                replay.reconciler.Region(region.bytes, region.grammar), region.grammar, replay.layout),
            region.grammar,
            replay.layout);

    std::vector<TextRegion> served;
    served.reserve(replay.value.textRegions.size());
    for (auto const& region: replay.value.textRegions)
        served.push_back(
            { .grammar = region.grammar, .bytes = PathCanon::LocalizeRegion(region.bytes, region.grammar, replay.layout) });

    auto const difference = Cc::CompareReplay(served, fresh, cmd.source, replay.layout, replay.workingDirectory);
    // Ninja's `deps = msvc` takes the record from the output, and the hit's has gone out already.
    // It adds up every note it reads, so the fresh output after it completes the record.
    if (difference.missingDependency.has_value() && PathCanon::CarriesIncludeNotes(grammar))
        ReplayStreams(Cc::CollapseNotePaths(run.out, grammar, replay.showIncludesMarker),
                      Cc::CollapseNotePaths(run.err, grammar, replay.showIncludesMarker));
    return Cc::JudgeReplay(std::move(object), difference);
}

/// Compile the translation unit again and compare it against the object a hit put
/// on disk.
///
/// **The mechanism that turns a wrong object from invisible into loud**
/// ([#423](https://github.com/LASTRADA-Software/pace/issues/423)). Off unless
/// `PACE_VERIFY` names a rate, because a verified hit costs a whole compile.
///
/// It compiles to the SAME output path rather than a temporary one, having first
/// copied the served object aside. Two things fall out of that and neither is an
/// accident: no `-o` / `/Fo` has to be rewritten, which would be a second parser for
/// the one flag whose spelling differs most between drivers -- and on a mismatch the
/// freshly compiled object is already where the build expects it, so "use the fresh
/// one, never the cache's" needs no separate step. A build that has just proved its
/// cache wrong must not go on to link the wrong thing.
///
/// @param cmd The parsed command line; `objPath` is what a hit wrote.
/// @param argv What to run to compile for real.
/// @param key The object key this hit was served under.
/// @param rate One hit in this many is checked; `VerificationOff` checks none.
/// @param checkout This compile's checkout, which says whose paths a path-record-only
///        difference carries (#1787).
/// @param replay What the hit replayed beside the object, judged once the fresh compile is in.
/// @return What the comparison found, and what it turned on.
[[nodiscard]] Cc::HitComparison VerifyServedObject(Cc::ParsedCommand const& cmd,
                                                   std::span<std::string const> argv,
                                                   std::string const& key,
                                                   unsigned rate,
                                                   Cc::CheckoutRoots const& checkout,
                                                   ReplayContext const& replay)
{
    if (!Cc::ShouldVerifyHit(key, rate))
        return { .verdict = Cc::HitVerdict::NotChecked, .comparison = std::nullopt, .detail = {} };
    Cc::CheckoutWitness const namesCheckout = [&checkout](std::span<std::byte const> image) {
        return Cc::DebugRecordsNameCheckout(image, checkout);
    };

    auto const served = Pace::PathFromNarrowText(cmd.objPath);
    if (!served.has_value())
        return { .verdict = Cc::HitVerdict::Inconclusive, .comparison = std::nullopt, .detail = {} };

    // Every file the hit wrote, the ones beside the object FIRST and the object LAST, so a
    // put-back commits in the order a restore does (`RestoreOutputs`). The compiles below
    // rewrite them all at once, and the build must end with a set from ONE compile: gcov's
    // notes carry the stamp of the object they were compiled with (#1796), so putting back
    // the served object alone would leave it beside a fresh compile's `.gcno`. Only the
    // object is COMPARED -- the notes are what the comparison is not about, and gcc's carry
    // a stamp drawn at random, so a gcc coverage hit verifies as a compiler that does not
    // reproduce itself, which is the truth about it.
    std::vector<std::filesystem::path> outputs;
    for (auto const& file: Cc::ExtraOutputFilesOf(cmd))
    {
        auto path = Pace::PathFromNarrowText(file.path);
        if (!path.has_value())
            return { .verdict = Cc::HitVerdict::Inconclusive, .comparison = std::nullopt, .detail = {} };
        outputs.emplace_back(std::move(*path));
    }
    // The depfile too: the compile below rewrites it, and a failed one may leave it empty beside
    // the served object it is about to put back (#1707).
    if (!cmd.depPath.empty())
    {
        auto path = Pace::PathFromNarrowText(cmd.depPath);
        if (!path.has_value())
            return { .verdict = Cc::HitVerdict::Inconclusive, .comparison = std::nullopt, .detail = {} };
        outputs.emplace_back(std::move(*path));
    }
    outputs.emplace_back(*served);

    // Beside each file rather than in the system temp directory: the build already
    // writes here, so it is writable and on the same filesystem, and a rename or a
    // copy cannot cross a device. A plain copy rather than `WriteFileAtomically`: the
    // aside is scratch nobody reads while it is written, its error is checked, and a
    // failure is Inconclusive without touching the build's files, so the one-writer
    // rule does not reach it.
    auto const besideAll = [&outputs](std::string_view suffix) {
        std::vector<std::filesystem::path> copies;
        copies.reserve(outputs.size());
        for (auto const& output: outputs)
            copies.push_back(std::filesystem::path { output }.concat(suffix));
        return copies;
    };
    auto const removeAll = [](std::span<std::filesystem::path const> copies) {
        std::error_code ignored;
        for (auto const& copy: copies)
            std::filesystem::remove(copy, ignored);
    };
    auto const pairedWith = [&outputs](std::span<std::filesystem::path const> copies) {
        std::vector<Cc::SetAside> pairs;
        pairs.reserve(outputs.size());
        for (auto const i: std::views::iota(std::size_t { 0 }, outputs.size()))
            pairs.push_back(Cc::SetAside { .aside = copies[i], .served = outputs[i] });
        return pairs;
    };
    auto const copyAll = [&outputs, &removeAll](std::span<std::filesystem::path const> copies) {
        std::error_code ec;
        for (auto const i: std::views::iota(std::size_t { 0 }, outputs.size()))
        {
            std::filesystem::copy_file(outputs[i], copies[i], std::filesystem::copy_options::overwrite_existing, ec);
            if (ec)
            {
                removeAll(copies);
                return false;
            }
        }
        return true;
    };
    // Each put back in order (`RestoreServedOutputs`); the first that fails keeps its own copy
    // and names it, and nothing after it is put back -- the object last, as ever.
    auto const putBackAll = [&pairedWith](std::span<std::filesystem::path const> copies) {
        auto const files = Cc::MakeDiskFiles();
        return Cc::RestoreServedOutputs(pairedWith(copies), *files);
    };

    auto const asides = besideAll(".pace-verify");
    auto const& aside = asides.back();
    if (!copyAll(asides))
        return { .verdict = Cc::HitVerdict::Inconclusive, .comparison = std::nullopt, .detail = {} };

    // The compiler's own streams are DISCARDED. It has already been served a hit, so
    // its diagnostics were replayed; printing them a second time would make a verified
    // build look like it compiled everything twice, which it did -- but the reader is
    // being asked about the object, not the warnings.
    auto const run = RunCaptureSplit(argv);
    if (run.exitCode != 0)
    {
        // The fresh compile failed, which says nothing about the cached object -- and
        // may well have left no output at all. Put back what the hit served, so a
        // failed verification never costs the build its object; and each aside, the only
        // good copy, goes only once its put-back is confirmed.
        auto restored = putBackAll(asides);
        // Put back cleanly: the compile's failure is the finding, and a source this compiler
        // rejects did not produce the object served (#1707). A put-back that failed keeps its
        // own inconclusive answer, which says where the served object went.
        if (restored.detail.empty())
            return { .verdict = Cc::HitVerdict::FreshCompileFailed,
                     .comparison = std::nullopt,
                     .detail = std::format("the fresh compile exited {}", run.exitCode) };
        return restored;
    }

    auto comparison = Cc::CompareObjectFiles(aside, *served, namesCheckout);
    removeAll(asides);

    // A difference is only evidence against the cache if the compiler reproduces ITSELF
    // (#1758): cl 19.51 does not always, and 30 of ~380 verified hits read WRONG OBJECT for
    // that alone. So a mismatch compiles once more and compares the two fresh objects. Paid
    // only on a mismatch, which is the rare and expensive answer anyway.
    if (comparison.verdict == Cc::HitVerdict::Mismatched)
    {
        auto const firstFreshAll = besideAll(".pace-verify-fresh");
        auto const& firstFresh = firstFreshAll.back();
        if (copyAll(firstFreshAll))
        {
            // No checkout witness for this comparison: both objects were compiled HERE, so
            // whose paths they carry is not a question, and "the cached object names this
            // checkout" would be a sentence about an object that is not the cache's.
            if (RunCaptureSplit(argv).exitCode == 0)
                comparison = Cc::ConfirmMismatch(std::move(comparison),
                                                 Cc::CompareObjectFiles(firstFresh, *served, Cc::CheckoutWitness {}));
            else
            {
                // The second compile failed and may have left anything at the output paths, so
                // the first fresh object -- the one this build was going to use -- goes back,
                // with the notes it was compiled with. The mismatch stands: a second compile
                // that did not complete settles nothing.
                if (auto restored = putBackAll(firstFreshAll); !restored.detail.empty())
                    return restored;
            }
            removeAll(firstFreshAll);
        }
    }
    // Last, so the object's own verdict is settled: the record judged is the one on disk now,
    // which a second compile of the same source wrote just as the first did.
    return VerifyReplay(std::move(comparison), cmd, run, replay);
}

/// Report a verification, and say nothing when there is nothing to say.
///
/// **Not verbose-gated**, unlike every other launcher diagnostic. This is the one an
/// operator must not have to have opted into: a wrong object that was detected and
/// then only counted is a number somebody has to come back and ask about, and the
/// whole reason #368 went unnoticed is that nothing said anything.
/// @param record The invocation record; read here, never written.
/// @param comparison What the comparison found, and what it turned on.
/// @param key The key, so the entry can be looked at rather than only counted.
void ReportVerification(InvocationRecord const& record, Cc::HitComparison const& comparison, std::string const& key)
{
    // A clean verification stays SILENT by default and still says what it saw when
    // asked. On Windows every hit is "identical apart from the clock" (#493), so
    // printing that unconditionally would put a line on every hit of every build and
    // teach a reader to filter exactly the stream the loud case arrives on.
    if (comparison.verdict == Cc::HitVerdict::Matched
        && comparison.comparison == Cc::ObjectComparison::EquivalentApartFromVolatile)
        Note(record.verbose, std::format("verified the hit for key {}: identical apart from {}", key, comparison.detail));

    auto const line = Cc::DescribeVerdict(comparison, key);
    if (line.empty())
        return;
    std::cerr << line << '\n';
}

/// Verify a served hit when it is sampled, and record what the build actually used.
///
/// **A hit `PACE_VERIFY` rejected is not recorded as a hit.** The verifier compiles
/// to the SAME output path, so on a mismatch the object the build links is the fresh one
/// and the cache's was wrong; logging that as `HIT` counted every wrong object the
/// verifier caught as a success, in the one report an operator reads to judge the cache.
/// The `WRONG OBJECT` line still goes out unconditionally, first, from
/// `ReportVerification`.
/// @param record The invocation record this updates.
/// @param cfg Launcher config, for the verification rate.
/// @param cmd The parsed compile command; `objPath` is what the hit wrote.
/// @param argv What to run to compile for real.
/// @param key The portable key this compile looked up.
/// @param fetched What the lookup served, and from which key.
/// @param checkout This compile's checkout, for the verifier.
/// @param replay What the hit replayed beside the object, for the verifier.
/// @return 0, the exit code of a served compile.
[[nodiscard]] int FinishServedHit(InvocationRecord& record,
                                  Config const& cfg,
                                  Cc::ParsedCommand const& cmd,
                                  std::span<std::string const> argv,
                                  std::string const& key,
                                  Cc::FetchedObject const& fetched,
                                  Cc::CheckoutRoots const& checkout,
                                  ReplayContext const& replay)
{
    // Before the trace, so a build log reads in the order the events happened: the
    // hit, then what verifying it found. Off unless `PACE_VERIFY` names a rate, in
    // which case this costs a whole compile (#423). The SERVED key, because that is the
    // entry an operator reading a `WRONG OBJECT` line has to go and look at.
    auto const comparison = VerifyServedObject(cmd, argv, fetched.servedKey, cfg.verifyRate, checkout, replay);
    ReportVerification(record, comparison, fetched.servedKey);
    TraceOutcome(record,
                 Cc::OutcomeOfServedHit(comparison.verdict),
                 key,
                 fetched.followedMarker ? std::format(" (root-bound: served from key={})", fetched.servedKey)
                                        : std::string {});
    return 0;
}

// --- file helpers -----------------------------------------------------------

/// The filesystem every file a hit or a dispatched compile restores is written through.
[[nodiscard]] Cc::IAtomicWriteFiles& OutputFiles()
{
    static std::unique_ptr<Cc::IAtomicWriteFiles> const files = Cc::MakeDiskFiles();
    return *files;
}

/// Restore the files a compile the launcher did not run would have written: the depfile,
/// when the build names one, and every file beside the object (`Cc::PlaceExtraOutputs`)
/// FIRST, and the object LAST (`Cc::RestoreOutputs`).
///
/// Through `WriteFileAtomically` because no compiler wrote them: a direct write interrupted
/// by a kill or a full disk left a PREFIX under a fresh timestamp, which the build system
/// then took as up to date and linked.
/// @param cmd The compile command: where the object and the depfile go.
/// @param object The object's bytes.
/// @param depFileText The depfile's text; ignored when the build names no depfile.
/// @param extras The files beside the object, already placed; empty for none.
/// @return Nothing, or which file failed.
[[nodiscard]] std::expected<void, Cc::RestoreFailure> RestoreCompileOutputs(Cc::ParsedCommand const& cmd,
                                                                            std::span<std::byte const> object,
                                                                            std::string_view depFileText,
                                                                            std::span<Cc::SideFile const> extras)
{
    std::vector<Cc::SideFile> sides;
    if (!cmd.depPath.empty())
        sides.push_back(Cc::SideFile { .role = Cc::OutputRole::DependencyRecord,
                                       .file = Cc::RestoredFile { .path = std::filesystem::path { cmd.depPath },
                                                                  .bytes = std::as_bytes(std::span { depFileText }) } });
    sides.insert(sides.end(), extras.begin(), extras.end());
    return Cc::RestoreOutputs(
        Cc::RestoredFile { .path = cmd.objPath, .bytes = object }, sides, Cc::CurrentProcessId(), OutputFiles());
}

/// The deadlines this invocation runs a dispatch under.
///
/// The scheduler's control verbs take the cache's budget, because they are the same
/// shape of conversation -- a short reply out of the scheduler's own tables. The
/// worker's COMPILE takes its own, because the worker writes nothing until the
/// compiler has finished, so the client sits in one read for the whole compile and
/// the cache's ten seconds abandoned every translation unit worth distributing
/// (#223).
///
/// The derivation itself is `Cc::DispatchBudgetsFor`, and it is there rather than
/// here for one reason: this file is in no test target, so a budget built here is
/// unreadable by anything. That is how the compile leg's keepalive was dropped for
/// every shipped launcher -- see that function's note.
/// @param cfg The launcher's configuration.
/// @return The budgets.
[[nodiscard]] Cc::DispatchBudgets DispatchBudgetsOf(Config const& cfg)
{
    return Cc::DispatchBudgetsFor(Cc::DispatchBudgetKnobs { .connect = cfg.connectTimeout,
                                                            .controlTotal = cfg.ioTimeout,
                                                            .compileTotal = cfg.dispatchTimeout,
                                                            .compileIdle = cfg.dispatchIdle });
}

/// The deadlines this invocation runs every cache exchange under.
///
/// The dispatch's CONTROL budget, taken rather than built a second time. The two are
/// the same conversation -- a short reply out of a daemon's or a scheduler's own
/// tables -- and saying so once is what the comment this replaced was reaching for
/// when it derived the control leg from this call instead. Either direction is one
/// producer; this one is the direction that leaves `Cc::DispatchBudgetsFor` the only
/// place a budget is assembled, so a field added to `ExchangeBudget` cannot reach the
/// cache legs and miss the dispatch legs or the reverse.
/// @param cfg The launcher's configuration.
/// @return The budget.
[[nodiscard]] Cc::ExchangeBudget BudgetOf(Config const& cfg)
{
    return DispatchBudgetsOf(cfg).control;
}

/// What each exchange this invocation makes presents: the password to the cache it was
/// configured for, nothing over loopback, and to every other machine a ticket this machine's
/// node mints for that exchange alone.
///
/// A function-local `static` for `Notice`'s reason: one process serves one compile, so the
/// first call's configuration is the only one there is. A failed mint is said through `Note`
/// at most twice -- on the first failure, and again if a later one is remembered for the process
/// (`Cc::MintRetry::NotAgain`) -- and travels with the exchange it failed for (`PresentedCredential::missing`) into
/// `RecordedReason`, so the record names it only against a refusal it caused. The mint runs
/// over its own RAW exchange, under `Cc::MintBudget` of the cache's budget: the round trip keeps
/// the cache's total, the connect is bounded by loopback (#1664).
/// @param cfg The launcher configuration.
/// @param verbose Whether PACE_VERBOSE was set; `InvocationRecord::verbose`.
/// @return The credentials.
[[nodiscard]] Cc::TicketCredentials& Tickets(Config const& cfg, bool verbose)
{
    static auto const raw = Cc::MakeTcpExchange(Notice(verbose));
    static Cc::TicketCredentials tickets { *raw,
                                           Cc::TicketSourceFor(cfg.addr),
                                           cfg.credential,
                                           cfg.addr,
                                           BudgetOf(cfg),
                                           [verbose](std::string_view text) { Note(verbose, text); },
                                           std::string { Cc::RefusedCompileRunsLocally } };
    return tickets;
}

// `DepFileRegionIndex` is in CacheDecision.hpp, beside `ReproducesDepFile`, which is the
// rule that reads it: a value with no depfile region is NOT served to a compile that
// names a depfile (#1531).
using Cc::DepFileRegionIndex;

/// Number of captured streams replayed to our own stdout/stderr. Regions beyond
/// these are files, not streams, and must never be replayed.
constexpr std::size_t ReplayRegionCount = 2;

/// Read the depfile a GNU-driver compile just wrote, for storing alongside the
/// object.
///
/// A depfile is the build system's record of which headers a translation unit
/// depends on. Ninja and Make read it to decide whether to recompile; without
/// it the TU appears to depend on nothing and stops rebuilding when its headers
/// change. It therefore has to be reproduced on a hit exactly like the object.
///
/// @param cmd The parsed compile command.
/// @return The depfile text, or nullopt when the line requested none (or it is
///         unreadable, in which case there is simply nothing to cache).
[[nodiscard]] std::optional<std::string> ReadDepFile(Cc::ParsedCommand const& cmd)
{
    if (cmd.depPath.empty())
        return std::nullopt;
    auto const bytes = Cc::ReadFileBytes(std::filesystem::path { cmd.depPath });
    if (!bytes.has_value())
        return std::nullopt;
    return std::string { reinterpret_cast<char const*>(bytes->data()), bytes->size() };
}

/// True if the source file at `path` references a compile-time-varying macro
/// (`__TIME__` / `__DATE__` / `__TIMESTAMP__`). Such a TU cannot be cached
/// because it re-keys every second. Reads the file text and looks for the
/// macro token as a substring — a superset check: a false positive only costs
/// a (correct) cache skip, never incorrectness.
/// @param path Source file path.
/// @return True if any volatile macro token appears in the file.
[[nodiscard]] bool SourceReferencesVolatileMacro(std::string const& path)
{
    auto const bytes = Cc::ReadFileBytes(std::filesystem::path { path });
    if (!bytes.has_value())
        return false; // cannot read → let the normal flow handle it
    return Cc::TextReferencesVolatileMacro(std::string_view { reinterpret_cast<char const*>(bytes->data()), bytes->size() });
}

/// What the files a manifest records ask `__has_include` about (#1755).
struct RecordedProbes
{
    std::vector<std::string> tails;        ///< Every literal operand, sorted and deduplicated.
    std::optional<std::string> unresolved; ///< The first file whose probes could not be listed.
    std::optional<std::string> changed;    ///< The first file that is no longer what its entry records.
};

/// What each content asks `__has_include` about, by that content's hash (`Cc::HashContents`).
using ProbesByContent = std::map<std::string, Cc::IncludeProbes, std::less<>>;

/// @param bytes A file's contents.
/// @return What that text probes.
[[nodiscard]] Cc::IncludeProbes ProbesOf(std::span<std::byte const> bytes)
{
    return Cc::ScanIncludeProbes(std::string_view { reinterpret_cast<char const*>(bytes.data()), bytes.size() });
}

/// Scans the key's inputs at the moment the key is taken (T1'), filing each scan under the hash
/// of the bytes it read. A manifest is built from the content the key saw, never from the disk as
/// it stands after the compile (#1650), and its probes have to be that content's too: a file
/// saved mid-compile keeps its keyed hash in the manifest, and scanned afterwards it would lend
/// that hash another text's probes.
/// @param paths The translation unit and the project dependencies, resolved.
/// @return The probes of every readable file, by content hash.
[[nodiscard]] ProbesByContent ProbesOfKeyedFiles(std::span<std::string const> paths)
{
    ProbesByContent keyed;
    for (auto const& path: paths)
        if (auto const bytes = Cc::ReadFileBytes(std::filesystem::path { path }))
            keyed.insert_or_assign(Cc::HashContents(*bytes), ProbesOf(*bytes));
    return keyed;
}

/// The probes of every file a manifest records, each taken from the CONTENT its entry records:
/// the scan made when the key was taken where there is one, else the disk now, and that only
/// while the disk still holds the entry's content (a dependency only the compile reported).
/// A file that cannot be read is one whose probes are unknown, which is the same answer as an
/// operand that is not a header name: no manifest over it.
/// @param paths   The recorded files, localized, one per entry and in the entries' order.
/// @param entries The manifest's entries.
/// @param keyed   The scans made when the key was taken.
/// @return The probes, and the file that stops a manifest being recorded when there is one.
[[nodiscard]] RecordedProbes ProbesOfRecordedFiles(std::span<std::string const> paths,
                                                   std::span<Cc::DirectManifest::Entry const> entries,
                                                   ProbesByContent const& keyed)
{
    RecordedProbes all;
    for (auto const index: std::views::iota(std::size_t { 0 }, std::min(paths.size(), entries.size())))
    {
        auto const& path = paths[index];
        auto probes = Cc::IncludeProbes { .tails = {}, .unresolved = true };
        if (auto const atKey = keyed.find(entries[index].contentHash); atKey != keyed.end())
            probes = atKey->second;
        else if (auto const bytes = Cc::ReadFileBytes(std::filesystem::path { path }))
        {
            if (Cc::HashContents(*bytes) == entries[index].contentHash)
                probes = ProbesOf(*bytes);
            else if (!all.changed.has_value())
                all.changed = path;
        }
        if (probes.unresolved && !all.unresolved.has_value())
            all.unresolved = path;
        std::ranges::move(probes.tails, std::back_inserter(all.tails));
    }
    std::ranges::sort(all.tails);
    auto const duplicates = std::ranges::unique(all.tails);
    all.tails.erase(duplicates.begin(), duplicates.end());
    return all;
}

// --- preprocess + compiler identity ----------------------------------------

/// Remove a file when the enclosing scope ends.
///
/// The probe's depfile is an artefact of asking a question, not something the
/// build asked for, so it must not outlive the question — including on the paths
/// that return early. RAII rather than a delete at each exit, for the reason
/// every other resource here is owned by a wrapper.
class ScopedFile
{
  public:
    /// @param path The file to remove on destruction.
    explicit ScopedFile(std::filesystem::path path):
        _path { std::move(path) }
    {
    }
    ScopedFile(ScopedFile const&) = delete;
    ScopedFile(ScopedFile&&) = delete;
    ScopedFile& operator=(ScopedFile const&) = delete;
    ScopedFile& operator=(ScopedFile&&) = delete;

    ~ScopedFile()
    {
        if (_path.empty())
            return;
        // The error_code overload, never the throwing one: a launcher whose whole
        // contract is that a cache problem cannot break a build must not throw out
        // of a destructor because a temporary file was already gone.
        std::error_code ec;
        std::filesystem::remove(_path, ec);
    }

  private:
    std::filesystem::path _path;
};

/// What one preprocess probe yields: the text the key hashes, and the paths the
/// compile depends on.
struct SourceProbe
{
    std::string preprocessed;                 ///< Preprocessor output, markers reduced to their lines.
    std::vector<std::string> dependencyPaths; ///< Dependencies as the compiler spelled them.

    /// Whether the probe's dependency record was READ, as opposed to reporting
    /// nothing.
    ///
    /// `dependencyPaths` being empty answers two opposite questions at once -- this
    /// build has no dependency mechanism, or this machine's compiler answered in a
    /// language the launcher does not read (issue #692) -- and the manifest built
    /// downstream is correct for the first and a claim about files nobody looked at
    /// for the second. `Cc::ReportedDependencies` is where that distinction is
    /// carried; the field is here because the probe is the only thing that can see
    /// which it was.
    bool dependenciesUnreadable { false };
};

/// What a probe learned about a compile's dependencies, without the text.
///
/// `SourceProbe` carries several megabytes of preprocessed source and is
/// deliberately destroyed as soon as the key is computed. The two manifest writers
/// run long after that, so this is the part that outlives it -- the paths, and
/// whether the record they came from was READ at all.
struct ProbedDependencies
{
    std::vector<std::string> paths; ///< Dependencies as the compiler spelled them.

    /// The compiler reported dependencies and the launcher could not read them --
    /// a localized `cl` whose notes do not begin with `Cc::IncludeNoteMarker`
    /// (issue #692). Distinct from `paths` being empty, which is also what a build
    /// with no dependency flags at all produces, because the two send an operator
    /// to opposite places.
    bool unreadable { false };
};

/// Preprocess the source (compiler-native, no line markers) AND collect the
/// dependency paths, in one compiler run, for the cache key.
///
/// The per-driver spelling lives in the CmdLine driver table: MSVC drivers use
/// `/EP` (preprocess to stdout with no `#line` directives) and report dependencies
/// as `/showIncludes` notes on a stream; GNU drivers use `-E` and write a depfile.
/// Either way the compile action and the build's own dependency flags are dropped
/// and the probe's own appended in their place.
///
/// One run rather than two: the compiler has already opened every one of those
/// files, so naming them measured at +1.5% on a 45 ms preprocess. The probe's
/// depfile goes to a path of its own — writing the build's `-MF` would leave a
/// probe's depfile behind for a hit that is then discarded, which is the very
/// state the hit path exists to avoid.
///
/// Failing to obtain dependencies is not a failure of the probe. The key is then
/// computed over an empty set, which costs this translation unit the protection
/// against a moved header and nothing else; refusing to cache would be the larger
/// harm.
///
/// @param record The invocation record; read here, never written.
/// @param cmd The parsed compile command.
/// @param originalArgs The original full invocation.
/// @return The preprocessed text and dependency paths, or nullopt when the probe
///         itself failed.
[[nodiscard]] std::optional<SourceProbe> Preprocess(InvocationRecord const& record,
                                                    Cc::ParsedCommand const& cmd,
                                                    std::span<std::string const> originalArgs,
                                                    Cc::RootReconciler& reconciler)
{
    auto const& driver = Cc::DriverOf(cmd.flavor);

    // One string with two jobs, as PreprocessCommand documents: it is the
    // destination for a depfile driver and merely the REQUEST for a stream one.
    // Derived from the object path, which is unique per translation unit, so
    // parallel compiles in one build tree cannot collide — and it sits in a
    // directory the compile already writes to.
    std::string probeRequest = cmd.objPath + ".fcdep";

    // A depfile destination is PROVEN writable before it is asked for, because a
    // driver treats an unopenable `-MF` as a FATAL error rather than a warning: a
    // build tree that will not take the scratch depfile would otherwise turn every
    // compile in it into "preprocess failed" and an uncached build, forever and
    // silently. Withdrawing the request is the degradation this function's contract
    // describes — an empty set costs this TU its moved-header protection and
    // nothing else. Only a depfile driver has a file to remove afterwards; a stream
    // driver never creates one, so it is given no guard rather than a no-op guard.
    std::filesystem::path probeDepFilePath;
    if (driver.usesDepfile)
    {
        if (std::ofstream { probeRequest, std::ios::binary })
            probeDepFilePath = probeRequest;
        else
        {
            Note(record.verbose, "dependency probe destination is not writable; keying without the dependency set");
            probeRequest.clear();
        }
    }
    ScopedFile const probeDepFile { std::move(probeDepFilePath) };

    auto const pp = Cc::PreprocessCommand(cmd, originalArgs, probeRequest);
    // Capture stdout and stderr SEPARATELY. Merging them (2>&1) would fold the
    // compiler's diagnostic lines into the hashed text, and the interleave point
    // of two independently-buffered streams is not stable run-to-run — which would
    // make the key nondeterministic and defeat all caching.
    // English, because this run's output is read by nobody but this process: the
    // `/EP` text goes into the key and the notes are parsed and dropped. `cl` prints
    // `/showIncludes` notes in the language of whatever pack is installed, and the
    // launcher matches them against a literal English marker -- so on a localized
    // Visual Studio every note is invisible here, the key loses its dependency set,
    // and no manifest is ever recorded (issue #692). The REAL compile is deliberately
    // not run this way; its diagnostics are the developer's and stay in their
    // language.
    auto run = RunCaptureSplitInEnglish(pp);
    if (run.exitCode != 0)
        return std::nullopt;

    if (driver.usesDepfile)
    {
        SourceProbe probe { .preprocessed = Cc::KeyedPreprocessedText(run.out, reconciler.Layout()), .dependencyPaths = {} };
        if (probeRequest.empty())
            return probe;
        // Non-empty, not merely present: the writability check above created the
        // file, so a driver that wrote nothing into it would otherwise read as a
        // successful probe that found no dependencies.
        if (auto const bytes = Cc::ReadFileBytes(std::filesystem::path { probeRequest });
            bytes.has_value() && !bytes->empty())
            probe.dependencyPaths =
                Cc::ParseDepFilePaths(std::string_view { reinterpret_cast<char const*>(bytes->data()), bytes->size() });
        else
            Note(record.verbose, "dependency probe wrote no depfile; keying without the dependency set");
        // Reconciled at the boundary, so KeyDependencySet and everything after it
        // stay pure string work over paths spelled the way this host spells them.
        reconciler.DependencyList(probe.dependencyPaths);
        return probe;
    }

    // A stream driver's notes are taken from BOTH streams, and stdout is split
    // unconditionally — no field encodes the channel (`DriverSpec` has no
    // `includeStream`); the claim lives in `Flavor`'s doc comments, it describes
    // the COMPILE run, and it must not be trusted here. Measured: `clang-cl /c /showIncludes` puts notes
    // on stdout, but `clang-cl /EP /showIncludes` — the probe's own line — puts
    // them on STDERR, because clang deliberately moves them off the stream the
    // preprocessed text is using (LLVM D46394). Routing by the table therefore
    // read an empty set on clang-cl and made this whole key input a no-op there.
    // Guessing is what RecordManifest already refuses to do for the same question,
    // and the split is a byte-exact no-op on a stream that carries no notes.
    auto split = Cc::SplitIncludeNotes(run.out);
    auto errorNotes = Cc::ParseIncludePaths(run.err);
    split.notePaths.insert(
        split.notePaths.end(), std::make_move_iterator(errorNotes.begin()), std::make_move_iterator(errorNotes.end()));

    // Asked only when nothing was extracted, and only to explain THAT. The spawn
    // above requested English and `cl` honours `VSLANG` unless the pack is missing,
    // so reaching this with an empty set on a machine whose compiler is still
    // localized is the residue the request cannot cover -- and the difference
    // between "this compile has no dependencies" and "its dependencies are in a
    // language I do not read" is the whole of what an operator needs (issue #692).
    //
    // Only stderr is examined. Stdout carries the preprocessed SOURCE on a stream
    // driver, and this predicate is deliberately loose enough that a source line
    // ending in a path would trip it -- harmless for a sentence, misleading as a
    // diagnosis of the compiler.
    auto const unreadable = split.notePaths.empty() && Cc::CarriesUnreadableIncludeNotes(run.err);

    reconciler.DependencyList(split.notePaths);
    return SourceProbe { .preprocessed = Cc::KeyedPreprocessedText(split.preprocessed, reconciler.Layout()),
                         .dependencyPaths = std::move(split.notePaths),
                         .dependenciesUnreadable = unreadable };
}

/// This compiler's version banner.
///
/// A thin call through to `Cc::CompilerBanner`, which the compile node also uses.
/// One definition, because the node derives a fingerprint from this exact string
/// and two spellings would put a worker permanently out of agreement with its
/// clients -- silently, as a scheduler that simply never matches.
///
/// This is the FINGERPRINT's input and only half of the cache key's: what a key is
/// built on is this banner plus the target the driver generates for, joined by
/// `Cc::CacheCompilerId`. Passing this string where a key is expected would key two
/// materially different code generators alike.
/// @param compiler The compiler being fronted.
/// @return The banner line, or the compiler's basename.
[[nodiscard]] std::string CompilerId(std::string const& compiler)
{
    return Cc::CompilerBanner(ProcessRunner(), compiler);
}

/// Print the toolchain fingerprint a dispatched compile would send.
///
/// Recomputes unconditionally rather than reading the cache. This command exists
/// to answer "why did no worker match", and a cached answer cannot distinguish
/// "the two machines genuinely differ" from "one of them is holding a stale
/// entry" -- which is exactly what the cache's documented staleness window makes
/// possible. It rewrites the cache on the way past, so running it is the remedy
/// as well as the diagnosis.
/// @param compiler The compiler to interrogate.
/// @return Process exit code.
[[nodiscard]] int PrintToolchainFingerprint(std::string const& compiler)
{
    auto const banner = CompilerId(compiler);
    auto const flavor = Cc::ClassifyCompiler(compiler);
    // Constructed here because this is a composition root: `--print-toolchain
    // -fingerprint` is a one-shot command and the walk it forces is the whole point
    // of it, so the width is not something a caller further in should be choosing.
    Cc::ThreadedParallelFor parallel;
    auto const identity = Cc::CachedToolchainFingerprint(
        ProcessRunner(), ToolchainHost(), compiler, banner, Cc::DriverOf(flavor), parallel, /*forceRefresh=*/true);

    std::cout << identity.fingerprint << '\n';

    // Said out loud, on stderr so it cannot corrupt a digest somebody is piping.
    // This command exists to answer "why did no worker match", and a defective
    // identity is the one answer the digest itself cannot give: it is a well-formed
    // hex string either way. Without this line an operator compares two
    // identical-looking values and concludes the two machines agree -- or compares
    // two different ones and goes looking for a toolchain difference that is really
    // a probe that did not run.
    if (!identity.Usable())
    {
        auto const& explanation = Cc::ExplainDefect(identity.defect);
        std::cerr << "warning: " << compiler << ": " << explanation.reason << ". " << explanation.remedy << '\n';
    }
    return 0;
}

// --- the cache flow ---------------------------------------------------------

/// One exchange with the cache daemon, and the only door to one: every FETCH and STORE this
/// file makes goes through here, so the verbose trace says each one happened and how it ended.
///
/// That line is the launcher's own COUNT of its exchanges, which is what lets a test ask how many
/// a compile against a dead cache spent without inferring it from time. The time an exchange
/// takes includes whatever the host does to this process meanwhile -- a starved CI runner put a
/// refused leg 1616 ms past two 1000 ms dials (round 9) -- while the count is the same however
/// slow the machine is.
///
/// Two fixtures PARSE the trace's `cache exchange (` prefix -- `run-launcher-e2e.ps1` and
/// `scripts/compile-cache-e2e.sh` -- so it is changed with them. `check-cache-flow-continuations.sh`
/// refuses a `Cc::RunOneExchange` anywhere in this file but here, and a `Cc::MakeTcpExchange` site
/// it has no row for; an exchange reached under any other name is its stated blind spot.
/// @param record The invocation record, for the trace's verbosity.
/// @param what Which exchange, for the trace: `manifest fetch`, `marker-follow fetch`,
///             `direct-mode object fetch`, `fetch`, `store`, `manifest store`.
/// @param addr The daemon's address.
/// @param frame The request.
/// @param credential Presented with the request.
/// @param budget The exchange's deadlines.
/// @return The outcome, as `Cc::RunOneExchange` gave it.
[[nodiscard]] Cc::CacheOutcome CacheExchange(InvocationRecord const& record,
                                             std::string_view what,
                                             std::string_view addr,
                                             std::vector<std::byte> frame,
                                             Cc::Credential credential,
                                             Cc::ExchangeBudget budget)
{
    auto outcome = Cc::RunOneExchange(addr, Notice(record.verbose), std::move(frame), std::move(credential), budget);
    Note(record.verbose,
         std::format("cache exchange ({}) with {}: {}",
                     what,
                     addr,
                     outcome.kind == Cc::CacheOutcomeKind::Transport ? Cc::DescribeTransportFailure(outcome.transportFailure)
                                                                     : std::string_view { "answered" }));
    return outcome;
}

/// FETCH one key and return its raw stored bytes, or nullopt on miss or any
/// transport failure. Used for manifests, and for the object values a manifest or a
/// marker points at.
/// @param record The invocation record; read here, never written.
/// @param cfg  Launcher config (daemon address and socket deadline).
/// @param what Which fetch this is, for the trace and a refusal's warning.
/// @param key  The key to fetch.
/// @return The stored bytes on hit.
[[nodiscard]] std::optional<std::vector<std::byte>> FetchRaw(InvocationRecord const& record,
                                                             Config const& cfg,
                                                             std::string_view what,
                                                             std::string const& key)
{
    auto const presented = Tickets(cfg, record.verbose).Present(cfg.addr);
    auto outcome = CacheExchange(record, what, cfg.addr, Wire::EncodeFetch(key), presented.credential, BudgetOf(cfg));
    if (!outcome.IsHit())
    {
        WarnIfRejected(record, outcome, presented.missing, what, key);
        return std::nullopt;
    }
    return std::move(outcome.value);
}

/// Fetch the value under one key, for `Cc::ResolveFetchedObject` to follow a marker with.
/// @param record The invocation record; read here, never written.
/// @param cfg Launcher config.
/// @return The fetch, bound to this invocation.
[[nodiscard]] Cc::ValueFetch BoundFetch(InvocationRecord const& record, Config const& cfg)
{
    return [&record, &cfg](std::string const& key) {
        return FetchRaw(record, cfg, "marker-follow fetch", key);
    };
}

/// STORE bytes under `key`, best-effort. A manifest that fails to store only
/// costs the next compile its shortcut, so failures are silent unless verbose.
///
/// The payload MUST be a compile-value frame: the daemon decodes every STORE as
/// one (to canonicalize its text regions) and rejects anything else outright. A
/// manifest therefore travels as a compile-value whose object blob is the manifest
/// and whose text-region list is empty — nothing to canonicalize, and no protocol
/// change needed.
/// @param record The invocation record; read here, never written.
/// @param addr Daemon address.
/// @param cfg  Launcher config (prefetch group and layout travel with the store).
/// @param key  The key to store under.
/// @param body The bytes to store.
void StoreRaw(InvocationRecord const& record,
              std::string const& addr,
              Config const& cfg,
              std::string const& key,
              std::string_view body)
{
    // Check the outcome rather than discarding it: a rejected STORE is silent
    // otherwise, and a manifest that never lands makes direct mode look simply
    // ineffective.
    auto const presented = Tickets(cfg, record.verbose).Present(addr);
    auto const outcome = CacheExchange(record,
                                       "manifest store",
                                       addr,
                                       Wire::EncodeStore(Wire::StoreRequest { .key = key,
                                                                              .prefetchGroup = cfg.prefetchGroup,
                                                                              .srcRoot = cfg.srcRoot,
                                                                              .buildTree = cfg.buildTree,
                                                                              .value = Wire::AsBytes(body) }),
                                       presented.credential,
                                       BudgetOf(cfg));
    WarnIfRejected(record, outcome, presented.missing, "STORE (raw)", key);
}

/// What became of a cache hit we tried to honour.
///
/// Moved to `CacheDecision.hpp` by #909, with everything that reads it: this file is
/// in no test target, so an enumerator declared here is one no case can name. The
/// three-outcomes-not-a-bool reasoning travelled with it.
using Cc::HitDisposition;

/// A hit after it has been examined and, if it held up, materialized.
///
/// The localized streams are deliberately NOT a member. They were, and their only
/// reader outside this type was the manifest backfill, which parsed them for the
/// headers this object depends on -- a reading with the PRODUCER's locale in it, so
/// a value written by a German `cl` was unparseable on an English machine and the
/// other way round (issue #692). The backfill takes the probe's own dependency set
/// now, and returning several megabytes of replayed text to nobody is not a
/// harmless leftover: it is a claim about who reads it.
struct MaterializedHit
{
    HitDisposition disposition { HitDisposition::ObjectUnwritable };
};

/// A hit that was not materialized, so carries no streams. A named factory rather
/// than a brace-init at each site: the streams then have exactly one place that
/// says they are deliberately empty.
/// @param disposition Why it was not materialized.
/// @return The outcome, with empty replay text.
[[nodiscard]] MaterializedHit NotMaterialized(HitDisposition disposition)
{
    return { .disposition = disposition };
}

/// Localize a hit's regions, check that this machine can honour what they assert,
/// and only then write the object, the depfile, and the replayed streams.
///
/// The check comes before every write on purpose. A hit we are going to discard
/// must leave the tree exactly as an uncached build would, so that the compile
/// running next writes the object itself — and so that a compile which then fails
/// has not left a cached object and depfile behind for a build that never
/// succeeded.
///
/// Localizing every region once here, rather than per consumer, is what lets the
/// guard examine precisely the bytes that are about to be written; it also leaves
/// exactly one copy of a loop that used to exist twice.
///
/// @param record The invocation record; read here, never written.
/// @param cmd              The parsed compile command (object path, depfile path).
/// @param decoded          The decoded cached value.
/// @param layout           This machine's roots.
/// @param workingDirectory The directory this compile runs in, for resolving the
///                         relative dependency paths the value replays.
/// @param showIncludesMarker The prefix THIS build's `/showIncludes` notes must
///                         carry, i.e. its `msvc_deps_prefix`. A stored region
///                         carries the canonical `Cc::IncludeNoteMarker`, so the
///                         replay re-spells it; passing the canonical marker is a
///                         byte-exact no-op and is what an English build does.
/// @return What happened. The localized streams are replayed here and are not handed back --
///         `MaterializedHit` records why the manifest backfill no longer reads them.
[[nodiscard]] MaterializedHit MaterializeHit(InvocationRecord const& record,
                                             Cc::ParsedCommand const& cmd,
                                             CompileValue const& decoded,
                                             PathCanon::Layout const& layout,
                                             std::filesystem::path const& workingDirectory,
                                             std::string_view showIncludesMarker)
{
    // Localize everything the value carries. Region 2 is the depfile and is a
    // file, not a stream; regions beyond ReplayRegionCount must never be replayed,
    // which is why the positional contract stays explicit here.
    std::vector<TextRegion> localized;
    localized.reserve(decoded.textRegions.size());
    for (auto const& region: decoded.textRegions)
    {
        localized.push_back(
            { .grammar = region.grammar, .bytes = PathCanon::LocalizeRegion(region.bytes, region.grammar, layout) });
    }

    // A depfile the compile did not ask for is not going to be written, so it must
    // not be able to veto the hit either.
    auto assertions = std::span<TextRegion const> { localized };
    if (cmd.depPath.empty() && assertions.size() > DepFileRegionIndex)
        assertions = assertions.first(DepFileRegionIndex);

    // Asked before anything is written: a hit that would leave the build's depfile absent
    // is a stale object waiting for the next header edit, not a hit (#1531).
    if (!Cc::ReproducesDepFile(!cmd.depPath.empty(), localized.size()))
    {
        Note(record.verbose,
             std::format("STALE HIT (the build names the depfile {} and the cached value carries none); recompiling",
                         cmd.depPath));
        return NotMaterialized(HitDisposition::Stale);
    }

    // And the files beside the object, asked of the same moment for the same reason: a
    // coverage compile's `.gcno` carries the stamp of the object it was compiled with, so a
    // value without it -- or carrying one this compile does not write -- is no hit (#1796).
    auto const wantedExtras = Cc::ExtraOutputFilesOf(cmd);
    auto const placedExtras = Cc::PlaceExtraOutputs(wantedExtras, decoded.extraOutputs);
    if (!placedExtras.has_value())
    {
        Note(record.verbose, std::format("STALE HIT ({}); recompiling", placedExtras.error()));
        return NotMaterialized(HitDisposition::Stale);
    }

    if (auto const missing = Cc::MissingReplayedDependency(assertions, layout, workingDirectory); missing.has_value())
    {
        // Named rather than merely counted: "why does this TU never cache" is
        // otherwise a whole investigation, and the answer is one path.
        Note(record.verbose, std::format("STALE HIT (replayed dependency missing: {}); recompiling", *missing));
        return NotMaterialized(HitDisposition::Stale);
    }

    // Both files before replaying, so a failure is not reported after the build has
    // already seen the compiler's output -- and the depfile before the object, whose
    // rename is the commit (`RestoreOutputs`). A hit runs no compiler, so without the
    // depfile the file the build system depends on would be absent, or stale from an
    // earlier build. `ReproducesDepFile` above made sure there is one when it is named.
    auto const depFileText = localized.size() > DepFileRegionIndex ? std::string_view { localized[DepFileRegionIndex].bytes }
                                                                   : std::string_view {};
    if (auto const restored = RestoreCompileOutputs(cmd, decoded.objectBlob, depFileText, *placedExtras);
        !restored.has_value())
    {
        // Named, with what it means, because the two mean different things: an object
        // this machine cannot write is a cache it cannot use, while a depfile -- or the
        // coverage notes, the other file written before it -- is this build's own output
        // location refusing one file: the entry is fine, the object was not touched (it is
        // written last), and this compiles as a miss would.
        auto const role = restored.error().role;
        auto const disposition =
            role == Cc::OutputRole::Object ? HitDisposition::ObjectUnwritable : HitDisposition::DepFileUnwritable;
        // The disposition's reason names the depfile, the file it was first written for; a file
        // beside the object -- the coverage notes, a module's BMI -- shares its meaning and says
        // so in its own words.
        std::string const meaning =
            role != Cc::OutputRole::Object && role != Cc::OutputRole::DependencyRecord
                ? std::format("the {} this build writes could not be written here; the cached entry is fine and the "
                              "object was left as it was, so this compiles as a miss would",
                              Cc::OutputRoleName(role))
                : std::string { Cc::CacheActionReason(
                      Cc::ObserveFetch(Cc::CacheOutcomeKind::Hit, true, true, disposition)) };
        Note(record.verbose,
             std::format("could not restore the {} ({} failed): {}",
                         Cc::OutputRoleName(role),
                         Cc::AtomicWriteStepName(restored.error().step),
                         meaning));
        return NotMaterialized(disposition);
    }

    // Only the first ReplayRegionCount regions are streams; the rest are files and
    // must never reach stdout or stderr.
    //
    // Local to this function now, because replaying them is the whole of what they
    // are for -- `MaterializedHit` records what used to read them afterwards and why
    // it no longer does.
    //
    // The marker is restored HERE, and being the last step is the whole of it. A
    // stored region carries the canonical `IncludeNoteMarker`; what the build system
    // matches is `msvc_deps_prefix`, which is this machine's. Between the two sits
    // `MissingReplayedDependency` above, whose extractor is `ParseIncludePaths` and
    // reads the canonical marker -- restore before that and the stale-hit guard
    // silently finds no dependencies to check, which is a guard that passes because
    // it stopped looking.
    //
    // This is also the half of #879 that closes #700's peer edge: two machines in
    // different UI languages now exchange values whose notes each of them can match,
    // because neither ever sees the other's prefix.
    //
    // The `..` collapse sits between the localization above and the marker restore below, and the
    // order is forced from both ends. It has to follow localization, because a `<SRCROOT>` token is
    // not a path and there is nothing to collapse until it is one. It has to precede the restore,
    // because it finds notes by the CANONICAL marker -- which is exactly what the bytes carry at
    // this point, and stops being true one line later. So the restore is still the last step; it
    // simply is not the only one any more.
    std::array<std::string, ReplayRegionCount> replayed;
    // One bound written twice -- the shorter of the two parallel vectors.
    for (auto const idx: std::views::iota(std::size_t { 0 }, std::min(localized.size(), replayed.size())))
    {
        auto const collapsed =
            Cc::CollapseNotePaths(localized[idx].bytes, localized[idx].grammar, PathCanon::IncludeNoteMarker);
        replayed[idx] = PathCanon::RestoreIncludeNoteMarker(collapsed, showIncludesMarker);
    }
    ReplayStreams(replayed[0], replayed[1]);
    return NotMaterialized(HitDisposition::Served);
}

/// Fetch `key`, and if it holds a compile value, materialize it: write the object
/// and replay the captured streams with paths localized to this machine.
/// @param record The invocation record this updates.
/// @param cfg              Launcher config.
/// @param cmd              The parsed compile command (object path, source).
/// @param key              The object key to serve.
/// @param layout           This machine's roots, for localizing the replayed text.
/// @param workingDirectory The directory this compile runs in.
/// @param reconciler       Translates a driver's spelling into this build's, for the verifier.
/// @param checkout         This compile's checkout, for following a root-bound marker.
/// @return The exit code to return on a hit, or nullopt when not served.
[[nodiscard]] std::optional<int> TryServeFromCache(InvocationRecord& record,
                                                   Config const& cfg,
                                                   Cc::ParsedCommand const& cmd,
                                                   std::span<std::string const> argv,
                                                   std::string const& key,
                                                   PathCanon::Layout const& layout,
                                                   std::filesystem::path const& workingDirectory,
                                                   Cc::RootReconciler& reconciler,
                                                   Cc::CheckoutRoots const& checkout)
{
    auto const payload = FetchRaw(record, cfg, "direct-mode object fetch", key);
    if (!payload.has_value())
        return std::nullopt;

    // Through the one classifier, so a manifest's pointer lands on a root-bound marker
    // exactly as the preprocessed path's fetch does -- a manifest is shared between
    // checkouts, and it is this step that keeps it from sharing an object that names one
    // of them (see RootBinding.hpp).
    auto const fetched = Cc::ResolveFetchedObject(*payload, key, checkout, BoundFetch(record, cfg));
    if (auto const* error = std::get_if<ProtocolError>(&fetched.answer))
    {
        // Said rather than swallowed: direct mode falls through to the preprocessed
        // path here, so an undecodable value costs a whole preprocess and shows up
        // as nothing but a slower build. During a rolling upgrade that is every
        // compile on the machine.
        NoteUndecodableValue(record, "the direct-mode object", *error);
        return std::nullopt;
    }
    auto const* decoded = std::get_if<CompileValue>(&fetched.answer);
    if (decoded == nullptr)
    {
        // The preprocessed path meets the same marker and records the miss; saying it
        // here too would print it twice per translation unit.
        Note(record.verbose, "the direct-mode object is root-bound and this checkout has no copy; preprocessing");
        return std::nullopt;
    }

    // Anything short of Served falls back to preprocessing, which re-runs the same
    // check and, if it also finds the value stale, recompiles and re-stores it.
    // Direct mode only ever declines to shortcut; repairing the entry is not its
    // job, and doing it here would duplicate the miss path.
    if (MaterializeHit(record, cmd, *decoded, layout, workingDirectory, cfg.showIncludesMarker).disposition
        != HitDisposition::Served)
        return std::nullopt;

    record.valueBytes = Cc::RestoredValueBytes(*decoded);
    return FinishServedHit(record,
                           cfg,
                           cmd,
                           argv,
                           key,
                           fetched,
                           checkout,
                           ReplayContext { .value = *decoded,
                                           .layout = layout,
                                           .workingDirectory = workingDirectory,
                                           .reconciler = reconciler,
                                           .showIncludesMarker = cfg.showIncludesMarker });
}

/// Whether `RecordManifest` offered a manifest to the cache, so a caller's own line can say so
/// truthfully rather than announcing a manifest a refusal declined (#1650). Private.
enum class ManifestRecorded : std::uint8_t
{
    No,
    Yes,
};

/// Report that this compile gets no direct-mode manifest, and why.
///
/// One spelling for all three refusals, so a build log shows the same sentence
/// whichever of them fired and only the parenthesised reason differs — which is
/// what makes the reason the thing a reader's eye lands on. Verbose-gated like
/// every other launcher diagnostic; NoteIfRootsDoNotDescribeCompile carries why
/// that call was made, unmade and deliberately made again.
/// @param record The invocation record; read here, never written.
/// @param reason Why no manifest is being recorded.
void NoteNoManifest(InvocationRecord const& record, std::string_view reason)
{
    Note(record.verbose, std::format("not recording a direct-mode manifest ({})", reason));
}

/// The dependency paths a manifest is built from: the probe's, or -- when the probe came back
/// with nothing and the reason was not unreadable notes -- the build's own depfile, which the
/// compile has just written. Reconciled either way.
///
/// One function, because it runs twice and the two must agree: before the STORE, where the input
/// witness checks every path the manifest will hash (#1650), and in `RecordManifest`.
/// @param probed     The preprocess probe's own dependency answer.
/// @param cmd        The parsed compile command; names the build's depfile.
/// @param reconciler Translates a driver's spelling into this build's.
/// @return The paths, as the compiler spelled them.
[[nodiscard]] std::vector<std::string> ManifestDependencies(ProbedDependencies const& probed,
                                                            Cc::ParsedCommand const& cmd,
                                                            Cc::RootReconciler& reconciler)
{
    // The probe's set, taken as it stands. It is already reconciled -- `Preprocess`
    // does that at its own boundary -- and it covers both driver families, which is
    // why the two stream parses that used to be here are gone rather than moved.
    auto includes = probed.paths;

    // The build's OWN depfile, when the probe came back with nothing and the reason
    // was not that its notes were unreadable.
    //
    // Kept rather than dropped with the parses, and the reason is asymmetric.
    // `Preprocess` has two documented ways to yield an empty set on a depfile driver
    // -- its scratch destination was not writable, or the driver wrote the file and
    // put nothing in it -- and it DEGRADES rather than failing, because an empty
    // dependency set costs the KEY only its moved-header protection. It costs the
    // MANIFEST everything: direct mode would be off in that tree permanently and
    // silently, on every compile. The build's own `-MF` names the same headers.
    //
    // Guarded on `unreadable` so it cannot paper over the localized case: an MSVC
    // build has no depfile to read there, and the operator needs the sentence below
    // rather than the second empty answer arrived at by a different route, which
    // `RecordManifest` turns into its "does not read" sentence.
    if (includes.empty() && !probed.unreadable)
        if (auto const depText = ReadDepFile(cmd))
        {
            includes = Cc::ParseDepFilePaths(*depText);
            // Reconciled here because this set came straight off disk, unlike the
            // probe's. Resolution is memoized and idempotent, so it costs a hash
            // lookup per path.
            reconciler.DependencyList(includes);
        }
    return includes;
}

/// Record the direct-mode manifest for a compile whose object bytes are already
/// stored, so the next compile of this TU can skip preprocessing.
///
/// Called from BOTH the hit and the miss path, and from the same source on each:
/// the dependency set the preprocess probe already produced for the cache key. The
/// probe ran this very translation unit with these very flags moments earlier, so
/// no extra compiler invocation is needed and no console text has to be re-parsed.
///
/// It used to parse the compiler's captured streams instead -- the real compile's on
/// a miss, the cached value's REPLAYED ones on a hit -- and both readings had a
/// locale in them. The miss path matched `cl`'s notes against a literal English
/// marker, so a localized Visual Studio recorded no manifest ever (issue #692); the
/// hit path parsed text the PRODUCER's compiler wrote, so a value produced on a
/// German machine was unreadable on an English one and vice versa. Taking the
/// probe's set closes both, because the probe is asked in English on a spawn whose
/// output nobody reads.
///
/// The manifest records the object's ordinary key
/// rather than causing a second copy of the object to be stored: see
/// DirectManifest::objectKey for why duplicating it is not affordable.
/// @param record The invocation record; read here, never written.
/// @param cfg             Launcher config.
/// @param cmd             The parsed compile command.
/// @param layout              This machine's roots.
/// @param workingDirectory    The directory this compile runs in; every relative
///                            path the driver reported resolves against it.
/// @param relativizedArgs     The relativized compile arguments.
/// @param toolchainStamp      The toolchain identity.
/// @param probed              The preprocess probe's own dependency answer.
/// @param objectKeyForPointer Key the object is already stored under; recorded in
///                            the manifest so the object is never stored twice.
/// @param reconciler      Translates a driver's spelling into this build's.
/// @param content         Where each entry's hash comes from: the input witness's T1'
///                        snapshot, the content the key was taken from (#1650).
/// @param includeSearch   The include-search environment, folded into the manifest key (#1756).
/// @param searchDirectories The compile's header search directories, for the shadow census (#1754).
/// @param listing         The filesystem the census lists.
/// @return Whether a manifest was offered to the cache: `No` on every refusal, each of which
///         has already said why; `Yes` once the STORE exchange has run.
[[nodiscard]] ManifestRecorded RecordManifest(InvocationRecord const& record,
                                              Config const& cfg,
                                              Cc::ParsedCommand const& cmd,
                                              PathCanon::Layout const& layout,
                                              std::filesystem::path const& workingDirectory,
                                              std::vector<std::string> const& relativizedArgs,
                                              std::string const& toolchainStamp,
                                              ProbedDependencies const& probed,
                                              std::string_view objectKeyForPointer,
                                              Cc::RootReconciler& reconciler,
                                              Cc::IManifestContent const& content,
                                              std::span<std::string const> includeSearch,
                                              std::span<std::string const> searchDirectories,
                                              Cc::IDirectoryListing const& listing,
                                              ProbesByContent const& keyedProbes)
{
    auto const workingDirectoryText = workingDirectory.string();
    auto const resolvedSource = reconciler.Source(cmd.source);
    auto const canonicalSource = Cc::CanonicalSourceToken(resolvedSource, layout, workingDirectoryText);
    if (!canonicalSource.has_value())
    {
        // Said out loud, because this is the refusal a real build meets and it used
        // to return in complete silence -- not even under PACE_VERBOSE. A
        // source with no canonical token can never key a manifest, so direct mode is
        // off for this translation unit permanently while the compile goes on
        // succeeding: nothing else in the log so much as mentions it (issue #68).
        NoteNoManifest(record, Cc::DescribeManifestFailure(canonicalSource.error()));
        return ManifestRecorded::No;
    }

    auto includes = ManifestDependencies(probed, cmd, reconciler);

    // Asked here as well as on the key path, because a manifest is the direct-mode
    // half of the same promise: an entry naming a path this host could not read is
    // revalidated against nothing, so a header edited inside it direct-hits forever.
    // The key path declines the whole compile for this; here there is nothing to
    // decline but the record itself.
    if (reconciler.UnreadablePaths() != 0)
    {
        NoteNoManifest(record, "a reported dependency path is not text this host can read");
        return ManifestRecorded::No;
    }

    // The manifest points at the object's ordinary key rather than causing a second
    // copy to be stored: L1 keeps values uncompressed, so duplicating objects would
    // double RAM pressure (27 GB -> 54 GB measured) where compression cannot help.
    //
    // The TU's own source is a field of its own rather than another element of the
    // include list: /showIncludes never names the primary source, and a GNU
    // depfile's rule deliberately excludes its own target, so a manifest without it
    // revalidates every header and not the file being compiled (issue #49 /
    // issue #51). BuildManifest refuses outright when it cannot record the TU,
    // which is what makes that a precondition rather than a comment here.
    //
    // Whether a dependency record reached us AT ALL is stated rather than left to be
    // inferred from the vector being empty. Nothing came back means we DID NOT
    // OBSERVE the dependencies, not that there are none: the two are different states
    // and an empty vector renders them identically (issue #512). The probe cannot
    // tell them apart -- a GNU compile with no `-MD`/`-MF` produces no depfile and no
    // notes, and so does an MSVC compile whose notes carry a prefix
    // `Cc::IncludeNoteMarker` does not match, which is every note a localized `cl`
    // prints when `VSLANG` could not be honoured. Reading either as "this TU includes
    // nothing" would record a manifest asserting the TU alone on every compile on
    // that machine, and such a manifest revalidates forever and serves its object
    // into any checkout that computes the key (issue #368).
    //
    // Said with a VALUE rather than by returning early, which is what this used to
    // do. That left `BuildManifest` -- a library entry point -- correct only because
    // of a guard one translation unit away that nothing in `DirectManifest.cpp`
    // could see. Now the caller states what it observed and the seam decides, so the
    // refusal is named (`DepsNotObserved`), names the source path, and a second
    // caller cannot omit it: `ReportedDependencies` has no default constructor, so
    // there is no way to leave the question unanswered.
    auto const reported = includes.size();
    auto manifest = Cc::BuildManifest(
        { .sourcePath = resolvedSource,
          .reportedDependencies = includes.empty() ? Cc::ReportedDependencies::NotObserved()
                                                   : Cc::ReportedDependencies::Observed(std::move(includes)),
          .workingDirectory = workingDirectoryText,
          .toolchainStamp = toolchainStamp,
          .objectKey = std::string { objectKeyForPointer },
          .content = content },
        layout);
    if (!manifest.has_value())
    {
        // One path and one reason, the shape the replay guard's STALE HIT note uses
        // and for the same reason: "why does this TU never cache" is otherwise a
        // whole investigation, and the answer is one path. This said
        // "uncanonicalizable source or include" for every refusal alike, which named
        // neither the file nor which of them it was (issue #68).
        //
        // One state gets a sharper sentence than the fault table can carry, and it
        // is the one an operator is least able to guess: the compiler DID report its
        // dependencies and this launcher could not read them. `DepsNotObserved`'s own
        // label -- "the compile produced no dependency record" -- is true of what was
        // observed and false about the world there, which is the string issue #692
        // exists to stop printing for this case. The refusal still comes from the
        // seam; only the wording is the caller's, because the provenance is.
        NoteNoManifest(record,
                       probed.unreadable
                           ? std::format("the compiler reported dependencies in a language this launcher does not read "
                                         "(its notes do not begin with \"{}\"), so direct mode cannot populate: {}",
                                         Cc::IncludeNoteMarker,
                                         resolvedSource)
                           : Cc::DescribeManifestFailure(manifest.error()));
        return ManifestRecorded::No;
    }

    // Both counts, for the reason the key's dependency-set note gives them: the pair
    // is what distinguishes "this TU only includes toolchain headers" (fine, the
    // stamp covers them) from "most of what the driver reported was filtered out",
    // which is the shape of a misconfigured root.
    //
    // It no longer has to carry the WORST case. "Every reported path filtered out"
    // used to reach here and record a manifest that still validated, which is what
    // made the pair the only way to see it; `BuildManifest` now refuses that outright
    // (`NoProjectDeps`, #319) and this line is not reached for it. What the pair is
    // still for is the partial version -- nine paths dropped of ten -- which is a
    // misconfigured root in every way but the one that trips the refusal.
    // Taken over the manifest's OWN entries, localized, so the census a hit takes later is over
    // exactly the same set by exactly the same derivation (#1754).
    auto const recordedFiles = Cc::LocalizedEntries(*manifest, layout);

    // A header a recorded file only ASKED about -- `__has_include` answering false -- was opened
    // by nobody, so it is in no entry and no tail: created later, it changed the compile and kept
    // the hit (#1755). Its operands join the census; a probe whose operand is not a header name
    // (a macro, a wrapper's parameter) cannot be listed, so nothing is recorded over that file.
    auto probes = ProbesOfRecordedFiles(recordedFiles, manifest->entries, keyedProbes);
    if (probes.changed.has_value())
    {
        NoteNoManifest(
            record,
            std::format("{} is no longer the content its manifest entry records, so its probes cannot be recorded",
                        *probes.changed));
        return ManifestRecorded::No;
    }
    if (probes.unresolved.has_value())
    {
        NoteNoManifest(record,
                       std::format("{} uses __has_include on something other than a literal header name (a macro "
                                   "operand, an alias of the operator, or an encoding this launcher does not read), "
                                   "so what it probes cannot be recorded",
                                   *probes.unresolved));
        return ManifestRecorded::No;
    }
    manifest->probedIncludes = std::move(probes.tails);
    manifest->shadowCensus = Cc::ShadowCensus(recordedFiles, manifest->probedIncludes, searchDirectories, layout, listing);

    // A header expanding the clock makes the unit's KEY change every second, but a manifest
    // validates on that header's bytes, which do not: recorded, it served yesterday's date the
    // next day (#1695). Only the main source used to be scanned.
    if (std::ranges::any_of(recordedFiles, [](std::string const& path) { return SourceReferencesVolatileMacro(path); }))
    {
        NoteNoManifest(record, "a recorded header uses __TIME__/__DATE__/__TIMESTAMP__");
        return ManifestRecorded::No;
    }

    Note(record.verbose,
         std::format(
             "manifest: {} entries from {} reported dependency path(s) plus the source; {} shadow candidate(s) present, "
             "{} __has_include operand(s)",
             manifest->entries.size(),
             reported,
             manifest->shadowCensus.size(),
             manifest->probedIncludes.size()));

    auto const manifestKey = Cc::ComputeManifestKey(*canonicalSource, relativizedArgs, toolchainStamp, includeSearch);

    // Wrap the manifest as a text-region-free compile value so the daemon's STORE
    // (which decodes every payload as one) accepts it.
    auto const manifestEncoded = Cc::EncodeManifest(*manifest);
    CompileValue manifestValue;
    manifestValue.objectBlob.assign(reinterpret_cast<std::byte const*>(manifestEncoded.data()),
                                    reinterpret_cast<std::byte const*>(manifestEncoded.data()) + manifestEncoded.size());
    auto const manifestFrame = EncodeCompileValue(manifestValue);
    StoreRaw(record,
             cfg.addr,
             cfg,
             manifestKey,
             std::string_view { reinterpret_cast<char const*>(manifestFrame.data()), manifestFrame.size() });
    if (record.verbose)
        std::cerr << "pace-cc: MANIFEST stored key=" << manifestKey << " entries=" << manifest->entries.size() << '\n';
    return ManifestRecorded::Yes;
}

/// What the input witness hashes (#1650): contents only when a manifest may be recorded. With
/// direct mode off there is no manifest, and the STORE is guarded by identity alone.
/// @param cfg Launcher config.
/// @return Whether the witness hashes contents.
[[nodiscard]] Cc::ContentHashing WitnessHashing(Config const& cfg)
{
    return cfg.direct ? Cc::ContentHashing::Yes : Cc::ContentHashing::No;
}

/// Whether a preprocessed HIT backfills its direct-mode manifest: in direct mode, and only when the
/// key's own snapshot (T1') was sound, since the manifest records the hashes taken there (#1650).
/// Says so when the witness is why not; the hit itself is served either way.
/// @param cfg     Launcher config.
/// @param witness The invocation's input witness, after its T1' snapshot.
/// @param verbose Whether to say so.
/// @return True when the manifest may be recorded.
[[nodiscard]] bool BackfillsManifest(Config const& cfg, Cc::InputWitness const& witness, bool verbose)
{
    if (!cfg.direct)
        return false;
    auto const atKey = witness.AtKey();
    if (Cc::RowOf(atKey.stability).manifest == Cc::KeepManifest::Yes)
        return true;
    Note(verbose, std::format("{}; served the hit, recorded no manifest", Cc::DescribeInstability(atKey)));
    return false;
}

/// T2's decision (#1650): whether a compiled object may be stored. When it may not, records the
/// verdict's outcome and finding, says so, and still records the manifest where the verdict's
/// `Cc::StabilityTable` row allows it -- from the content the key was taken from.
/// @param record         The invocation record; takes the row's outcome and the finding as its detail.
/// @param cfg            Launcher config; a manifest is recorded only in direct mode.
/// @param moved          The witness's verdict after the compile.
/// @param recordManifest Records the manifest from the keyed content; answers whether it did.
/// @return The permit `StoreCompiledObject` takes when the object may be stored; nullopt otherwise.
[[nodiscard]] std::optional<Cc::StorePermit> GuardStore(InvocationRecord& record,
                                                        Config const& cfg,
                                                        Cc::StabilityFinding const& moved,
                                                        std::invocable auto const& recordManifest)
{
    auto const& row = Cc::RowOf(moved.stability);
    if (auto permit = Cc::PermitStore(row))
        return permit;
    auto const keepsManifest = cfg.direct && row.manifest == Cc::KeepManifest::Yes;
    record.outcome = row.outcome; // INPUTS-MOVED for a moved input, UNCACHEABLE for an unobservable one (Ruling 10)
    // The row's FIXED sentence, never the path: `--show-stats` tallies this detail, and a path in it
    // ranks one row per file rather than one per cause (`RecordFallback`'s rule). The path is on
    // the verbose line below.
    record.outcomeDetail = row.sentence;
    // Recorded BEFORE the line, so the line says what happened rather than what was meant to: a
    // refusal inside the recording names its reason on the line above this one.
    auto manifestNote = std::string_view {};
    if (keepsManifest)
        manifestNote = recordManifest() == ManifestRecorded::Yes ? "; manifest recorded from the keyed content"
                                                                 : "; no manifest recorded";
    Note(record.verbose, std::format("{}; compiled, not stored{}", Cc::DescribeInstability(moved), manifestNote));
    return std::nullopt;
}

/// The object STORE after a miss, behind its root-bound marker when the object names a root.
///
/// Takes the input witness's `Cc::StorePermit` by value (the unnamed first parameter), so no path
/// reaches it without a verdict that allows the STORE (#1650): the guard is folded into the
/// operation rather than called beside it.
/// @param record    The invocation record.
/// @param cfg       Launcher config.
/// @param key       The object's portable key.
/// @param object    The fresh object, which `PlanStore` reads for the roots it names.
/// @param encoded   The encoded compile value to store.
/// @param checkout  This checkout's roots.
/// @param metMarker The marker the fetch met at the portable key, if any.
/// @return True when the daemon accepted the object. What the admission queue is told (R1): a waiter is
///         woken to an object that is there only when this said so.
[[nodiscard]] bool StoreCompiledObject(Cc::StorePermit /*permit*/,
                                       InvocationRecord& record,
                                       Config const& cfg,
                                       std::string const& key,
                                       CompileValue const& value,
                                       std::span<std::byte const> encoded,
                                       Cc::CheckoutRoots const& checkout,
                                       std::optional<Cc::CheckoutParts> const& metMarker)
{
    // WHERE the object goes is read off the object, and this is the one place that can:
    // it holds both the fresh object -- compiled here or returned by a worker, which is
    // why a dispatched compile needs nothing of its own -- and the roots it would name.
    // An object naming neither root is stored as it always was and keeps every
    // cross-checkout hit it ever had. One naming a root is keyed apart under the roots,
    // behind a marker at the portable key, so another checkout following the marker
    // MISSES rather than being served a `__FILE__` or a `source_location` naming this
    // one; see RootBinding.hpp for the whole of it and for why the scan errs broad.
    //
    // The marker is stored FIRST: between the two stores, a reader in another checkout
    // then misses rather than being served whatever the portable key held before.
    //
    // And off every file stored beside it (`ScanStoredValue`): gcov's notes name the working
    // directory and the source even where the object names neither (#1796).
    auto const plan = Cc::PlanStore(key, value, checkout, metMarker);
    if (plan.markerKey.has_value())
    {
        Note(record.verbose,
             std::format("root-bound object (it {}); storing it under key={} behind a marker at key={}",
                         plan.scan.evidence,
                         plan.objectKey,
                         *plan.markerKey));
        auto const marker = Cc::EncodeRootBoundMarker(plan.scan.parts);
        StoreRaw(record,
                 cfg.addr,
                 cfg,
                 *plan.markerKey,
                 std::string_view { reinterpret_cast<char const*>(marker.data()), marker.size() });
    }

    // Best-effort store: a failure here must never fail the build (the compile
    // already succeeded). Surface the outcome under verbose so store rejections
    // (e.g. a value over the server's --storage-max-value) are diagnosable — and
    // now with the daemon's own reason, which the bare acknowledgement byte the
    // old framing carried could never express. An unreachable daemon lands here as
    // a transport failure, which reads the same way it always did.
    auto const presented = Tickets(cfg, record.verbose).Present(cfg.addr);
    auto const outcome = CacheExchange(record,
                                       "store",
                                       cfg.addr,
                                       Wire::EncodeStore(Wire::StoreRequest { .key = plan.objectKey,
                                                                              .prefetchGroup = cfg.prefetchGroup,
                                                                              .srcRoot = cfg.srcRoot,
                                                                              .buildTree = cfg.buildTree,
                                                                              .value = encoded }),
                                       presented.credential,
                                       BudgetOf(cfg));
    if (outcome.IsHit())
        Note(record.verbose, std::format("STORED key={} bytes={}", plan.objectKey, encoded.size()));
    else if (outcome.kind == Cc::CacheOutcomeKind::Rejected)
        Note(
            record.verbose,
            std::format(
                "STORE key={} bytes={} {}", plan.objectKey, encoded.size(), Cc::RecordedReason(outcome, presented.missing)));
    else
        Note(record.verbose, std::format("STORE exchange failed key={}", plan.objectKey));
    return outcome.IsHit();
}

/// DIRECT MODE. Preprocessing a translation unit to derive its key costs ~1.4 s
/// on a large codebase (it expands ~25 MB of headers); re-hashing the project
/// headers a previous compile recorded costs ~18 ms. So before preprocessing,
/// try to reach the object through a stored manifest instead.
///
/// Any failure here just means we preprocess as before: direct mode never
/// decides a compile is uncacheable, only that it cannot shortcut.
///
/// @param record The invocation record this updates.
/// @param cfg              Launcher config.
/// @param cmd              The parsed compile command.
/// @param layout           This machine's source-root / build-tree layout.
/// @param workingDirectory The directory this compile runs in; the source path is
///                         resolved against it before it becomes a key input.
/// @param relativizedArgs  The command line with checkout-rooted paths tokenized.
/// @param toolchainStamp   The compiler identity folded into the manifest key.
/// @param reconciler       Translates a driver's spelling into this build's.
/// @param checkout         This compile's checkout, for following a root-bound marker.
/// @return The exit code if the object was served, nullopt to keep going.
[[nodiscard]] std::optional<int> TryDirectMode(InvocationRecord& record,
                                               Config const& cfg,
                                               Cc::ParsedCommand const& cmd,
                                               std::span<std::string const> argv,
                                               PathCanon::Layout const& layout,
                                               std::filesystem::path const& workingDirectory,
                                               std::vector<std::string> const& relativizedArgs,
                                               std::string const& toolchainStamp,
                                               Cc::RootReconciler& reconciler,
                                               Cc::CheckoutRoots const& checkout,
                                               std::span<std::string const> includeSearch,
                                               std::span<std::string const> searchDirectories,
                                               Cc::IDirectoryListing const& listing)
{
    auto const directStarted = std::chrono::steady_clock::now();
    // Every early return records how long the attempt took, so the statistics
    // show the cost of a direct-mode miss as well as a direct-mode hit.
    auto const giveUp = [directStarted, &record]() -> std::optional<int> {
        record.directMs = MsSince(directStarted);
        return std::nullopt;
    };

    // The same derivation RecordManifest uses, so the lookup and the recording
    // sides cannot spell this token differently — which for a relatively-named
    // source they did, one resolving it and the other not. The reconciliation is
    // part of that derivation: a driver's spelling has to collapse to the build's
    // on both sides, or the two tokens differ again by another route.
    auto const canonicalSource = Cc::CanonicalSourceToken(reconciler.Source(cmd.source), layout, workingDirectory.string());
    if (!canonicalSource.has_value())
        // Deliberately silent, unlike RecordManifest's identical guard. Being the
        // same derivation from the same inputs, this refuses exactly when the
        // recording side does and for exactly the same reason -- so a note here
        // would print every such fact twice per translation unit, which is the
        // per-TU noise the #66 gating reversal was about. The recording side is
        // where a refusal gets said, because that is the side that had something to
        // record.
        return giveUp();

    auto const manifestKey = Cc::ComputeManifestKey(*canonicalSource, relativizedArgs, toolchainStamp, includeSearch);
    auto const manifestBytes = FetchRaw(record, cfg, "manifest fetch", manifestKey);
    if (!manifestBytes.has_value())
        return giveUp();

    // Unwrap the compile-value envelope the manifest was stored in.
    auto const envelope = DecodeCompileValue(*manifestBytes);
    if (!envelope.has_value())
        NoteUndecodableValue(record, "the direct-mode manifest", envelope.error());
    auto const manifestSpan =
        envelope.has_value() ? std::span<std::byte const> { envelope->objectBlob } : std::span<std::byte const> {};
    auto const manifest =
        Cc::DecodeManifest(std::string_view { reinterpret_cast<char const*>(manifestSpan.data()), manifestSpan.size() });
    if (!manifest.has_value() || manifest->objectKey.empty())
        return giveUp();

    // Said by name, because this one is not an ordinary direct-mode miss. An empty
    // manifest validates on nothing at all -- `all_of` over no entries is true --
    // so it would serve its object however the sources move. `BuildManifest` cannot
    // write one, which makes it a decode artifact or an older format, and an
    // operator watching a miss rate move needs to see which of those it is rather
    // than a cache that merely looks cold.
    //
    // `Note`, not `Warn`: this is a cache fact, and the compile carries on to its
    // ordinary preprocessed key rather than falling back to the real compiler.
    if (Cc::ManifestAssertsNothing(*manifest))
    {
        Note(record.verbose, "direct-mode manifest has no entries; refusing it rather than validating on nothing");
        return giveUp();
    }

    if (!Cc::ValidateManifest(*manifest, layout, toolchainStamp))
        return giveUp();

    // Every recorded header still holds what it held -- but a header created since, somewhere the
    // compiler searches before one of them, would now be read instead (#1754), and one a recorded
    // file asks `__has_include` about answers differently once it appears or goes (#1755). Said,
    // because a manifest refused for this looks exactly like a cold cache otherwise.
    if (Cc::ShadowCensus(
            Cc::LocalizedEntries(*manifest, layout), manifest->probedIncludes, searchDirectories, layout, listing)
        != manifest->shadowCensus)
    {
        Note(record.verbose,
             "direct mode: the headers present where the compiler looks differ from the ones the manifest recorded "
             "(one appeared in front of a recorded header, or one a __has_include asks about came or went); "
             "preprocessing instead");
        return giveUp();
    }

    record.directMs = MsSince(directStarted);
    // Follow the manifest's pointer to the object, which is stored exactly once
    // under its ordinary preprocessed key.
    auto served =
        TryServeFromCache(record, cfg, cmd, argv, manifest->objectKey, layout, workingDirectory, reconciler, checkout);
    if (served.has_value())
    {
        record.directHit = true;
        // Said, because a direct hit and a preprocessed hit trace the same `HIT key=` line:
        // without it, a direct mode that never validates anything reads as healthy.
        Note(record.verbose, "direct mode: the manifest validated; served without preprocessing");
    }
    return served;
}

/// The endpoints @p cfg names, as `Cc::AdmissionEndpointOf` and `Cc::PlanUnreachableAt` read them.
/// @param cfg Launcher config.
/// @return Views into @p cfg.
[[nodiscard]] Cc::LauncherEndpoints EndpointsOf(Config const& cfg) noexcept
{
    return Cc::LauncherEndpoints { .cache = cfg.addr, .scheduler = cfg.schedulerAddr };
}

/// Where the fleet queue is asked: always this machine's own node (`Cc::AdmissionEndpointOf`, Ruling 16),
/// whose merged `0xFC` surface answers when it leads and forwards to the leader when it does not.
/// @param cfg Launcher config.
/// @return The `host:port`; empty when there is nothing to ask.
[[nodiscard]] std::string_view AdmissionEndpoint(Config const& cfg) noexcept
{
    return Cc::AdmissionEndpointOf(EndpointsOf(cfg));
}

/// What a dispatch settles before anybody is asked where it runs.
///
/// Everything here is a fact about the command line and the toolchain, so it is decided ONCE and
/// serves both what the queue is asked (`Dispatchable`, and the fingerprint to place it by) and the
/// dispatch that follows a grant -- the second preprocess, which a compile granted a local slot
/// never pays, is not part of it.
struct DispatchPlan
{
    std::vector<std::string> args; ///< The arguments a worker is sent, already filtered.
    std::string fingerprint;       ///< This client's toolchain identity for matching a worker.
    std::string toolchainLabel;    ///< What a person calls the compiler; display only.
};

/// A refusal to dispatch this launcher made before asking anybody, as a value: what to record, what to
/// say, and what to act on.
///
/// A value rather than a recording made on the spot, because whether it is TRUE to record depends on
/// who is asked next (Ruling 12): with a scheduler named there is a fleet to refuse on behalf of, and
/// it is recorded at once; with none named the launcher does not know whether there is a fleet at all
/// until the queue grants something, and a refusal recorded for a fleet that does not exist reads as
/// a fleet that refuses -- on every host that merely runs a cache.
struct PlanRefusal
{
    Cc::DispatchRecording recording; ///< The dispatch axis's state and fixed tally reason.
    std::string note;                ///< The verbose line.
    std::string specifics;           ///< What to act on (`dispatchSpecifics`); empty when nothing is.
};

/// Record a refusal `PlanDispatch` made, now that it is true.
/// @param record The invocation record this updates.
/// @param refusal What `PlanDispatch` returned.
void RecordPlanRefusal(InvocationRecord& record, PlanRefusal const& refusal)
{
    if (!refusal.specifics.empty())
        record.dispatchSpecifics = refusal.specifics;
    (void) DeclineDispatch(record, refusal.recording, refusal.note);
}

/// Decide whether this compile may be dispatched at all, and with what.
///
/// Refuses for every reason that needs no worker: a command line a worker would not take, a queue
/// nothing reached a moment ago, a toolchain with no usable fingerprint. Records NOTHING: the caller
/// decides when the refusal is true to record (`PlanRefusal`).
/// @param cfg Launcher config.
/// @param cmd The parsed compile command.
/// @param argv The original full invocation.
/// @param compilerBanner The compiler's version line ALONE.
/// @param targetTriple The target this client generates for, stated on the wire.
/// @return The plan, or why this compile runs where it was asked.
[[nodiscard]] std::expected<DispatchPlan, PlanRefusal> PlanDispatch(Config const& cfg,
                                                                    Cc::ParsedCommand const& cmd,
                                                                    std::span<std::string const> argv,
                                                                    std::string_view compilerBanner,
                                                                    std::string_view targetTriple)
{
    // Refused before anything is sent when the command line carries something this
    // launcher cannot account for. See RemoteCompileArgs: refusing costs one local
    // compile, where stripping an unrecognised argument would change the generated
    // code and hand back an object nobody asked for.
    //
    // The target is stated in the SAME call rather than spliced in afterwards. It is
    // the caller's, probed once above the cache lookup because the key needs it, so
    // there is nothing here to defer and no second pass to justify -- and the rule
    // that the pin goes FIRST, so the build's own `--target=` or `-m32` still wins,
    // stays inside the function that owns the argument order, where it is tested.
    auto const args = Cc::RemoteCompileArgs(cmd, argv, targetTriple);
    if (!args.has_value())
    {
        // The offending flag varies per compile, so it rides the verbose line and the
        // log's specifics column, and never the tally -- otherwise one row per command
        // line instead of per cause.
        return std::unexpected { PlanRefusal { .recording = RefusedHere("the command line is not dispatchable"),
                                               .note = std::format("not dispatchable ({}); compiling locally", args.error()),
                                               .specifics = args.error() } };
    }

    // Asked BEFORE the second preprocess and the fingerprint, because saving those is
    // half the point: a scheduler nothing reached a moment ago costs this compile one
    // file read instead of a preprocess, a fingerprint and a full connect budget. One
    // launcher per translation unit is why the memo is a FILE; see ReachabilityMemo.hpp
    // for why it is safe to believe for fifteen seconds and not longer.
    auto const memoFiles = Cc::MakeDiskFiles();
    Cc::FileMemoStore memoStore { Cc::ReachabilityMemoPath(), *memoFiles };
    core::platform::SystemWallClock const wallClock;
    auto memo = Cc::ReachabilityMemo::Load(memoStore);
    // Refused only when every place the plan could be spent -- the queue at this machine's node, then a
    // named scheduler's `LEASE` -- was not reached a moment ago (`Cc::PlanUnreachableAt`).
    auto const unreached = Cc::PlanUnreachableAt(EndpointsOf(cfg), [&](std::string_view endpoint) {
        return memo.Remembers(Cc::MemoKind::SchedulerUnreached, endpoint, wallClock.now());
    });
    if (unreached.has_value())
        return std::unexpected { PlanRefusal {
            .recording = Cc::RememberedUnreachableRecording(),
            .note = std::format("not dispatched ({} at {}); compiling locally", Cc::RememberedUnreachableReason, *unreached),
            .specifics = {} } };

    // The DISPATCH identity, which is not the cache key's -- and it is built on the
    // BANNER ALONE, deliberately, where the key also folds the target.
    //
    // The two answer different questions and the same string cannot serve both. A
    // fingerprint decides which WORKER may serve this client: folding the target in
    // would split a developer-prompt launcher from a service-run worker, which is
    // the mismatch #145 removed, reintroduced for a fact the dispatch line now
    // states outright. A key decides which OBJECT may be served, and there the
    // target is load-bearing -- two machines with one clang-cl and two MSVC installs
    // print the same banner and need different objects.
    //
    // What the banner alone still cannot do is stand in for the include tree: two
    // machines can print an identical version line while resolving different
    // libstdc++ headers, and for distribution that is a wrong object rather than a
    // miss. So a worker is matched on a digest of the tree the driver OWNS -- never
    // the VC toolset or the SDK a `cl` or an MSVC-targeting clang borrows, which a
    // worker does not open for a preprocessed compile (#1656, `FingerprintTree`).
    //
    // Computed HERE rather than beside the stamp, so a HIT never pays it: it is a cache
    // read in the steady state, but several seconds the first time a machine sees a
    // toolchain. A MISS does pay it whenever there is a queue to ask -- the cache's own
    // node is one, so that is every miss with `PACE_ADDR` set, fleet or not. That is the
    // cost Ruling 12 accepted for letting the queue at the local node place compiles on
    // workers with no `PACE_SCHEDULER` named: a host that runs only a cache pays one
    // fingerprint per toolchain per machine, then a file read per miss.
    Cc::ThreadedParallelFor parallel;
    auto const identity = Cc::CachedToolchainFingerprint(
        ProcessRunner(), ToolchainHost(), cmd.compiler, compilerBanner, Cc::DriverOf(cmd.flavor), parallel);
    // What a person calls this compiler, so a scheduler with no worker for the fingerprint can name
    // it (`unserved-toolchain`). Derived by the one function the worker labels its own registration
    // with, so both ends spell one compiler alike. Display only -- the fingerprint decides.
    auto const toolchainLabel = Cc::ToolchainLabel(cmd.compiler, compilerBanner);

    // A digest that does not identify this toolchain is not dispatched with. The
    // outcome either way is a local compile -- a scheduler cannot match a value no
    // worker computes -- but sending it costs a round trip and, far worse, reports
    // as `NoWorker`, which reads as "the fleet has nobody on your toolchain" and
    // sends an operator to look at the fleet. This says which end is wrong.
    if (!identity.Usable())
        // `Refused` for the reason the comment above gives: sending it would report
        // as `NoWorker`, which reads as "the fleet has nobody on your toolchain".
        // The tally must not repeat that misdirection.
        return std::unexpected { PlanRefusal {
            .recording = RefusedHere("this toolchain has no usable fingerprint"),
            .note = std::format("not dispatched ({}); compiling locally", Cc::ExplainDefect(identity.defect).reason),
            .specifics = {} } };

    return DispatchPlan { .args = *args, .fingerprint = identity.fingerprint, .toolchainLabel = toolchainLabel };
}

/// Have a worker compile this translation unit, and leave the tree exactly as a
/// local compile would have left it.
///
/// Returns a `CompileRun` so the whole miss path below is unchanged and cannot tell
/// a dispatched compile from a local one: the object is on disk at `cmd.objPath`,
/// the dependency record is written, and the streams are in hand. One path to the
/// STORE, the manifest and the statistics, rather than two that can diverge.
///
/// ## The dependency record is written HERE, and that is not optional
///
/// A worker compiles preprocessed text, which has no `#include` left in it, so its
/// compiler reports no dependencies -- there are none to report. The build system
/// asked for them anyway, and an object with no dependency record makes Ninja stop
/// rebuilding this translation unit when its headers change: a wrong build with a
/// zero exit code that persists until someone cleans. It is the same defect the hit
/// path guards against in as many words.
///
/// The client already has the answer -- its own preprocess probe opened every one
/// of those headers to compute the key -- so it writes the record rather than the
/// worker inventing one. See DependencyOutput.hpp.
///
/// ## A remote failure is retried locally
///
/// When the remote compiler exits non-zero this returns nullopt, so the caller runs
/// the compile locally and reports THAT. A compile can fail because of the code, in
/// which case both runs agree and the user sees the same diagnostics; or because of
/// something about the worker, in which case the local run succeeds and the build
/// is right. Reporting the remote failure directly would make a bad node fail
/// builds that are fine, which is the failure mode that gets distribution turned
/// off and never turned back on. The cost is one wasted remote attempt.
///
/// @param record The invocation record this updates.
/// @param cfg Launcher config (scheduler endpoint, credential, timeout).
/// @param cmd The parsed compile command.
/// @param argv The original full invocation.
/// @param key The object key, for duplicate suppression at the scheduler.
/// @param compilerBanner The compiler's version line ALONE -- the fingerprint's
///        input, and deliberately not the cache key's, which also folds the target.
/// @param targetTriple The target this client generates for, stated on the wire.
/// @param dependencyPaths What the key's probe reported this TU depends on.
/// @return A run to continue with, or nullopt to compile locally.
[[nodiscard]] Cc::AdmittedDispatch TryRemoteCompile(InvocationRecord& record,
                                                    Config const& cfg,
                                                    Cc::ParsedCommand const& cmd,
                                                    std::span<std::string const> argv,
                                                    std::string_view key,
                                                    DispatchPlan const& plan,
                                                    std::vector<std::string> const& dependencyPaths,
                                                    Cc::AdmitTicket const* granted,
                                                    std::string_view admissionSource,
                                                    Wire::AskOrigin origin = Wire::AskOrigin::First)
{
    // Read AGAIN here, for the worker exclusions and to be told what this dispatch learned: the plan
    // asked it once, and a launcher that waited in a queue may be reading a newer one.
    auto const memoFiles = Cc::MakeDiskFiles();
    Cc::FileMemoStore memoStore { Cc::ReachabilityMemoPath(), *memoFiles };
    core::platform::SystemWallClock const wallClock;
    auto memo = Cc::ReachabilityMemo::Load(memoStore);

    // Preprocessed again, with `#line` markers this time. The key's text has them
    // suppressed so no checkout path reaches the key; a worker needs them, because
    // they are what marks system-header lines as system-header lines. Without that
    // the remote compile re-reports every warning inside libc++ or the CRT, which
    // under `-Werror` is a failed compile rather than noise.
    auto const preprocessRun = RunCaptureSplit(Cc::DispatchPreprocessCommand(cmd, argv));
    // The note says WHY (#1665): which exit and the first error line, because "failed"
    // alone took a manual re-run to read as `/WX` meeting a pragma `cl /E` ignores. The
    // stats reason stays one fixed string so the summary still counts these together.
    if (preprocessRun.exitCode != 0)
        return DeclineDispatch(record,
                               RefusedHere("the dispatch preprocess failed"),
                               std::format("dispatch preprocess failed ({}); compiling locally",
                                           Cc::DescribeFailedPreprocess(preprocessRun.exitCode, preprocessRun.err)));

    // A driver whose dispatched text leaves macros unexpanded (clang-cl, #1719) needs the
    // build's definitions IN the text, never on the worker's line: one `#define`/`#undef` per
    // switch, ahead of everything else. Empty for every other driver, which pays no copy.
    auto const macroPrologue = Cc::DispatchedMacroPrologue(cmd, argv);
    if (!macroPrologue.has_value())
        return DeclineDispatch(record,
                               RefusedHere("the dispatched text cannot carry the build's macro switches"),
                               std::format("{}; compiling locally", macroPrologue.error()));
    std::string const prologuedText = macroPrologue->empty() ? std::string {} : *macroPrologue + preprocessRun.out;
    std::string_view const dispatchedText = macroPrologue->empty() ? std::string_view { preprocessRun.out } : prologuedText;

    // What THIS compile records as its compilation directory, and the directory itself,
    // so a worker can make its object record the same thing. It is the launcher's own
    // working directory -- the local compile below runs with no directory of its own --
    // put through whatever `-fdebug-prefix-map` rules the build put on the line. Empty
    // when the build maps nothing, which is what tells the worker to map nothing
    // either (#506).
    //
    // `current_path()` rather than a seam: this is the one fact about the environment
    // that decides the answer, the function that uses it is pure and tested, and an
    // unreadable working directory is simply no mapping.
    //
    // **Read again here, and deliberately NOT the anchored value `RunCached` already
    // holds.** That one is put through `AnchorWorkingDirectory`, which re-spells the
    // resolved cwd in the vocabulary the layout's ROOTS use -- the right answer for
    // every prefix test in `DirectManifest`, and the wrong one here, where the only
    // vocabulary that decides anything is the DRIVER's. `main.cpp`'s read-once note
    // twelve hundred lines below governs the three consumers that need the layout's;
    // this is a fourth question.
    //
    // **And `current_path()` is not the driver's spelling either**, which is what
    // `CompilerWorkingDirectory` is for. `current_path()` is `getcwd(3)`, which resolves
    // every symlink, while both drivers report and compare `$PWD` when it names the same
    // directory -- so on any build reached through a link (macOS's `$TMPDIR`, under
    // `/var -> private/var`; a symlinked `/home`; a symlinked build directory) the rule
    // on the line spells the link and the resolved cwd does not match it. This predicted
    // "no mapping is in force" for a build that maps perfectly well, sent nothing, and
    // left the dispatched object recording the WORKER's directory while the local one
    // recorded `.` -- #506 unfixed, silently, by the fix for #506. The measurements are
    // on `CompilerWorkingDirectory`.
    //
    // A named value and not a `value_or` temporary: `DispatchRequest` holds views, and
    // this repository has been bitten three times by a value that borrows from
    // something it outlives.
    std::error_code cwdError;
    auto const workingDirectory = std::filesystem::current_path(cwdError);
    auto const compileDir = cwdError ? std::optional<Cc::MappedCompileDir> {}
                                     : Cc::MappedCompileDirectory(argv,
                                                                  Cc::DriverOf(cmd.flavor).family,
                                                                  Cc::CompilerWorkingDirectory(workingDirectory.string()));
    auto const compileDirPath = compileDir.has_value() ? compileDir->directory : std::string {};
    auto const compileDirReplacement = compileDir.has_value() ? compileDir->replacement : std::string {};

    // **What this compile would RECORD, not what the build system wrote** (#800).
    //
    // A compiler with debug info on records the name of the file it was handed, and
    // both drivers put the client's own `-fdebug-prefix-map` rules through it. The
    // worker maps its scratch path to whatever arrives here, and `RemoteCompileArgs`
    // drops the client's rules by design -- so a source argument that is ABSOLUTE and
    // matched by a rule on this line recorded the MAPPED spelling locally and the raw
    // one when the same translation unit was dispatched. Same key, two names.
    //
    // Measured on clang 22.1.8: sending this makes the dispatched object's
    // `DW_AT_name` byte-identical to the local one, where sending `cmd.source` leaves
    // it at the raw path. Relative source arguments -- the common case -- match no
    // rule and are unchanged.
    //
    // `value_or` on the ORIGINAL, because no rule governing it is the ordinary answer
    // and the raw spelling is what a local compile records then too. An empty
    // replacement falls back for a different reason: it is a legal reproducible-build
    // spelling for a DIRECTORY, and as a file name it is one `SafeSourceName` would
    // replace anyway, so sending it buys a name neither machine has.
    //
    // A named value and not a temporary, for the reason the block above states.
    auto const mappedSource = Cc::MappedByPrefixMapRules(argv, Cc::DriverOf(cmd.flavor).family, cmd.source);
    auto const sourceName = mappedSource.has_value() && !mappedSource->empty() ? *mappedSource : cmd.source;
    // The RAW spelling beside the mapped one, because a rewrite rule needs TWO operands
    // and `sourceName` is already the mapped half (#883).
    //
    // clang and gcc take `DW_AT_name` from different places, so #660's `sourceName` closes
    // one and not the other: clang takes it from the INPUT FILE PATH, which the worker
    // opens and can therefore map with a rule it builds itself, while gcc takes it from
    // the `#line` marker in the preprocessed text -- which names THIS machine's path, is
    // on no command line the worker sees, and matches no rule derived from the worker's
    // scratch root. The worker cannot know that string; only this process does.
    //
    // Both empty unless a rule actually CHANGED the spelling. When nothing maps the
    // source -- the ordinary case, a relative source argument matching no rule -- a pair
    // would spell `<x>=<x>`, a rule that rewrites nothing and costs an argument on every
    // dispatched compile. Emptiness is also how the worker is told to map nothing, so the
    // two ends agree by construction rather than by both remembering to be careful.
    auto const sourceRoot = (mappedSource.has_value() && !mappedSource->empty() && *mappedSource != cmd.source)
                                ? std::string_view { cmd.source }
                                : std::string_view {};
    auto const sourceRootReplacement = sourceRoot.empty() ? std::string_view {} : std::string_view { sourceName };

    // The workers a launcher failed to reach within the last minute, newest first: the
    // scheduler grants somebody else rather than the machine this build just failed to
    // dial. Read from the memo loaded above, never re-read, and named rather than a
    // temporary because `DispatchRequest` holds a view of it.
    auto const excludedWorkers = memo.Fresh(Cc::MemoKind::WorkerUnreached, wallClock.now());

    // Every endpoint the dispatch dials -- the scheduler, the worker its grant names, whoever
    // issued the lease -- is shown a ticket minted for it, so the credential handed to
    // `Dispatch` is none: the decorator asks per dial.
    auto const exchange = Cc::MakeTcpExchange(Notice(record.verbose));
    auto& tickets = Tickets(cfg, record.verbose);
    Cc::CredentialedExchange credentialed { *exchange, tickets };
    auto const request =
        Cc::DispatchRequest { .schedulerEndpoint = cfg.schedulerAddr,
                              .fingerprint = plan.fingerprint,
                              .objectKey = key,
                              .args = plan.args,
                              .family = Cc::DriverOf(cmd.flavor).family,
                              .preprocessed = dispatchedText,
                              .sourceName = sourceName,
                              .compileDir = compileDirPath,
                              .compileDirReplacement = compileDirReplacement,
                              .sourceRoot = sourceRoot,
                              .sourceRootReplacement = sourceRootReplacement,
                              .excludedWorkers = excludedWorkers,
                              .toolchainLabel = plan.toolchainLabel,
                              .admissionSourcePath = admissionSource,
                              .askOrigin = origin,
                              .ownMachine = [&tickets](std::string_view firstDialed, std::span<std::byte const> workerKey) {
                                  return Cc::GrantNamesOwnMachine(tickets, firstDialed, workerKey);
                              } };
    // An admission already placed this compile: the queue chose the worker and minted the token, so
    // there is no LEASE to ask for and no RELEASE to send. The grant's age starts when it ARRIVED.
    auto const outcome = granted != nullptr
                             ? Cc::Dispatch(credentialed, request, *granted, DispatchBudgetsOf(cfg), Cc::Credential {})
                             : Cc::Dispatch(credentialed, request, DispatchBudgetsOf(cfg), Cc::Credential {});
    // Every outcome is absorbed -- an Unreached scheduler is remembered, a completed lease
    // clears it -- and the file is written only when that changed anything.
    memo.Absorb(outcome, cfg.schedulerAddr, wallClock.now());
    memo.SaveIfChanged(memoStore);

    // What the fleet's own answer means on the statistics axis, decided once and in a
    // tested file -- `main.cpp` is in no test target. A decline whose DECLINING exchange
    // presented no ticket is recorded under WHY, which names the thing to fix.
    auto const fleetAnswer = Cc::RecordedReason(outcome, credentialed.Refusals());
    record.dispatchSpecifics = Cc::SpecificsFor(outcome);

    if (auto const* const refusedReply = core::findOrNull(RefusedReplyRows, outcome.status, &RefusedReplyRow::status))
    {
        // Not one of the two below, and not reported like them: a worker answering
        // about somebody else's compile -- or an address answering that is not the worker
        // at all (W-4) -- is a defect rather than a fleet declining, so it is announced
        // unconditionally and the sentence goes on the CACHE axis. That is why these are
        // the declines with no verbose line of their own.
        ReportRefusedReply(record, refusedReply->reason, outcome.detail);
        return DeclineDispatch(record, fleetAnswer, std::nullopt);
    }
    if (!outcome.Ran())
    {
        // Declined and Unavailable are both ordinary and both end the same way, but
        // they are fixed in different places, which is why they are two states. The
        // reason is named because "distribution stopped working" is otherwise a
        // whole investigation, and the answer is one line.
        //
        // A worker that refused a job the QUEUE admitted for a reason a queue answers (full, cordoned,
        // stopping, out of memory budget) is not a reason to compile here: the request goes back, and
        // the caller does that. Nothing is recorded as a fall-back for it, because none happens.
        if (granted != nullptr && Cc::IsWorkerCapacityRefusal(outcome))
        {
            Note(record.verbose,
                 std::format("worker {} refused the admitted job ({}); asking the queue again",
                             Cc::DescribeWorkerReached(outcome),
                             outcome.detail));
            return Cc::AdmittedDispatch { .run = std::nullopt, .setback = Cc::WorkerSetback::Refused };
        }
        // A worker's machine killed the compiler for memory: not compiled here at once, but asked for once more
        // after a kill (#1770). Recorded as the kill, which whatever follows -- a dispatch elsewhere, a local
        // compile the queue placed here -- records over.
        if (granted != nullptr && Cc::IsWorkerCompileKilled(outcome))
        {
            ApplyDispatchRecording(record, fleetAnswer);
            Note(record.verbose,
                 std::format(
                     "worker {} killed the compile for memory ({})", Cc::DescribeWorkerReached(outcome), outcome.detail));
            return Cc::AdmittedDispatch { .run = std::nullopt,
                                          .setback = Cc::WorkerSetback::Killed,
                                          .killedPeakBytes = outcome.killedPeakBytes };
        }
        return DeclineDispatch(record, fleetAnswer, std::format("not dispatched ({}); compiling locally", outcome.detail));
    }
    if (outcome.exitCode != 0)
        // A worker RAN the compiler and this client is about to throw the result
        // away, which is `Discarded` -- see `Cc::DispatchOutcome`. It is the only
        // place a node failing compiles that are fine is visible at all: the build
        // stays green because the local retry succeeds, so a rising count is the
        // signal. Which of the two it was -- broken code or a broken node -- needs
        // the local retry's verdict, which this function never sees, so the reason
        // claims neither.
        return DeclineDispatch(record,
                               Discarded("a worker compile failed and was retried locally"),
                               std::format("worker {} reported exit {}; recompiling locally to confirm",
                                           Cc::DescribeWorkerReached(outcome),
                                           outcome.exitCode));

    // The depfile FIRST and the object LAST (`RestoreOutputs`): the object's rename is the
    // commit, so a failure between the two leaves the OLD object, out of date against the
    // edited source, beside a new dependency record -- which costs a rebuild. The other
    // order left a new object with a fresh timestamp beside the previous build's record.
    // The rule the DRIVER would have written (#1696): its `-MT`/`-MQ` targets and its `-MP`
    // phony rules, which the STORE that follows then files for every later hit.
    auto const depRules = Cc::DepFileRulesOf(cmd, argv);
    auto const depFileText =
        cmd.depPath.empty() ? std::string {}
                            : Cc::RenderDepFile(depRules.targets, dependencyPaths, depRules.phonyPerDependency, cmd.source);
    // No file beside the object: a compile that writes one is never dispatched
    // (`RemoteCompileArgs`), since a worker returns the object alone.
    if (auto const restored = RestoreCompileOutputs(cmd, outcome.object, depFileText, {}); !restored.has_value())
        return restored.error().role == Cc::OutputRole::Object
                   ? DeclineDispatch(record,
                                     Discarded("the dispatched object could not be written"),
                                     "could not write the dispatched object; compiling locally")
                   : DeclineDispatch(record,
                                     Discarded("the depfile for a dispatched compile could not be written"),
                                     "could not write the depfile for a dispatched compile; compiling locally");

    // The notes, in whichever form this build asked for: a depfile and `/showIncludes` can
    // both be wanted at once, and neither is inferred from the other.
    Cc::CompileRun run { .exitCode = 0, .out = outcome.stdoutText, .err = outcome.stderrText };
    if (cmd.wantShowIncludes)
    {
        // Said on every dispatched compile that synthesises notes, because this is the
        // one line that answers "why did my build stop rebuilding this file".
        //
        // The launcher is GUESSING whenever nothing named the prefix, and it cannot do
        // better: `msvc_deps_prefix` is a value the build holds and never exports. Being
        // wrong is SILENT -- Ninja does not complain about a note it fails to match, it
        // prints it as ordinary compiler output and records nothing -- so the guess is
        // stated rather than merely made. What it costs is on `RenderShowIncludes`.
        //
        // Verbose rather than unconditional: an English toolchain is the common case and
        // would get this on every dispatched translation unit, which is how a diagnostic
        // becomes noise nobody reads. It carries the prefix and where that came from and
        // nothing else -- what the prefix has to equal is one `--help` away, and the note
        // COUNT would be the pre-dedup figure, since `RenderShowIncludes` uniques them.
        //
        // Deliberately NOT keyed on `ProbedDependencies::unreadable`. That predicate feeds
        // a message and nothing else by contract, and #825 records the claim underneath it
        // -- which stream `cl` writes its notes to -- as unmeasured and stated two ways in
        // this tree. A guard resting on it may not fire for `cl` at all, which is what
        // #821 was reverted for: it read in the source like a safety net and was close to
        // dead for its stated purpose.
        // Both arms name the variable, so it is spelled once and an operator reading
        // either sentence learns what to reach for.
        //
        // An empty dependency set is its own sentence, and NOT a claim about why. With
        // nothing to render, `RenderShowIncludes` returns nothing and "writing notes
        // with prefix X" is false -- said in exactly the investigation this line exists
        // for, and pointing at the one setting that cannot be the cause: no prefix, right
        // or wrong, changes an empty set. That is an OBSERVED property of the span about
        // to be rendered rather than a reading of `ProbedDependencies::unreadable`, so it
        // is not the guard the paragraph above refuses -- and it names no cause, because
        // "no dependency flags on this command line" and "the probe's notes could not be
        // read" both arrive here and are fixed in different places.
        if (dependencyPaths.empty())
            Note(record.verbose,
                 "/showIncludes: no dependencies to write, so this translation unit gets no notes at all "
                 "and the build records none for it");
        else
            // The source is the table's own label rather than a ternary, so a fourth
            // row is a row and the three answers stay distinguishable: "you named
            // this", "the compiler said so" and "nobody said, so English" send an
            // operator to three different places.
            Note(record.verbose,
                 std::format("/showIncludes: writing notes with prefix \"{}\" ({})",
                             cfg.showIncludesMarker,
                             Cc::MarkerSourceLabel(cfg.showIncludesMarkerSource)));
        // Prepended, not appended: `cl` emits its notes before its diagnostics, and
        // the stored value's region ordering is what a later hit replays verbatim.
        //
        // "Replays verbatim" is load-bearing and is why #879 carries a second mechanism.
        // This text becomes a STORED region; the key does not fold the marker; and a
        // German and an English toolset of one version key identically by design (the
        // identity probe is forced to English, #692). So setting the variable on one
        // machine can make its differently-localized PEERS under-rebuild: they replay a
        // prefix their Ninja does not match.
        //
        // That is NEW breakage on a machine that had none, not a relocation of the old
        // breakage -- before this setting existed every stored value carried the English
        // marker, so English machines always matched and only localized ones were broken.
        // Saying "which machine is affected has changed" reads as a wash and is wrong;
        // the previously-working English builders are the ones newly at risk.
        //
        // What makes it shippable is that the hatch is OPT-IN: the marker defaults to
        // `IncludeNoteMarker`, so no fleet changes behaviour until an operator sets the
        // variable, and that operator is the one the docs can warn. Closing it properly
        // is a key or value-format bump, which is deliberately not this change.
        run.out = Cc::RenderShowIncludes(dependencyPaths, cfg.showIncludesMarker) + run.out;
    }

    // The object is kept, so this is a plain `Dispatched`. Recorded HERE rather than
    // beside the call above, because every branch between the two returns through
    // `DeclineDispatch` and a state written up front would be overwritten by each of
    // them -- an ordering nothing would enforce.
    ApplyDispatchRecording(record, fleetAnswer);
    Note(record.verbose, std::format("DISPATCHED to {} key={}", Cc::DescribeWorkerReached(outcome), key));
    return Cc::AdmittedDispatch { .run = std::move(run), .setback = Cc::WorkerSetback::Failed };
}

/// Open an admission for one compile, or decline to ask.
///
/// **Declines before dialling whenever this invocation already learned the node is not there**, because
/// asking would cost a connect budget to be told what is known -- a refused loopback connect on Windows
/// can take the whole second, per translation unit of a build, against a node that is stopped. That is
/// "a node stopped is exactly as before": two things are asked of the invocation's own evidence, never
/// of a fresh dial -- whether its FETCH, to the same endpoint, was served, and whether a launcher a
/// moment ago could not reach it (`ReachabilityMemo`).
/// @param record The invocation record, for the verbose gate.
/// @param cfg Launcher config.
/// @param fetched How this invocation's FETCH ended; disengaged when it made none.
/// @param request What to admit.
/// @param memo What recent launchers learned about reachability.
/// @return The session, or null when the queue is not to be asked.
[[nodiscard]] std::unique_ptr<Cc::IAdmitSession> OpenAdmission(InvocationRecord const& record,
                                                               Config const& cfg,
                                                               std::optional<Cc::CacheOutcomeKind> fetched,
                                                               Wire::AdmitRequest const& request,
                                                               Cc::ReachabilityMemo const& memo)
{
    auto const endpoint = AdmissionEndpoint(cfg);
    core::platform::SystemWallClock const wallClock;
    switch (Cc::DecideAskFrom(endpoint, cfg.addr, fetched, memo, wallClock.now()))
    {
        case Cc::AskVerdict::Ask:
            break;
        case Cc::AskVerdict::FetchNotServed:
            Note(record.verbose, "not asking the fleet queue: this node did not serve the fetch");
            return nullptr;
        case Cc::AskVerdict::RememberedDown:
            Note(record.verbose, std::format("not asking the fleet queue: {} was not reached a moment ago", endpoint));
            return nullptr;
        case Cc::AskVerdict::NoEndpoint:
        case Cc::AskVerdict::Last:
            return nullptr;
    }
    auto const presented = Tickets(cfg, record.verbose).Present(std::string { endpoint });
    return Cc::OpenAdmitSession(endpoint,
                                presented.credential,
                                request,
                                Cc::DefaultAdmitBudget(),
                                [verbose = record.verbose](std::string_view line) { Note(verbose, line); });
}

/// An admission failed open: say so, and remember a node nothing reached.
/// @param record The invocation record, for the verbose gate.
/// @param cfg Launcher config.
/// @param memo The reachability memo this invocation holds; updated and saved when it learned something.
/// @param store Where it is kept.
/// @param reason The session's own words.
void NoteAdmissionFailedOpen(InvocationRecord const& record,
                             Config const& cfg,
                             Cc::ReachabilityMemo& memo,
                             Cc::IMemoStore& store,
                             std::string const& reason)
{
    Note(record.verbose, std::format("not queued ({}); compiling as before", reason));
    if (reason != Cc::AdmitUnreachedReason())
        return;
    core::platform::SystemWallClock const wallClock;
    memo.Note(Cc::MemoKind::SchedulerUnreached, AdmissionEndpoint(cfg), wallClock.now());
    memo.SaveIfChanged(store);
}

/// Run one compile the cache will not hold under the queue, so it takes a slot and its memory like
/// every other compile on this host: one that writes a second artefact (a BMI, a precompiled header,
/// `cl`'s shared PDB, a `/Yu` compile) or is no compile at all, and one `RunCached` declined into a
/// plain compile with NO STORE (Ruling 14).
///
/// Admitted `LocalOnly` and not `storable` (nothing is stored, so nothing may be answered `Stored` or
/// shared with a waiter). It asks the node only what this invocation does not already know: a FETCH
/// this invocation made (`InvocationRecord::fetched`) that the node did not serve, or a memo entry a
/// FETCH a moment ago left (`Cc::RememberUnreachedFetch`), means no dial -- and a node nothing reached
/// is remembered from the admission itself.
/// @param record The invocation record.
/// @param cfg Launcher config.
/// @param cmd The parsed compile command.
/// @param args The full invocation.
/// @return The exit code.
[[nodiscard]] int RunPassthrough(InvocationRecord& record,
                                 Config const& cfg,
                                 Cc::ParsedCommand const& cmd,
                                 std::span<std::string const> args)
{
    auto const files = Cc::MakeDiskFiles();
    Cc::FileMemoStore memoStore { Cc::ReachabilityMemoPath(), *files };
    auto memo = Cc::ReachabilityMemo::Load(memoStore);
    std::error_code cwdError;
    auto const workingDirectory = std::filesystem::current_path(cwdError).string();
    auto const treeLabel = Cc::TreeLabelOf(cwdError ? std::string {} : workingDirectory, cfg.srcRoot);
    auto const acceptedCodecs = Cc::AvailableCodecs();
    Wire::AdmitRequest const admit { .kind = Wire::AdmitKind::LocalOnly,
                                     .fingerprint = {},
                                     .cacheKey = {},
                                     .sourcePath = {},
                                     .treeLabel = treeLabel,
                                     .storable = false,
                                     .acceptedCodecs = acceptedCodecs,
                                     .excluded = {},
                                     .toolchainLabel = {} };
    Cc::MissSeams const seams {
        // Whatever the flow asks -- a worker cannot have failed a compile no worker was granted -- the
        // request stays the local-only one above.
        .open =
            [&](std::optional<std::string_view>, Wire::AskOrigin origin) {
                auto asked = admit;
                asked.origin = origin;
                return OpenAdmission(record, cfg, record.fetched, asked, memo);
            },
        // Nothing is stored, so nothing is ever answered `Stored`; a miss is what one would read as.
        .serveStored = []() { return Cc::StoredFetch { .kind = Cc::StoredFetchKind::Missed, .code = 0 }; },
        // Local-only, and no plan was made: nothing a fleet refused.
        .granted = [](Cc::AdmitTicket const&) {},
        .dispatchAdmitted = [](Cc::AdmitTicket const&) { return Cc::AdmittedDispatch {}; },
        .dispatchUnadmitted = [](Wire::AskOrigin) -> std::optional<Cc::CompileRun> { return std::nullopt; },
        .compileLocal = [&](Cc::LocalPlacement placement) { return RunLocalCompile(record, args, placement); },
        .finish = [&](Cc::CompileRun& run,
                      bool&) { return ReplayPlainCompile(run, Cc::StreamGrammar(cmd.flavor), cfg.showIncludesMarker); },
        .failedOpen = [&](std::string const& reason) { NoteAdmissionFailedOpen(record, cfg, memo, memoStore, reason); },
        .killed = [&](Cc::KillStep step) { NoteKillStep(record, step); },
    };
    auto const report = Cc::RunMiss(seams);
    // Added to what a cached path that declined into this one already recorded: one invocation, one sum.
    AddQueued(record.queuedMs, report.queuedMs);
    record.peakMemoryBytes = report.peakMemoryBytes;
    // A plain compile always ends in a code: nothing it asks can settle it as anything else.
    return report.code.value_or(1);
}

/// How the FETCH step ended.
struct FetchStep
{
    bool decided {};           ///< The cache settled this invocation; `result` is what `RunCached` returns.
    std::optional<int> result; ///< The exit code, or nullopt to compile with no STORE (`Warn`'s answer).
};

/// Everything the phases of one cache-consulting compile share, and the state they hand each other.
///
/// `RunCached` builds the toolchain's answers, the roots and the witness once; the phases then run in the
/// order the key needs them -- `ComputeKey`, `Fetch`, `TraceMiss`, `AdmitAndCompile` -- each a member so
/// that the many values every one of them reads are named once instead of captured by a lambda apiece.
/// A reference member borrows from `RunCached`'s frame, which outlives this object.
struct CachedCompile
{
    InvocationRecord& record;                         ///< The invocation record every phase writes its finding to.
    Config const& cfg;                                ///< The launcher's configuration.
    Cc::ParsedCommand const& cmd;                     ///< The command, its driver flavour already corrected.
    std::span<std::string const> argv;                ///< The full command line.
    Cc::RootReconciler& reconciler;                   ///< The one object every compiler-emitted path passes through.
    PathCanon::Layout const& layout;                  ///< The reconciler's layout.
    std::vector<std::string> const& relativizedArgs;  ///< The arguments as the key hashes them.
    std::string const& compilerBanner;                ///< The driver's identity line.
    std::string const& targetTriple;                  ///< What the driver generates for; empty when it did not say.
    std::string const& toolchainStamp;                ///< Banner and target, joined once (`CacheCompilerId`).
    std::filesystem::path const& workingDirectory;    ///< The working directory in the layout's vocabulary.
    std::string const& workingDirectoryText;          ///< `workingDirectory` as text.
    Cc::CheckoutRoots const& checkout;                ///< This checkout's roots, for the root binding.
    Cc::IInputFiles const* inputFiles;                ///< The input files; never null.
    Cc::InputWitness& witness;                        ///< T0 .. T2 for this invocation (#1650).
    Cc::WitnessedManifestContent const& keyedContent; ///< The manifest's content, as the key was taken from it.
    std::span<std::string const> includeSearch;       ///< The include-search environment, for the manifest key.
    std::span<std::string const> searchDirectories;   ///< The header search directories, for the shadow census.
    Cc::IDirectoryListing const& listing;             ///< The filesystem the shadow census lists.
    bool dispatchConfigured;                          ///< A queue is named, so the compile is planned for placement.

    std::string key {}; ///< The cache key, once `ComputeKey` has run.
    // Kept alive past `ComputeKey` ONLY when a queue is configured, and it is the dependency PATHS rather
    // than the preprocessed text. A worker gets its own preprocess, with `#line` markers the key's copy
    // deliberately suppresses, so the text has no reader after the key -- the launcher once held several
    // megabytes of it alive across the whole compile for a consumer that no longer existed. The paths it
    // cannot re-derive: a worker sees no `#include` at all, so the client writes the dependency record.
    std::vector<std::string> dispatchDependencies {};
    // What the probe learned about this compile's dependencies, carried past the block the probe itself
    // dies in. Both readers of it come later: the manifest recorded on a MISS after the compile, and the
    // one backfilled on a HIT. Both used to parse the compiler's captured console text instead, and both
    // readings had a locale in them -- see `RecordManifest` (issue #692).
    ProbedDependencies probed {};
    /// What the key's inputs probe with `__has_include`, scanned at T1' and filed by content hash,
    /// so a manifest's probes are its entries' content's whatever the disk holds later (#1755).
    ProbesByContent keyedProbes {};
    /// When the cache phase began.
    std::chrono::steady_clock::time_point cacheStarted {};
    // How the fetch ended, for the two questions after it: whether a MISS may be traced, and whether the
    // STORE is worth the transfer. Carried as the kind rather than a `bool` derived from it, so both put
    // the same question to `Cc::CacheIsServing`. `Transport` is what `CacheOutcome` itself starts on and
    // means "we never got an answer", so it is the safe value to hold before the exchange overwrites it.
    Cc::CacheOutcomeKind fetchKind { Cc::CacheOutcomeKind::Transport };
    // The parts of the root-bound marker the fetch met when this compile's own copy was absent; disengaged
    // otherwise. Still a MISS; carried only so the MISS it records says why, in the one text its trace and
    // its reason share (`BoundMissReason`).
    std::optional<Cc::CheckoutParts> boundMiss {};
    // The parts the met marker named, for the STORE: an object stored behind a marker it met stays bound
    // to them whatever its own scan finds (`PlanStore`). Taken from EVERY followed marker, not only an
    // absent bound copy: one whose bound value is damaged, of another generation or stale reaches the
    // STORE too, and a portable store there would overwrite the marker for every checkout.
    std::optional<Cc::CheckoutParts> metMarker {};
    // A hit the FETCH found and refused as stale, so the compile that follows is the repair of an
    // entry rather than a cold miss, and its record says so (#1707).
    bool staleHit { false };
    // Whether the files this compile writes beside its object were emptied before it ran
    // (`Cc::ClearExtraOutputs`), which is what makes the ones read back after it its own (#1796).
    // Set by the LOCAL compile only: one dispatched never writes such a file here.
    bool extrasCleared { false };

    /// @param result What `RunCached` returns.
    /// @return A step that settled the invocation with @p result.
    [[nodiscard]] static FetchStep Settled(std::optional<int> result) noexcept
    {
        return FetchStep { .decided = true, .result = result };
    }

    /// Preprocess, reduce the dependency set and take the key (T0 .. T1').
    /// @return Decided when the invocation is settled here -- a decline or a failed preprocess -- else
    ///         undecided, with `key`, `probed` and `dispatchDependencies` filled.
    [[nodiscard]] FetchStep ComputeKey();

    /// Record the manifest from the content the key was taken from.
    /// @return Whether one was recorded.
    ManifestRecorded RecordManifestNow();

    /// FETCH, as a step that can be taken AGAIN: a compile the queue answers `Stored` fetches once more for
    /// the object another launcher has just stored, and that is this same step, not a copy of it.
    /// @return Decided when the cache settled the invocation -- a hit served, or a decline that compiles
    ///         with no STORE; undecided is a MISS.
    [[nodiscard]] FetchStep Fetch();

    /// Tell the launchers after this one that a node nothing reached is unreachable.
    /// @param outcome The FETCH's outcome.
    void RememberUnreachedFetch(Cc::CacheOutcome const& outcome) const;

    /// Record why the FETCH did not serve, and announce a refusal that will be true of every unit.
    /// @param outcome The FETCH's outcome.
    /// @param presented What the exchange presented, for a refusal its missing ticket explains.
    void NoteFetchFailure(Cc::CacheOutcome const& outcome, Cc::PresentedCredential const& presented) const;

    /// Act on a FETCH that returned a value: follow a marker, then serve, refuse or carry on to a MISS.
    /// @param outcome The FETCH's hit.
    /// @return Decided when the hit settled the invocation; undecided to compile for real.
    [[nodiscard]] FetchStep ServeHit(Cc::CacheOutcome const& outcome);

    /// Stamp the cache phase's time and, for a daemon that answered, trace the MISS and say why.
    void TraceMiss();

    /// Ask the fleet queue where the MISS runs, then run it there (#1728).
    /// @return What `RunCached` returns.
    [[nodiscard]] std::optional<int> AdmitAndCompile();

    /// What happens to a finished compile: replay its streams, and store the object when allowed.
    /// @param run The compile, local or dispatched.
    /// @param stored Set when the daemon accepted the object.
    /// @return The compile's exit code.
    [[nodiscard]] int FinishMiss(Cc::CompileRun& run, bool& stored);

    /// Reconcile the captured streams and the depfile into the value's text regions.
    /// @param run The finished compile.
    /// @param value The value whose `textRegions` are filled.
    /// @return False when a region names a path this host cannot read, so the value must not be stored.
    [[nodiscard]] bool FillTextRegions(Cc::CompileRun const& run, CompileValue& value);
};

FetchStep CachedCompile::ComputeKey()
{
    auto const preprocessStarted = std::chrono::steady_clock::now();
    // Scoped, and the text MOVED through it rather than copied: the preprocessed
    // form of a real translation unit runs to several megabytes, and everything
    // below — two round trips and, on a miss, the real compiler as a child
    // process — has no use for it once the key exists. Leaving it live held that
    // much dead memory resident for exactly as long as the machine is busiest.
    {
        auto probe = Preprocess(record, cmd, argv, reconciler);
        if (!probe.has_value())
            return Settled(Warn(record, "preprocess failed"));

        // Skip translation units that reference a time/date macro. `__TIME__` /
        // `__DATE__` / `__TIMESTAMP__` expand to a run-varying (second-granular)
        // string, so such a TU re-keys on every compile and can never hit —
        // caching it only churns the store. Preprocessing has already *expanded*
        // the macro (its name is gone from the output), so we scan the source file
        // text itself, matching sccache's refusal to cache these. Direct use in the
        // TU is the overwhelmingly common case; header-introduced use is rare and
        // its only cost is a permanent miss, never incorrectness.
        if (SourceReferencesVolatileMacro(cmd.source))
            return Settled(Decline(record, "uses __TIME__/__DATE__/__TIMESTAMP__; not caching (non-deterministic)"));

        // The dependency set is reduced to its portable form before it reaches the
        // key: canonical tokens only, sorted and deduplicated, with toolchain paths
        // dropped because the compiler identity above already covers them and
        // hashing them would end cross-machine sharing outright. A relative path is
        // resolved against the compile's working directory first, so it is
        // classified by the file it names rather than by how the driver spelled it.
        // See DependencyProbe.hpp, where each half of that filter is justified.
        // gcc reads `<header>.gch` in place of a header it includes when one sits beside it, and
        // nothing the key hashes shows it (#1700): the preprocessed text is the header's. A
        // compile that could read one is not cached.
        for (auto const& candidate:
             Cc::ImplicitPrecompiledHeaderCandidates(argv, Cc::DriverOf(cmd.flavor).family, probe->dependencyPaths))
        {
            std::error_code gchError;
            auto const path = Pace::PathFromNarrowText(candidate);
            if (path.has_value() && std::filesystem::exists(*path, gchError))
            {
                Note(record.verbose, std::format("precompiled header {} would be read in place of its header", candidate));
                return Settled(Decline(record, "gcc would read a precompiled header the key cannot see; not caching"));
            }
        }

        auto dependencies = Cc::KeyDependencySet(probe->dependencyPaths, layout, workingDirectory.string());

        // Both counts, because they answer different questions and only the pair
        // is diagnostic. An empty set means a moved header cannot re-key — the
        // property this whole input exists for, failing silently — and "the probe
        // reported nothing" (a driver that does not report on the preprocess line)
        // is a different defect from "every reported path was filtered out" (paths
        // the layout does not recognise as its own). Named for the same reason the
        // STALE HIT note names its path: otherwise this is a whole investigation.
        //
        // And the pair alone stopped being enough. `0 of M` was the fingerprint of
        // one fault (issue #66's short-name root, where nothing prefix-matches what
        // the driver echoes back) until issue #65 gave it a second (a drive-relative
        // path, which is anchored to nothing this machine can place). The reasons
        // are what tell those apart now; the counts alone told neither (issue #105).
        // Rendered by DescribeDropped rather than here, because main.cpp is in no
        // test target. Semicolon-separated from the filesystem-call count, which is
        // not a path count and must not read as another entry in the list.
        auto const dropped = Cc::DescribeDropped(dependencies);
        Note(record.verbose,
             std::format("dependency set: {} of {} reported path(s) keyed ({}{}{} filesystem call(s))",
                         dependencies.keyed.size(),
                         dependencies.Reported(),
                         dropped,
                         dropped.empty() ? "" : "; ",
                         PathResolver().FilesystemCalls()));
        NoteIfRootsDoNotDescribeCompile(record, cfg, cmd.source, dependencies, reconciler);

        // The one disposition that is not merely a drop. A drive-relative path under
        // no root is keyed by nothing here and stat'ed by nothing in ReplayGuard, so
        // a header moved inside it replays a depfile naming a file that is gone
        // (issue #104). The note above has already said how many there were; this
        // says what the launcher does about them.
        //
        // This is the AUTHORITATIVE ask: it reads what the compiler actually opened,
        // where the command-line ask near the top of this function depends on
        // `PathValueFlags()` recognising the flag that carried the path. Read off the
        // tally rather than re-derived from the paths — `PortableForm` already
        // classified every one of them, and a second walk asking the same question
        // is a second place for the answer to drift.
        if (dependencies.Count(Cc::PathDisposition::DriveRelative) != 0)
        {
            return Settled(Decline(record,
                                   "a reported dependency path is drive-relative under no root; not caching "
                                   "(neither keyed nor guarded)"));
        }

        // The same hazard reached by a different road, and it has to be its own ask
        // because `PortableForm` cannot see it: whether bytes are text is a property
        // of the HOST, and that function is pure. A path the reconciler could not
        // read went through untranslated, so it prefix-matches no root, keys as
        // toolchain and is stat'ed by nothing -- a moved header inside it would
        // replay a stored object under a zero exit code.
        //
        // Reachable only on Windows, and there only when a tool wrote a path in
        // neither UTF-8 nor the console output code page. The recovery is the
        // console: `chcp 65001` makes `cl` emit UTF-8 and this stops firing.
        if (reconciler.UnreadablePaths() != 0)
        {
            return Settled(Decline(record,
                                   "a reported dependency path is not text this host can read; not caching "
                                   "(neither keyed nor guarded) -- try a UTF-8 console code page"));
        }

        // The preprocessed text is MOVED in, not copied: it runs to several
        // megabytes on a real translation unit, on the hot path of a parallel
        // build. Nothing moves back out again -- a worker preprocesses a second
        // time, with the `#line` markers this copy deliberately suppresses -- so
        // `inputs` dies with the block and the text with it, which is the whole
        // point of the block.
        Cc::KeyInputs const inputs {
            .compilerId = toolchainStamp,
            .preprocessed = std::move(probe->preprocessed),
            .relativizedArgs = relativizedArgs,
            .dependencyPaths = std::move(dependencies.keyed),
        };
        key = Cc::ComputeKey(inputs);

        // Moved out AFTER the key is computed, so the key path pays nothing: the
        // KEYED subset went into `inputs` above as its own copy, and what is left on
        // the probe is the full list, which only a dispatch reads and which would
        // otherwise be dropped with the block.
        if (dispatchConfigured)
            dispatchDependencies = probe->dependencyPaths;

        // Copied just above rather than moved when a scheduler is configured, and
        // moved here in every case: two consumers want the same full list, and the
        // manifest's is the one that runs on every build rather than only on a
        // distributed one.
        probed = { .paths = std::move(probe->dependencyPaths), .unreadable = probe->dependenciesUnreadable };

        // The key is taken: the preprocess timer ends HERE, before the T1' snapshot below, so
        // `--show-stats`' preprocess latency measures what it always measured and the witness's
        // hashing does not move it for an unnamed reason.
        record.preprocessMs = MsSince(preprocessStarted);

        // T1': what the key was just taken from. These hashes are what a manifest records.
        auto keyedPaths = Cc::ManifestDependencyPaths(probed.paths, workingDirectoryText, layout);
        witness.Snapshot(keyedPaths, *inputFiles);
        if (cfg.direct)
        {
            keyedPaths.push_back(Cc::ResolveAgainst(reconciler.Source(cmd.source), workingDirectoryText, layout));
            keyedProbes = ProbesOfKeyedFiles(keyedPaths);
        }
    }

    return FetchStep {};
}

ManifestRecorded CachedCompile::RecordManifestNow()
{
    // Every manifest this invocation records -- the backfill on a HIT, the one kept when the
    // object is not stored, and the one after the STORE -- is built from the content the key was
    // taken from, never from the disk as it stands after the compile (#1650).
    return RecordManifest(record,
                          cfg,
                          cmd,
                          layout,
                          workingDirectory,
                          relativizedArgs,
                          toolchainStamp,
                          probed,
                          key,
                          reconciler,
                          keyedContent,
                          includeSearch,
                          searchDirectories,
                          listing,
                          keyedProbes);
}

void CachedCompile::RememberUnreachedFetch(Cc::CacheOutcome const& outcome) const
{
    if (outcome.kind == Cc::CacheOutcomeKind::Transport && Cc::MarksUnreachable(outcome.transportFailure))
    {
        auto const memoFiles = Cc::MakeDiskFiles();
        Cc::FileMemoStore memoStore { Cc::ReachabilityMemoPath(), *memoFiles };
        core::platform::SystemWallClock const wallClock;
        auto memo = Cc::ReachabilityMemo::Load(memoStore);
        if (Cc::RememberUnreachedFetch(
                memo, AdmissionEndpoint(cfg), cfg.addr, outcome.kind, outcome.transportFailure, wallClock.now()))
            memo.SaveIfChanged(memoStore);
    }
}

void CachedCompile::NoteFetchFailure(Cc::CacheOutcome const& outcome, Cc::PresentedCredential const& presented) const
{
    // Told apart, because an operator fixes them in different places. A
    // refusal is the daemon answering, so its own code and words become the
    // reason -- `--show-stats` then names a version mismatch instead of
    // lumping it in with an unreachable daemon. A transport failure has no
    // answer to quote: an endpoint that refused the connection, a peer that
    // broke mid-reply, or the budget running out, all under one FIXED
    // string so the tally gets a row per cause rather than one per compile.
    if (fetchKind == Cc::CacheOutcomeKind::Rejected)
    {
        // A refusal THIS exchange's missing ticket explains is recorded under WHY no
        // ticket was presented -- the thing to fix -- rather than the refusal it caused.
        WarnAndCarryOn(record, Cc::RecordedReason(outcome, presented.missing));

        // A refusal that will be true of every unit of this build is said out
        // loud, once per interval, whatever the verbosity (#181). The tally
        // above is correct and nobody reads it: #815 is a whole team building
        // through a cache answering "no" to every request for weeks, with a
        // `--show-stats` reason as the only trace.
        //
        // Throttled through the state directory rather than printed per unit,
        // because a line per translation unit is thousands of lines and gets
        // filtered -- which is worse than silence, since it buries everything
        // else with it.
        if (auto const* const row = Cc::PersistentRefusalFor(outcome.code);
            row != nullptr
            && Cc::ShouldAnnounceRefusal(
                Cc::StateDirectory(), cfg.addr, outcome.code, std::chrono::system_clock::now(), *Cc::MakeDiskFiles()))
            std::cerr << Cc::RefusalNoticeLine(cfg.addr, *row, outcome.message) << '\n';
    }
    else
        WarnAndCarryOn(record, "fetch exchange failed");
}

FetchStep CachedCompile::ServeHit(Cc::CacheOutcome const& outcome)
{
    // A marker is followed to THIS checkout's bound key here, and only here --
    // `ResolveFetchedObject` is the one place a fetched object value is
    // classified, so no path can write a marker to disk as an object file.
    auto const fetched = Cc::ResolveFetchedObject(outcome.value, key, checkout, BoundFetch(record, cfg));
    metMarker = fetched.markerParts;
    if (auto const* error = std::get_if<ProtocolError>(&fetched.answer))
    {
        NoteUndecodableValue(record, "the fetched object", *error);
        // CARRY ON rather than return, and that is what makes a generation
        // bump cost one cold cache instead of a permanent outage.
        //
        // `Warn` returns `nullopt`, and a `nullopt` out of `RunCached` reaches
        // `RunPassthrough` -- a plain compile with NO STORE. The key is
        // unchanged by a generation bump (only `objkey-v*` moves a key, and a
        // generation is deliberately not that), so the refused value stays
        // under the very key this build just computed, is fetched and refused
        // again on every later build, and is never overwritten. After an
        // upgrade that is EVERY key in the cache: a fleet that never caches
        // anything again, presenting as a slow build with a `--show-stats`
        // reason nobody reads.
        //
        // Falling through reaches the MISS path, whose STORE overwrites this
        // key with a value of this generation -- which is exactly what the
        // STALE-hit branch below already does, and for the same reason stated
        // there. `WarnAndCarryOn` is the spelling the fetch-failure arms above
        // use; the bucket an operator sees is unchanged.
        WarnAndCarryOn(record, DecodeFailureReason(*error));
    }
    else if (std::holds_alternative<Cc::BoundAbsence>(fetched.answer))
    {
        // The object under this key names paths this compile does not share. A MISS, and
        // the STORE after the compile writes this checkout's own copy under its
        // own bound key -- which is what makes the next compile here a hit.
        boundMiss = fetched.markerParts;
    }
    else if (auto const* decoded = std::get_if<CompileValue>(&fetched.answer))
    {

        // HIT: check what the value asserts, then write the object, reproduce
        // the depfile, and replay the streams (all with paths localized).
        //
        // Reproducing the depfile is not optional: skipping it silently breaks
        // incremental builds, because Ninja/Make would see no header
        // dependencies for this TU and stop rebuilding it when they change.
        auto const materialized = MaterializeHit(record, cmd, *decoded, layout, workingDirectory, cfg.showIncludesMarker);

        // What happens next is read from `CacheDecisionTable` rather than
        // spelled here, and that is the whole of #909: this file is in no test
        // target, so a three-way branch written out here is one no case can
        // reach. The table is exercised at every state by
        // `CacheDecision_test.cpp`; what is left in this file is the call.
        //
        // Not a `switch` with a `default` either -- on this decision the
        // default that reads as safest is `CompileWithoutStoring`, which is the
        // permanently-dead-cache behaviour a generation bump would hit.
        auto const action =
            Cc::DecideCacheAction(Cc::ObserveFetch(fetchKind, /*isHit=*/true, /*decoded=*/true, materialized.disposition));

        if (!Cc::CompilesForReal(action))
        {
            record.valueBytes = Cc::RestoredValueBytes(*decoded);
            record.cacheMs = MsSince(cacheStarted);

            // Backfill the direct-mode manifest from the hit we just served.
            //
            // Without this, direct mode could never populate on a cache that already
            // holds preprocessed-key entries: manifests would only ever be written by
            // the miss path, so a warm cache would preprocess forever.
            //
            // From THIS machine's probe rather than from the value's replayed
            // /showIncludes text, which is what it used to read. Both name the same
            // headers, but the replayed text was written by the producer's compiler
            // in the producer's language, so parsing it made the backfill work only
            // between machines that happened to share a locale (issue #692). The
            // probe already ran, so this still costs no compiler invocation.
            //
            // The hit is served whatever moved: its object was compiled from exactly the
            // text this key hashes. Only a manifest built from hashes that may not
            // describe that text is refused (#1650).
            if (BackfillsManifest(cfg, witness, record.verbose))
                RecordManifestNow();

            // The preprocessed-key hit, verified exactly as the direct-mode one
            // is. Both paths, because a wrong object served through either is the
            // same defect and a feature that covered one would be a feature an
            // operator could not rely on (#423).
            return FetchStep { .decided = true,
                               .result = FinishServedHit(record,
                                                         cfg,
                                                         cmd,
                                                         argv,
                                                         key,
                                                         fetched,
                                                         checkout,
                                                         ReplayContext { .value = *decoded,
                                                                         .layout = layout,
                                                                         .workingDirectory = workingDirectory,
                                                                         .reconciler = reconciler,
                                                                         .showIncludesMarker = cfg.showIncludesMarker }) };
        }
        if (!Cc::StoresResult(action))
        {
            // The object could not be written, so the cache is not usable on this
            // machine and a STORE would fail the same way -- the one observation that
            // skips the store (an unwritable DEPFILE compiles as a miss would). Named
            // at the site, because `check-cache-flow-continuations.sh` classifies
            // this call by the observation it spells. `Warn` returns nullopt, which
            // reaches `RunPassthrough` -- a plain compile with no store, which is
            // correct HERE and catastrophic one branch up, where the value is merely
            // of a generation this build cannot read.
            return FetchStep { .decided = true,
                               .result = Warn(record, Cc::CacheActionReason(Cc::FetchObservation::HitObjectUnwritable)) };
        }
        staleHit = materialized.disposition == HitDisposition::Stale;
        // Stale: the object is fine but the dependency record it carries is not
        // true here -- or the depfile this build names could not be written, which
        // says nothing against the entry -- so fall through and compile for real. The STORE that follows
        // overwrites this very key with a correct one, which is what repairs the
        // entry rather than leaving it to poison every later build.
        //
        // And if that STORE is refused for any reason, the build still converges:
        // the real compiler ran, so a correct depfile is on disk regardless, and
        // the cost degrades to a permanent miss for this key.
    }

    // MISS -- fall through to compile. A refused generation arrives here too,
    // which is what turns a bump into one cold cache rather than a dead one.
    return FetchStep {};
}

FetchStep CachedCompile::Fetch()
{
    auto const presented = Tickets(cfg, record.verbose).Present(cfg.addr);
    auto const outcome =
        CacheExchange(record, "fetch", cfg.addr, Wire::EncodeFetch(key), presented.credential, BudgetOf(cfg));
    fetchKind = outcome.kind;
    record.fetched = fetchKind;
    RememberUnreachedFetch(outcome);
    if (!Cc::CacheIsServing(fetchKind))
        NoteFetchFailure(outcome, presented);
    else if (outcome.IsHit())
        return ServeHit(outcome);
    // MISS -- fall through to compile. A refused generation arrives here too,
    // which is what turns a bump into one cold cache rather than a dead one.
    return FetchStep {};
}

void CachedCompile::TraceMiss()
{
    record.cacheMs = MsSince(cacheStarted);
    // Only a daemon that answered produces a MISS. A refusal and a transport
    // failure have already recorded themselves as fall-backs, and tracing a MISS
    // over the top would clear the reason `--show-stats` ranks and report a broken
    // cache as a cold one -- the exact conflation `CacheOutcomeKind` was split to
    // end, arriving by a different road.
    if (Cc::CacheIsServing(fetchKind))
    {
        // Which parts, from the marker -- and no claim about WHICH of them differs, which
        // this end cannot know: the trace and the tallied reason say the same thing.
        TraceOutcome(record,
                     staleHit ? Cc::Outcome::Stale : Cc::Outcome::Miss,
                     key,
                     boundMiss.has_value() ? Cc::BoundMissQualifier(*boundMiss) : std::string {});
        // A miss carrying a reason, as a crossed reply is: the cache answered honestly, and
        // what it holds under this key names paths this compile does not share -- or this
        // compile's own copy was evicted. Worth ranking, because a translation unit that is a
        // root-bound miss everywhere is one whose `__FILE__` or `source_location` keeps it
        // from ever being shared, and that is fixed in the source rather than in the cache.
        if (boundMiss.has_value())
            record.outcomeDetail = Cc::BoundMissReason(*boundMiss);
    }
}

bool CachedCompile::FillTextRegions(Cc::CompileRun const& run, CompileValue& value)
{
    auto const textGrammar = Cc::StreamGrammar(cmd.flavor);
    // Two regions, one per stream, in a fixed order (0=stdout, 1=stderr) so the
    // hit path replays each on its correct channel. Measured (#825): BOTH `cl` and
    // `clang-cl` emit /showIncludes on stdout under `/c` and on stderr under
    // `/EP` -- the channel follows the FLAG, not the driver.
    // `.agent/rules/compile-cache.md` holds the table and is where it stays; this
    // comment must not become a second home for it.
    //
    // Which is why nothing here depends on the answer, and the measurement says
    // that was the right call rather than a lucky one: a stored value's notes are
    // on stdout when a compile produced it and on stderr when a `/EP` run did, so
    // there is no single stream to prefer. We tag BOTH regions with the
    // ShowIncludes grammar, and a non-matching line in either is preserved
    // verbatim.
    //
    // Both are reconciled first, and only the STORED copy is: ReplayStreams above
    // has already passed the compiler's own bytes through untouched. The daemon
    // canonicalizes a STORE against the roots this launcher sends, which are the
    // AS-GIVEN ones — so a region still carrying a spelling the driver resolved
    // some other way would match neither root and be stored with this machine's
    // absolute paths in it. Reconciling here is what puts the two in one spelling;
    // sending the resolved roots instead would be the other way to do it, and it
    // is the way that breaks the replayed depfile (see RootReconciler).
    //
    // The MARKER is normalized before either of those, and it has to be first: the
    // grammar finds a note by its prefix, so a region still carrying a localized one
    // has no path spans as far as the reconciler or the daemon is concerned, and the
    // value is stored with this machine's absolute paths in it -- #229 reached
    // through a language pack rather than through a missing canonicalizer (#879).
    // Normalizing here rather than on a server is forced: only this machine knows
    // what language its own notes are in.
    //
    // `cfg.showIncludesMarker` is what this build believes its notes carry. On a
    // dispatched compile that is a FACT -- the notes were synthesised with it a few
    // hundred lines up -- and on a local one it is the operator's answer, or the
    // English default when nobody said otherwise. The unset localized case is
    // therefore still not canonicalized, and cannot be until the prefix is
    // discovered from the compiler (#878); it is unchanged rather than worsened,
    // because an unmatched marker rewrites nothing.
    auto const storedOut = PathCanon::NormalizeIncludeNoteMarker(run.out, cfg.showIncludesMarker);
    auto const storedErr = PathCanon::NormalizeIncludeNoteMarker(run.err, cfg.showIncludesMarker);
    auto const includeTextOut = reconciler.Region(storedOut, textGrammar);
    auto const includeTextErr = reconciler.Region(storedErr, textGrammar);
    value.textRegions.push_back({ .grammar = textGrammar, .bytes = includeTextOut });
    value.textRegions.push_back({ .grammar = textGrammar, .bytes = includeTextErr });

    // Region 2, when present, is the GNU depfile the compile just wrote. It is
    // tagged with the depfile grammar so the daemon canonicalizes the header
    // paths inside it — a depfile full of this machine's absolute paths would be
    // useless (and wrong) when replayed on another checkout.
    if (auto const depText = ReadDepFile(cmd))
        value.textRegions.push_back(
            { .grammar = PathCanon::Grammar::GccDepfile,
              .bytes = reconciler.Region(*depText, PathCanon::Grammar::GccDepfile, Cc::ParseDepFileTargets(*depText)) });

    // Asked AGAIN, after the regions above, and not only on the key path. Those
    // calls run the reconciler over every path span the grammars find in the
    // captured streams -- a wider set than the dependency list, and one the earlier
    // ask therefore cannot have covered. A span this host could not read went into
    // these regions untranslated, so the value would carry a spelling no consumer
    // can canonicalize, localize or check.
    if (reconciler.UnreadablePaths() != 0)
    {
        Note(record.verbose,
             "a captured region names a path that is not text this host can read; not caching "
             "-- try a UTF-8 console code page");
        return false;
    }

    // The dependency root is tokenized HERE, and every other root by the server. A server
    // canonicalizes with the two roots the STORE frame carries and knows no third; this
    // machine's dependency cache would otherwise reach the value as an absolute path, and a
    // hit on a machine whose cache sits in another home would replay a depfile naming headers
    // that are not there -- refused as stale, so the shared key would buy nothing. The
    // server leaves a `<DEPROOT>` span alone, and the hit localizes it against its own root.
    if (!layout.dependencyRoot.empty())
    {
        PathCanon::Layout const dependencyOnly { .sourceRoot = {},
                                                 .buildTree = {},
                                                 .dependencyRoot = layout.dependencyRoot };
        for (auto& region: value.textRegions)
            region.bytes = PathCanon::CanonicalizeRegion(region.bytes, region.grammar, dependencyOnly);
    }
    return true;
}

// MISS: ask the fleet queue where this compile runs, then run it there (#1728).
//
// A dispatched compile is shaped to look exactly like a local one -- object on
// disk at cmd.objPath, dependency record written, streams in hand -- so
// everything in `finishMiss` is unchanged and cannot tell the difference. That
// is deliberate: the STORE, the manifest and the statistics all have one path,
// and a second one would be a second place for them to diverge.
//
// Whatever the queue answers -- or does not -- ends in the same `finishMiss`, and the queue is
// told AFTER it: the STORE must be visible before the compiles waiting on this key are woken.
int CachedCompile::FinishMiss(Cc::CompileRun& run, bool& stored)
{
    //
    // These are COPIES, and deliberately so: the store below re-reads `run.out` and `run.err`
    // untouched. What a build system reads has its note paths collapsed here; what the cache
    // stores is collapsed by the SERVER, span by span, as it canonicalizes (generations 6 and 7,
    // `CanonicalizeRegion`) -- one collapse, `PathCanon::CollapseRelativeSegments`, on both sides.
    auto const textGrammar = Cc::StreamGrammar(cmd.flavor);
    auto const replayOut = Cc::CollapseNotePaths(run.out, textGrammar, cfg.showIncludesMarker);
    auto const replayErr = Cc::CollapseNotePaths(run.err, textGrammar, cfg.showIncludesMarker);
    ReplayStreams(replayOut, replayErr);
    // A spawn failure reports `NotSpawned`, which a POSIX exit status truncates to 255 —
    // an arbitrary code no build system can interpret. Normalize it the same way
    // the fall-back path does.
    int const code = run.exitCode == Cc::NotSpawned ? 1 : run.exitCode;
    if (code != 0)
        return code; // do not cache a failed compile

    // Nothing more is offered to a daemon that refused this launcher, or that was
    // never reached: the fetch above established it, and everything below exists
    // only to store -- reading the object back, reconciling the captured regions,
    // encoding the value and pushing it, megabytes per translation unit, spent to
    // be told the same thing again.
    //
    // It is also what keeps the fall-through above from costing an extra connect
    // per translation unit against a wrong address. The connect BUDGET, and why
    // this is not a claim that one connect is all a dead cache costs, are in
    // .agent/rules/distributed-compilation.md.
    if (!Cc::CacheIsServing(fetchKind))
    {
        // Worded so it is true of BOTH kinds. A refusal *is* an answer -- the daemon
        // spoke and declined -- and saying it "did not answer" would send an
        // operator to look for an unreachable daemon that is in fact running and
        // rejecting, which is the rule this tree records about reporting a refusal
        // under the wrong reason. The fall-back reason above already names which.
        Note(record.verbose, "the cache did not serve the fetch; not offering this object to it");
        return code;
    }

    // T2 (#1650). The object belongs to the key only if nothing the key was taken from moved
    // while the compile -- local or dispatched, whose second preprocess is inside this window --
    // was reading it.
    auto const moved = witness.AfterCompile(
        Cc::ManifestDependencyPaths(ManifestDependencies(probed, cmd, reconciler), workingDirectoryText, layout),
        *inputFiles);
    auto permit = GuardStore(record, cfg, moved, [this] { return RecordManifestNow(); });
    if (!permit)
        return code;

    auto const objectBytes = Cc::ReadFileBytes(cmd.objPath);
    if (!objectBytes.has_value())
    {
        // The compile itself succeeded, so this stays a MISS: only the caching
        // of it failed. Note() rather than Warn() keeps the recorded outcome.
        Note(record.verbose, "object missing after compile; not caching");
        return code;
    }

    CompileValue value;
    value.objectBlob = *objectBytes;

    // The files beside the object, read back as the object is (#1796) -- and only when their
    // paths were emptied before THIS compile ran (`compileLocal`), so what is read is the
    // compile's own and never an earlier build's leftover. One the compile was asked for and
    // did not write is a compile whose output this launcher does not understand, so nothing is
    // cached: a value without it would be a hit that restores the object alone.
    auto extras = Cc::ReadBackExtraOutputs(Cc::ExtraOutputFilesOf(cmd), extrasCleared);
    if (!extras.has_value())
    {
        Note(record.verbose, std::format("{}; not caching", extras.error()));
        return code;
    }
    value.extraOutputs = std::move(*extras);

    if (!FillTextRegions(run, value))
        return code;

    auto const encoded = EncodeCompileValue(value);
    if (!Cc::IsStorableSize(encoded.size(), cfg.maxStoreBytes))
    {
        // Still a MISS, and still a successful compile: the object on disk is
        // the real one. Only the caching of it is declined, and declined here
        // rather than by the daemon so the build does not spend the transfer to
        // be refused on every rebuild of this translation unit.
        Note(
            record.verbose,
            std::format(
                "value {} bytes exceeds {}={}; not caching", encoded.size(), Cc::EnvName::MaxStoreBytes, cfg.maxStoreBytes));
        return code;
    }

    stored = StoreCompiledObject(std::move(*permit), record, cfg, key, value, encoded, checkout, metMarker);
    // A compile the cache did not take is not the "compiled and stored" a MISS claims (#1707).
    if (!stored && (record.outcome == Cc::Outcome::Miss || record.outcome == Cc::Outcome::Stale))
        record.outcome = Cc::Outcome::StoreFailed;

    // Record the direct-mode manifest so the NEXT compile of this TU can reach the
    // object without preprocessing. The include set comes from the /showIncludes
    // output the compile just produced, so this costs no extra compiler run.
    //
    // The manifest holds a POINTER to the object's ordinary key, not a second copy
    // of the object: the two keys answer different questions (one from preprocessed
    // text, one from header hashes), but storing the bytes under both would double
    // the cached volume, and because L1 keeps values uncompressed that doubling
    // lands on RAM where compression cannot help. A direct hit therefore costs one
    // extra fetch to follow the pointer — see DirectManifest::objectKey.
    if (cfg.direct)
        RecordManifestNow();
    return code;
}

std::optional<int> CachedCompile::AdmitAndCompile()
{
    // The queue is asked where this compile runs. WHAT it answers is `Cc::RunMiss`'s to act on, in a
    // file a test reaches; this is HOW each step is performed.
    //
    // A plan, when there is one, is made BEFORE the queue is asked: a dispatchable request names its
    // toolchain, and the leader places it by that. A command line a worker would not take, or a
    // toolchain with no usable fingerprint, is `LocalOnly` -- it still takes a slot and its memory.
    //
    // A refusal the plan makes is recorded at once only when a scheduler is NAMED. With none named the
    // queue asked is the cache's own node, which may front no fleet at all; the refusal is then held,
    // and recorded only once that queue GRANTS something -- an admission that fails open leaves the
    // record `NotConfigured`, the truth about a host whose queue never answered.
    std::optional<DispatchPlan> plan;
    std::optional<PlanRefusal> pendingRefusal;
    if (dispatchConfigured)
    {
        auto planned = PlanDispatch(cfg, cmd, argv, compilerBanner, targetTriple);
        if (planned.has_value())
            plan = std::move(*planned);
        else if (DispatchConfigured(cfg))
            RecordPlanRefusal(record, planned.error());
        else
            pendingRefusal = std::move(planned.error());
    }

    // The `<SRCROOT>`-relative source, which keys the leader's shape estimate. Absent is not an error: the
    // estimate then rests on the key alone.
    auto const sourceToken = Cc::CanonicalSourceToken(cmd.source, layout, workingDirectoryText);
    std::string const admissionSource = sourceToken.has_value() ? *sourceToken : std::string {};

    auto const admitFiles = Cc::MakeDiskFiles();
    Cc::FileMemoStore admitMemoStore { Cc::ReachabilityMemoPath(), *admitFiles };
    core::platform::SystemWallClock const admitClock;
    auto admitMemo = Cc::ReachabilityMemo::Load(admitMemoStore);
    auto const unreachedWorkers = admitMemo.Fresh(Cc::MemoKind::WorkerUnreached, admitClock.now());
    std::vector<std::string_view> const excludedWorkers { unreachedWorkers.begin(), unreachedWorkers.end() };
    auto const treeLabel = Cc::TreeLabelOf(workingDirectoryText, cfg.srcRoot);
    auto const acceptedCodecs = Cc::AvailableCodecs();
    Wire::AdmitRequest const admit {
        .kind = Cc::GateDistribution(cfg.distribute, EndpointsOf(cfg)).AdmitKindFor(plan.has_value()),
        .fingerprint = plan.has_value() ? std::string_view { plan->fingerprint } : std::string_view {},
        .cacheKey = key,
        .sourcePath = admissionSource,
        .treeLabel = treeLabel,
        .storable = true,
        .acceptedCodecs = acceptedCodecs,
        .excluded = excludedWorkers,
        // What a leader with no worker for the fingerprint names it by; withheld when it
        // is not text the leader would keep.
        .toolchainLabel = plan.has_value() ? Cc::SendableToolchainLabel(plan->toolchainLabel) : std::string_view {}
    };

    Cc::MissSeams const seams {
        .open =
            [&](std::optional<std::string_view> failedWorker, Wire::AskOrigin origin) {
                if (!failedWorker.has_value())
                {
                    auto asked = admit;
                    asked.origin = origin;
                    return OpenAdmission(record, cfg, fetchKind, asked, admitMemo);
                }
                // A worker failed this compile: it runs HERE now, so it is asked for as a local compile, and
                // the worker that failed it is excluded along with the ones the memo already names. The leader
                // granted it once already, which the request says, so it is counted once.
                auto excludedAgain = excludedWorkers;
                excludedAgain.push_back(*failedWorker);
                auto here = admit;
                here.kind = Wire::AdmitKind::LocalOnly;
                here.excluded = excludedAgain;
                here.origin = origin;
                return OpenAdmission(record, cfg, fetchKind, here, admitMemo);
            },
        .serveStored =
            [&]() {
                auto const step = Fetch();
                if (!step.decided)
                    return Cc::StoredFetch { .kind = Cc::StoredFetchKind::Missed, .code = 0 };
                return step.result.has_value()
                           ? Cc::StoredFetch { .kind = Cc::StoredFetchKind::Served, .code = *step.result }
                           : Cc::StoredFetch { .kind = Cc::StoredFetchKind::Declined, .code = 0 };
            },
        .granted =
            [&](Cc::AdmitTicket const& ticket) {
                // A queue answered: a refusal the plan held is now about a fleet that exists.
                if (pendingRefusal.has_value())
                    RecordPlanRefusal(record, *std::exchange(pendingRefusal, std::nullopt));
                // A dispatchable request the fleet placed nowhere is recorded as the refusal the LEASE
                // path records for the same fleet, in its words (Ruling 11).
                if (!plan.has_value() || ticket.kind != Wire::GrantKind::Local)
                    return;
                if (auto const note = Cc::ExplainLocalGrant(ticket.localReason, plan->toolchainLabel); note.has_value())
                    (void) DeclineDispatch(record, note->recording, note->line);
            },
        .dispatchAdmitted = [&](Cc::AdmitTicket const& ticket) -> Cc::AdmittedDispatch {
            if (!plan.has_value())
                return {};
            // A leader that does not keep a machine off its own workers (#1745).
            return Cc::DispatchUnlessOwnMachine(
                ticket,
                [&](std::string_view firstDialed, std::span<std::byte const> workerKey) {
                    return Cc::GrantNamesOwnMachine(Tickets(cfg, record.verbose), firstDialed, workerKey);
                },
                [&] {
                    (void) DeclineDispatch(record,
                                           Cc::RecordingFor(Cc::DispatchStatus::Declined, Cc::DeclineCause::OwnMachine),
                                           std::format("not dispatched (the grant named {}, which is this machine); "
                                                       "compiling locally",
                                                       ticket.endpoint));
                },
                [&] {
                    return TryRemoteCompile(
                        record, cfg, cmd, argv, key, *plan, dispatchDependencies, &ticket, admissionSource);
                });
        },
        // Today's path when no queue answers: a LEASE, which needs a scheduler named -- and is not dialled
        // at one a launcher a moment ago could not reach, exactly as before a queue existed.
        .dispatchUnadmitted = [&](Wire::AskOrigin origin) -> std::optional<Cc::CompileRun> {
            if (!plan.has_value() || !DispatchConfigured(cfg))
                return std::nullopt;
            if (admitMemo.Remembers(Cc::MemoKind::SchedulerUnreached, cfg.schedulerAddr, admitClock.now()))
            {
                (void) DeclineDispatch(record,
                                       Cc::RememberedUnreachableRecording(),
                                       std::format("not dispatched ({} at {}); compiling locally",
                                                   Cc::RememberedUnreachableReason,
                                                   cfg.schedulerAddr));
                return std::nullopt;
            }
            return TryRemoteCompile(record, cfg, cmd, argv, key, *plan, dispatchDependencies, nullptr, {}, origin).run;
        },
        .compileLocal =
            [&](Cc::LocalPlacement placement) {
                // The files the compile writes beside its object, emptied first, so the store
                // reads back only what THIS compile wrote (#1796). A path that cannot be
                // emptied compiles all the same, and is not stored.
                auto const cleared = Cc::ClearExtraOutputs(Cc::ExtraOutputFilesOf(cmd));
                if (!cleared.has_value())
                    Note(record.verbose, std::format("{}; the compile's notes will not be cached", cleared.error()));
                extrasCleared = cleared.has_value();
                return RunLocalCompile(record, argv, placement);
            },
        .finish = [this](Cc::CompileRun& run, bool& stored) { return FinishMiss(run, stored); },
        .failedOpen =
            [&](std::string const& reason) { NoteAdmissionFailedOpen(record, cfg, admitMemo, admitMemoStore, reason); },
        .killed = [&](Cc::KillStep step) { NoteKillStep(record, step); },
    };
    auto const report = Cc::RunMiss(seams);
    record.queuedMs = report.queuedMs;
    record.peakMemoryBytes = report.peakMemoryBytes;
    // Disengaged: the cache, asked again after a `Stored` grant, settled this as a plain compile with no
    // STORE -- the same answer the first FETCH gives as `Warn`'s `nullopt`.
    return report.code;
}

/// What `-march=native` and its siblings name on THIS machine, asked of the driver itself (#1688).
///
/// The unit's own line with `-###` appended, because that runs nothing, writes nothing, and
/// resolves `native` against everything else the line says (`--target`, `-m32`).
/// @param argv The compile line, compiler first.
/// @param keyArgs The key's arguments, which gain the item naming the CPU.
/// @return False when the line names the host CPU and the driver did not resolve it, so the
///         compile cannot be keyed; true when it names none, or the item was appended.
[[nodiscard]] bool AppendHostCpuKeyItem(std::span<std::string const> argv, std::vector<std::string>& keyArgs)
{
    if (!std::ranges::any_of(argv.subspan(1), Cc::NamesHostCpu))
        return true;
    std::vector<std::string> listing { argv.begin(), argv.end() };
    listing.emplace_back("-###");
    auto const run = ProcessRunner().RunCaptureSplit(listing);
    auto hostCpu = run.exitCode == 0 ? Cc::HostCpuKeyItem(run.err) : std::nullopt;
    if (!hostCpu.has_value())
        return false;
    keyArgs.push_back(std::move(*hostCpu));
    return true;
}

/// Try to serve `cmd` from the cache; returns the process exit code if handled
/// (hit, or miss-then-compiled — locally or on a worker), or std::nullopt to
/// signal "fall back to a plain real compile".
///
/// A cache that refused or could not be reached is NOT one of those signals — see
/// `Cc::CacheIsServing`, and issue #236 for what returning here cost.
/// @param record The invocation record this updates.
/// @param cmd Taken BY VALUE so the driver flavour can be corrected in place once
///        the banner is known -- see `ClassifyCompilerFromBanner`. A copy of a few
///        strings, once per invocation, against a correction every consumer below
///        has to see the same way.
[[nodiscard]] std::optional<int> RunCached(InvocationRecord& record,
                                           Config const& cfg,
                                           Cc::ParsedCommand cmd,
                                           std::span<std::string const> argv)
{
    if (cfg.addr.empty() || cfg.srcRoot.empty() || cfg.buildTree.empty())
        return Warn(record, "missing PACE_ADDR/SOURCE_DIR/BINARY_DIR");

    // Read once here rather than wherever a relative path needs placing. Three
    // consumers need exactly this value — the replay guard, the manifest's own
    // recording, and the manifest key's source token — and reading it three times
    // is three chances for them to disagree about what a relative path means.
    //
    // current_path() through its error_code overload, and "." when even that
    // fails: the throwing overload would abort a launcher whose whole contract is
    // that a cache problem never breaks a build, and "." resolves a relative
    // dependency exactly as the compiler's own working directory would.
    //
    // Then re-spelled in the layout's vocabulary. getcwd(3) answers with the
    // kernel's RESOLVED path, so a build under a symlinked prefix (macOS `/tmp`,
    // any symlinked `/home`) reports a working directory that shares no string
    // prefix with the roots it is actually inside — and every root test here is a
    // prefix comparison. See AnchorWorkingDirectory.
    std::error_code cwdError;
    auto workingDirectory = std::filesystem::current_path(cwdError);
    if (cwdError)
        workingDirectory = ".";
    // Kept before anchoring, for the root binding: anchoring re-spells the directory in
    // the LAYOUT's vocabulary, and under a relative export (`.`) that vocabulary is
    // relative -- the anchored directory is `.` in every checkout, which is what bound
    // every checkout to one key.
    auto const processDirectory = workingDirectory.string();
    workingDirectory = Cc::AnchorWorkingDirectory(processDirectory,
                                                  { .sourceRoot = Cc::WithoutTrailingSeparator(cfg.srcRoot),
                                                    .buildTree = Cc::WithoutTrailingSeparator(cfg.buildTree),
                                                    .dependencyRoot = Cc::WithoutTrailingSeparator(cfg.depsRoot) });

    // One layout, and it is the build system's own spelling — every consumer of it
    // below either tokenizes against it or emits from it, and both want that form.
    // The reconciler holds the resolved spellings and is the only thing that sees
    // them; nothing downstream needs to know they exist. Taken FROM the reconciler
    // rather than built beside it, so the two cannot come to disagree about a
    // trailing separator or anything else the constructor normalizes.
    // The host's narrow-text policy goes in here and nowhere else, because this is
    // the one object every path a compiler emitted passes through. It is read from
    // the platform at exactly this call site so everything it reaches stays pure.
    Cc::RootReconciler reconciler {
        cfg.srcRoot,    cfg.buildTree,
        PathResolver(), Pace::HostNarrowTextPolicy(),
        cfg.depsRoot,   workingDirectory.is_absolute() ? workingDirectory.string() : processDirectory
    };
    PathCanon::Layout const& layout = reconciler.Layout();

    // Asked before ANYTHING else the cache does, direct mode included, and that
    // ordering is the point rather than the cost. A drive-relative path under no
    // root is dropped from the key and skipped by the replay guard, so a header
    // moved inside it is neither re-keyed nor noticed; the manifest a direct hit
    // validates came through the same filter, so it dropped that path too. Asking
    // here means such a build never consults an entry written under the old rules
    // — which is what closes this without re-keying every cache on every platform
    // (issue #104). See Cc::UnkeyableArgument for why this is not the only ask.
    if (auto const unkeyable = Cc::UnkeyableArgument(argv.subspan(1), layout))
    {
        // The argument goes in a Note and not in the reason: the reason is what
        // `--show-stats` tallies, and one carrying a path is a row per compile.
        Note(record.verbose, std::format("drive-relative path under no root, in argument {}", *unkeyable));
        return Decline(record,
                       "a command-line path is drive-relative under no root; not caching "
                       "(neither keyed nor guarded)");
    }

    // Directory-flavoured, because an argument's own last component can be the
    // aliased one — an `-I` pointing at a symlinked include directory is the
    // ordinary case — and there are few enough arguments that resolving each
    // completely costs nothing measurable.
    auto relativizedArgs = Cc::RelativizeArgs(
        argv.subspan(1), layout, [&reconciler](std::string_view path) { return reconciler.Directory(path); });

    // What `-march=native` names on THIS machine, asked of the driver itself (#1688): the
    // argument names no CPU, so without this two machines share an object built for one of
    // them. The unit's own line with `-###` appended, because that runs nothing, writes
    // nothing, and resolves `native` against everything else the line says (`--target`, `-m32`).
    if (!AppendHostCpuKeyItem(argv, relativizedArgs))
        return Decline(record, "the CPU -march=native names could not be resolved; not caching");
    // ONE probe for two questions where the driver allows it (#1237). The banner
    // and the target triple both come out of a clang driver's `-###`, and this is
    // a process per translation unit, so a second spawn here is a second spawn per
    // unit of the whole build. `driverOutput` is empty when the merge did not
    // happen -- `cc`, `c++`, `gcc`, `g++`, `cl` -- and the target is then
    // discovered the ordinary way below.
    auto const identity = Cc::ProbeDriverIdentity(ProcessRunner(), cmd.compiler);
    auto const compilerBanner = identity.banner;
    // A driver that did not say who it is would be keyed by its file name, which every version
    // of it shares (#1698): a transient spawn failure under a heavy `-j` keyed g++ 13 and g++ 14
    // alike. Not cached rather than keyed on nothing.
    if (identity.evidence == Cc::IdentityEvidence::NameOnly)
        return Decline(record, "the compiler did not identify itself (its version probe failed); not caching");

    // `cc` and `c++` name a policy rather than a product, and on macOS that policy
    // resolves to Apple clang -- CMake's default C++ compiler there. Classified by
    // name they landed in the `gcc` row, which since this change is the row deciding
    // how a target is discovered and whether it can be stated. The banner settles it
    // and is already in hand, so the correction costs a string test rather than a
    // spawn. Only the target columns can move: the two rows are otherwise identical,
    // which `CmdLine_test` pins so that stays true.
    //
    // Corrected IN PLACE rather than threaded to the one call that discovers the
    // target, and the difference is a wrong object. `RemoteCompileArgs` re-derives
    // its own row from `cmd`, so a correction that stopped at the probe left a clang
    // invoked as `cc` with its versioned triple in the KEY and no `--target=` on the
    // dispatched line -- the worker generating for its own target, and the result
    // stored under the client's key. Everything below this line now reads one
    // flavour.
    cmd.flavor = Cc::ClassifyCompilerFromBanner(cmd.flavor, compilerBanner);
    auto const& driver = Cc::DriverOf(cmd.flavor);

    // A module interface unit's BMI is placed by clang's rules (#1796), on a line read as
    // clang's by the driver's NAME. A driver that is merely named clang does not get its
    // object cached beside a file placed by rules it may not follow: the banner says so too.
    if (!cmd.bmiPath.empty() && !Cc::IsClangBanner(compilerBanner))
        return Decline(record,
                       "the module interface unit's BMI is placed by clang's rules, and the compiler's banner is not "
                       "clang's; not caching");

    // The environment is compile input too (#1693, #1756), read once for the corrected flavour.
    // A variable that adds arguments or picks the programs that run is invisible to every check
    // made of the command line and is not inherited by a worker, so such a compile is not cached
    // rather than keyed; one that only moves include resolution goes into the manifest key.
    auto const compilerEnvironment =
        Cc::ReadCompilerEnvironment(cmd.flavor, [](std::string_view name) { return Pace::ReadEnvironmentVariable(name); });
    if (compilerEnvironment.changesTheCompile.has_value())
        return Decline(record,
                       std::format("{} is set and changes what the compiler is asked to do; not caching",
                                   *compilerEnvironment.changesTheCompile));

    // Asked HERE, above the cache lookup, because the answer is a cache key input and
    // a key is needed on a hit too. That is a second spawn per invocation on a clang
    // driver, beside the `--version` one already paid, and it is the price of the key
    // meaning what it says. Caching it under the fingerprint's stamp was considered
    // and rejected: that stamp covers the compiler binary and its include roots, none
    // of which move when the MSVC install beside `clang-cl` is upgraded, so a cached
    // triple goes stale in the one direction that yields a WRONG HIT rather than a
    // miss. Only a driver with no target at all (`cl`) is left unspawned; `gcc` pays
    // it too, because its target is keyed even though it can never be stated.
    // Reused rather than re-spawned when the identity probe already gathered it.
    // Sound because the row cannot have moved: `ClassifyCompilerFromBanner` only
    // ever promotes `Gcc` to `Clang`, so a driver classified clang by NAME -- the
    // only kind that takes the merged probe -- reads the same row before and after
    // the correction. `TargetTripleFromDriverOutput` takes the row rather than
    // assuming one, so the table stays the authority either way.
    auto const targetTriple = identity.driverOutput.empty()
                                  ? Cc::DiscoverTargetTriple(ProcessRunner(), cmd.compiler, driver)
                                  : Cc::TargetTripleFromDriverOutput(driver, identity.driverOutput);

    // Said out loud, because the failing-open story has a hole and this is the only
    // place it is visible. An empty answer on ONE end is a miss -- the two sides key
    // differently and simply stop sharing. An empty answer on BOTH ends is the
    // ORIGINAL defect, silently: both fall back to the banner alone and two code
    // generators share a key again. Nothing downstream can tell the two cases apart,
    // so a driver that has a way to name its target and did not is worth a line.
    if (targetTriple.empty() && driver.targetDiscovery != Cc::TargetDiscovery::None)
        Note(record.verbose, "the compiler did not report a target; keying on its banner alone");

    // The banner and the target, joined once. Everything that decides which OBJECT
    // may be served keys on this; the fingerprint, which decides which WORKER may
    // serve, keeps the banner alone. See CacheCompilerId.
    auto const toolchainStamp = Cc::CacheCompilerId(compilerBanner, targetTriple);

    // Which checkout this compile ran in, for the root binding: both roots and the working
    // directory, absolute and resolved -- and the directory as `$PWD` spells it too, which
    // is what a compiler absolutizing against it writes and `getcwd(3)` never answers.
    // Built once, so the scan at the STORE and the bound key at every FETCH cannot
    // disagree about it (see RootBinding.hpp).
    auto const checkout = Cc::BindCheckout(reconciler, processDirectory, Cc::CompilerWorkingDirectory(processDirectory));

    // Where this compile looks for headers, for the shadow census a manifest records and a hit
    // re-takes (#1754): the command line's include directories and the include-search environment.
    auto const directoryListing = Cc::MakeDiskDirectoryListing();
    auto const searchDirectories = Cc::HeaderSearchDirectories(argv.subspan(1),
                                                               driver.family,
                                                               workingDirectory.string(),
                                                               layout,
                                                               compilerEnvironment.includeSearch,
                                                               *directoryListing);

    if (cfg.direct && !SourceReferencesVolatileMacro(cmd.source))
        if (auto served = TryDirectMode(record,
                                        cfg,
                                        cmd,
                                        argv,
                                        layout,
                                        workingDirectory,
                                        relativizedArgs,
                                        toolchainStamp,
                                        reconciler,
                                        checkout,
                                        compilerEnvironment.includeSearch,
                                        searchDirectories,
                                        *directoryListing))
            return served;

    // T0 (#1650). The key, the object and the manifest are each taken from the filesystem at a
    // different moment, and a save between them filed one content's object or manifest under
    // another content's key -- served as a HIT, exit 0, to every checkout and machine whose
    // files match the saved version. The witness fences T0 and identifies the TU here -- the
    // header set is unknown until the key's preprocess has run -- then snapshots every input
    // after that preprocess (T1') and re-identifies them after the compile (T2), and
    // `Cc::StabilityTable` decides what of this invocation is still sound. Hashing only when a
    // manifest may be recorded: with direct mode off the STORE is guarded by identity alone.
    //
    // The TU is resolved exactly as `BuildManifest` resolves `RecordManifest`'s `resolvedSource`,
    // so the witness's entry for it is the one `KeyedHash` is asked about.
    auto const inputFiles = Cc::MakeDiskInputFiles();
    auto const workingDirectoryText = workingDirectory.string();
    auto witness = Cc::InputWitness::Begin(
        Cc::ResolveAgainst(reconciler.Source(cmd.source), workingDirectoryText, layout), *inputFiles, WitnessHashing(cfg));
    Cc::WitnessedManifestContent const keyedContent { witness, *inputFiles };

    // Planned whenever there is a queue to ask, not only when a scheduler is named: the queue at the
    // cache's own node places compiles on workers too (Ruling 12). Only today's LEASE path, which a
    // launcher falls back to when no queue answers, still needs `PACE_SCHEDULER`.
    bool const dispatchConfigured = Cc::GateDistribution(cfg.distribute, EndpointsOf(cfg)).planDispatch;

    CachedCompile run { .record = record,
                        .cfg = cfg,
                        .cmd = cmd,
                        .argv = argv,
                        .reconciler = reconciler,
                        .layout = layout,
                        .relativizedArgs = relativizedArgs,
                        .compilerBanner = compilerBanner,
                        .targetTriple = targetTriple,
                        .toolchainStamp = toolchainStamp,
                        .workingDirectory = workingDirectory,
                        .workingDirectoryText = workingDirectoryText,
                        .checkout = checkout,
                        .inputFiles = inputFiles.get(),
                        .witness = witness,
                        .keyedContent = keyedContent,
                        .includeSearch = compilerEnvironment.includeSearch,
                        .searchDirectories = searchDirectories,
                        .listing = *directoryListing,
                        .dispatchConfigured = dispatchConfigured };
    if (auto const keyed = run.ComputeKey(); keyed.decided)
        return keyed.result;

    run.cacheStarted = std::chrono::steady_clock::now();
    if (auto const first = run.Fetch(); first.decided)
        return first.result;
    run.TraceMiss();
    return run.AdmitAndCompile();
}

} // namespace

/// Delete the statistics log, reporting the outcome. @return Process exit code.
[[nodiscard]] int ClearStats()
{
    auto const path = Cc::LogPath();
    if (Cc::ResetLog())
    {
        std::cout << "pace-cc: statistics cleared" << (path.empty() ? "" : " (") << path << (path.empty() ? "" : ")")
                  << '\n';
        return 0;
    }
    std::cerr << "pace-cc: could not clear statistics log";
    if (!path.empty())
        std::cerr << " (" << path << ')';
    std::cerr << '\n';
    return 1;
}

/// Print the statistics report (`--show-stats`) and return the process exit code.
/// @param groupFilter Restrict the report to this prefetch group; empty reports all.
[[nodiscard]] int RunStatsReport(std::string_view groupFilter)
{
    // The color decision is made here, not inside Stats.cpp, so that module
    // stays free of ambient probes -- the same split --help already uses.
    std::cout << Cc::FormatReport(groupFilter,
                                  Pace::StdoutSupportsColor() ? Pace::UsageColor::Colored : Pace::UsageColor::Plain);
    return 0;
}

/// Default location for `--html-stats`'s dashboard when `--out` names none:
/// alongside the statistics log itself, so both live under the same per-user
/// state directory rather than the current working directory (which for a
/// launcher invoked from inside a build could be anywhere).
/// @return The default report path, or empty when there is no state directory.
[[nodiscard]] std::string DefaultHtmlReportPath()
{
    auto const logPath = Cc::LogPath();
    if (logPath.empty())
        return {};
    return (std::filesystem::path { logPath }.parent_path() / "report.html").string();
}

/// Render the HTML dashboard (`--html-stats`) and write it to disk.
/// @param groupFilter Restrict the report to this prefetch group; empty reports all.
/// @param outputPath Where to write it; empty means DefaultHtmlReportPath().
/// @return Process exit code.
[[nodiscard]] int RunHtmlStatsReport(std::string_view groupFilter, std::string_view outputPath)
{
    auto const report = Cc::FormatHtmlReport(groupFilter);

    // The empty-log/empty-prefetch group case returns the same short plain-text
    // message FormatReport does (see FormatHtmlReport's doc comment) --
    // printed rather than written to a file, matching --show-stats's own
    // behaviour for the same condition.
    if (!report.starts_with("<!doctype html>"))
    {
        std::cout << report;
        return 0;
    }

    std::string const destination { !outputPath.empty() ? std::string { outputPath } : DefaultHtmlReportPath() };
    if (destination.empty())
    {
        std::cerr << "pace-cc: no state directory available to write the dashboard to; pass --out.\n";
        return 1;
    }

    std::error_code ec;
    if (auto const parent = std::filesystem::path { destination }.parent_path(); !parent.empty())
        std::filesystem::create_directories(parent, ec);

    // The launcher's one writer: a dashboard killed mid-write leaves the previous one, never a
    // truncated page, and a failure says at which step.
    auto const files = Cc::MakeDiskFiles();
    if (auto const written =
            Cc::WriteFileAtomically(destination, std::as_bytes(std::span { report }), Cc::CurrentProcessId(), *files);
        !written.has_value())
    {
        std::cerr << "pace-cc: could not write dashboard to '" << destination << "' ("
                  << Cc::AtomicWriteStepName(written.error()) << ").\n";
        return 1;
    }

    std::cout << "pace-cc: dashboard written to " << destination << '\n';
    return 0;
}

/// Report a bad command line, then the usage text, on stderr.
/// @param diagnostic What was wrong with the arguments.
/// @return Process exit code.
[[nodiscard]] int ReportUsageError(std::string_view diagnostic)
{
    // Deliberately plain: StdoutSupportsColor() probes stdout, and help on
    // stderr is usually captured by a build system, so colorizing it from
    // stdout's state would write escapes into a log file.
    std::cerr << "pace-cc: " << diagnostic << "\n\n" << Cc::HelpText();
    return 2;
}

int main(int argc, char** argv)
{
    // FIRST, before anything is parsed or spawned: a compile this launcher runs itself is started through its own
    // binary under the shim's name, which raises its OOM score and `exec`s the compiler (#1770).
    if (Cc::ProcSelfOomScoreWriter oomScore;
        auto const failed = Cc::RunOomVictimExecIfInvoked(
            std::span<char const* const> { const_cast<char const* const*>(argv), static_cast<std::size_t>(argc) }, oomScore))
        return *failed;

    /// The one instance, owned by the one function that reports it. Every helper
    /// that contributes to it now takes it as a parameter, so what a function does
    /// to the eventual statistics line is visible in its signature -- and the
    /// const-ness says WHICH: a `const&` reads the verbosity gate, a mutable `&`
    /// records an outcome (#60).
    InvocationRecord record;

    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    // argv[0] is pace-cc itself; drop it
    for (auto const* argument: std::span<char* const> { argv, static_cast<std::size_t>(argc) }.subspan(1))
        args.emplace_back(argument);

    // Dispatch is driven by the flag table in LauncherCli.cpp, which also renders
    // the help text, so an accepted flag is necessarily a documented one.
    auto const command = Cc::ParseTopLevel(std::span<std::string const> { args });
    switch (command.action)
    {
        // No arguments is a usage error (exit 2); an explicit --help is a
        // successful query and prints to stdout so it can be paged or redirected.
        case Cc::Action::NoArguments:
            std::cerr << Cc::HelpText();
            return 2;
        case Cc::Action::UsageError:
            return ReportUsageError(command.diagnostic);
        case Cc::Action::Help:
            // The color decision is made here rather than inside LauncherCli so
            // the module stays free of ambient probes. On Windows the call also
            // enables virtual-terminal processing as a side effect, so it has to
            // happen before anything is written.
            std::cout << Cc::HelpText(Pace::StdoutSupportsColor() ? Pace::UsageColor::Colored : Pace::UsageColor::Plain);
            return 0;
        case Cc::Action::Version:
            std::cout << "pace-cc " << PACE_CC_VERSION << '\n';
            return 0;
        case Cc::Action::ShowStats:
            return RunStatsReport(command.groupFilter);
        case Cc::Action::HtmlStats:
            return RunHtmlStatsReport(command.groupFilter, command.outputPath);
        case Cc::Action::ZeroStats:
            return ClearStats();
        case Cc::Action::PrintFingerprint:
            return PrintToolchainFingerprint(command.compiler);
        // Stats sub-options, never returned as a top-level action. Handled
        // explicitly so the switch stays exhaustive without silently treating
        // "--prefetch-group"/"--out" as a compiler to spawn.
        case Cc::Action::PrefetchGroup:
            return ReportUsageError("--prefetch-group is only valid after --show-stats or --html-stats");
        case Cc::Action::OutputPath:
            return ReportUsageError("--out is only valid after --html-stats");
        case Cc::Action::Compile:
            break;
    }

    // Parsed BEFORE the configuration, which is the reverse of how this read until
    // #878, because one setting now depends on the command line: the `/showIncludes`
    // marker is resolved by asking the compiler when nobody named one, and `cmd` is
    // what says whether there is a compiler worth asking. Nothing between here and
    // `LoadConfig` may report anything -- `record.verbose` is not settled yet -- which
    // is why the `!parsedOk` block moved down with it rather than staying put.
    // A response file is command line (#1756): everything below -- the key, the second-artefact
    // refusal, what a worker may be sent -- reads the EXPANDED arguments, never a file's name. A
    // file that cannot be expanded is refused rather than guessed at: the compile then runs exactly
    // as the build wrote it, uncached. The pass-through below always runs the ORIGINAL `args`.
    auto expansion = Cc::ExpandResponseFiles(
        args,
        Cc::DriverOf(Cc::ClassifyCompiler(args.empty() ? std::string_view {} : std::string_view { args.front() })).family,
        [](std::string_view path) -> std::optional<std::string> {
            auto const native = Pace::PathFromNarrowText(path);
            if (!native.has_value())
                return std::nullopt;
            auto bytes = Cc::ReadFileBytes(*native);
            if (!bytes.has_value())
                return std::nullopt;
            return std::string { reinterpret_cast<char const*>(bytes->data()), bytes->size() };
        });
    std::optional<Cc::ResponseFileFailure> const responseFileRefusal =
        expansion.has_value() ? std::nullopt : std::optional { expansion.error() };
    std::vector<std::string> const compileArgs = expansion.has_value() ? *std::move(expansion) : args;

    auto const cmd = Cc::ParseCommand(std::span<std::string const> { compileArgs }, Cc::HostSlashArguments);

    // Read ONCE and handed to both questions, because they are two questions about one
    // value: `WantsMarkerProbe` decides whether to pay for a probe, `LoadConfig` decides
    // what the marker ends up being. Two independent reads would be two places for the
    // meaning of `auto` to drift apart.
    //
    // The probe object is a string and a flavor; what costs anything is CALLING it, so
    // the decision is which pointer `LoadConfig` gets rather than whether to construct one.
    auto const namedMarker = EnvOr(Cc::EnvName::MsvcDepsPrefix, "");
    CompilerMarkerProbe markerProbe { cmd.compiler, cmd.flavor };
    Config const cfg = LoadConfig(namedMarker, WantsMarkerProbe(cmd, namedMarker) ? &markerProbe : nullptr);
    record.verbose = cfg.verbose;
    // Seeded before anything can dispatch, so the axis always says something true.
    // `NotConfigured` is an ABSENCE, not a failure: a launcher with no scheduler
    // reported as a failed dispatch would read as a 100% dispatch failure rate
    // forever -- which is precisely what `NoUpstream`'s honest `false` did to the
    // node's upstream-store figure. Every path that gets as far as asking overwrites
    // this; every path that does not leaves "a fleet was configured and this compile
    // never reached it", which is a different fact again.
    record.dispatch = DispatchConfigured(cfg) ? Cc::DispatchOutcome::NotAttempted : Cc::DispatchOutcome::NotConfigured;
    // The operator's choice, recorded as one: `NotConfigured` is a fleet nobody set up (#1745).
    if (cfg.distribute == Cc::DistributeSetting::Off)
        record.dispatch = Cc::DispatchOutcome::SwitchedOff;
    else if (cfg.distribute == Cc::DistributeSetting::Unrecognised)
        Note(record.verbose, std::format("{} is not off, 0, false or no; distribution stays on", Cc::EnvName::Distribute));

    if (!cmd.ParsedOk())
    {
        // Not a cacheable compile (a link or preprocess-only step). Recording it
        // would dilute the hit rate with lines that were never candidates.
        //
        // But it is SAID, whichever reason it is (#1785): a compile that lost its source
        // to an option spelling passed through here in silence, which read from outside
        // exactly like a cache that never hits. `ParseCommand` records the first reason
        // that held, from the same list that decided `parsedOk`.
        Note(record.verbose, Cc::DescribeNotCacheable(cmd));
        // A compile the cache will not hold is still a compile this host runs, so it queues like one.
        return RunPassthrough(record, cfg, cmd, std::span<std::string const> { args });
    }

    auto const started = std::chrono::steady_clock::now();
    if (responseFileRefusal.has_value())
        Note(record.verbose, Cc::DescribeResponseFileFailure(*responseFileRefusal));
    auto const handled = responseFileRefusal.has_value()
                             ? Decline(record, "a response file could not be expanded; not caching")
                             : RunCached(record, cfg, cmd, std::span<std::string const> { compileArgs });
    // A compile the cache declined is a compile this host runs all the same, so it queues like one too.
    int const code =
        handled.has_value() ? *handled : RunPassthrough(record, cfg, cmd, std::span<std::string const> { args });

    if (cfg.stats)
    {
        auto const elapsed = std::chrono::steady_clock::now() - started;
        Cc::AppendRecord({
            .outcome = record.outcome,
            .dispatch = record.dispatch,
            .prefetchGroup = cfg.prefetchGroup,
            .source = cmd.source,
            .valueBytes = record.valueBytes,
            .elapsedMs = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()),
            .detail = record.outcomeDetail,
            .dispatchDetail = record.dispatchDetail,
            .dispatchSpecifics = record.dispatchSpecifics,
            .preprocessMs = record.preprocessMs,
            .cacheMs = record.cacheMs,
            .directMs = record.directMs,
            .directHit = record.directHit,
            // Both were missing from every line this launcher wrote: the timestamp column read 0,
            // so the per-day chart plotted nothing, and a compile that failed read exactly like a
            // cache that failed -- which is how a night of `cl.exe` killed from outside was taken
            // for a cache breaking the build.
            .timestampUnixSeconds = Cc::RecordTimestamp(core::platform::defaultSystemWallClock()),
            .exitCode = code,
            .queuedMs = record.queuedMs,
            .peakMemoryBytes = record.peakMemoryBytes,
            .localDefense = record.localDefense,
        });
    }
    return code;
}
