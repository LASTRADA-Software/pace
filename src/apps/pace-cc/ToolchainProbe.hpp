// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "CmdLine.hpp"
#include "IParallelFor.hpp"
#include "IProcessRunner.hpp"
#include "ToolchainFingerprint.hpp"
#include "ToolchainHost.hpp"

#include <Pace/CompileCache/VersionName.hpp>
#include <Pace/Core/EnumTable.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Pace::Cc
{

/// Discovering a toolchain's include tree, and digesting it into a fingerprint.
///
/// Split the way `PathCanon` and `CompileValue` already are: the parsing is pure
/// and unit-tested against captured driver output, and the filesystem walk is a
/// separate function that the pure half never calls. That matters more here than
/// usual, because the inputs this has to get right — an Xcode SDK layout, a
/// Windows developer prompt's `INCLUDE`, a GCC install with a version-suffixed
/// directory — cannot all exist on whatever machine runs the tests.

/// Extract the system include search paths a GNU driver prints under `-v`.
///
/// The driver frames the list between two literal markers and indents each entry
/// by one space. Everything outside those markers is other verbose noise — the
/// target triple, the configure line, the assembler invocation — and must not be
/// read as a path.
///
/// A `(framework directory)` suffix is stripped and the path kept: on macOS the
/// SDK's framework directories are genuine search paths, and dropping them would
/// silently narrow the fingerprint on the one platform where they carry the
/// system headers for Objective-C++ translation units.
///
/// @param verboseOutput The driver's stderr (the list is not printed on stdout).
/// @return The search paths in the order the driver listed them, which is
///         significant to the compiler and preserved here even though the digest
///         sorts — this function answers "what does it search", not "what is the
///         fingerprint".
[[nodiscard]] std::vector<std::string> ParseGnuIncludeSearchPaths(std::string_view verboseOutput);

/// Split an MSVC `INCLUDE` environment variable into search paths.
///
/// Semicolon-separated, which is the separator the variable uses on Windows
/// regardless of what the host running this parser thinks a path list looks like.
/// Empty entries are dropped: a trailing or doubled separator is ordinary in a
/// value built up by several `vcvars` invocations, and an empty path is not a
/// directory anyone can walk.
///
/// @param value The raw variable value.
/// @return The search paths, in order.
[[nodiscard]] std::vector<std::string> ParseIncludeEnvironment(std::string_view value);

/// The files found under a toolchain's include roots, and whether that is all of them.
///
/// The second field draws the same line `IncludeSearchRoots::answered` draws one
/// layer up, for the same reason and against a worse failure. A root that is not
/// THERE is ordinary -- a driver lists search paths it would use if they existed --
/// and so is an entry that is not a regular file. A root that is there and could not
/// be read, or a walk that stopped partway, is neither: the digest then covers less
/// of the toolchain than the toolchain has, and says so to nobody.
///
/// Worse than the unrun probe of `IncludeSearchRoots::answered`, because a short walk
/// moves no stamp. `ComputeToolchainStamp` folds each root's path and mtime, not its
/// contents, so an I/O failure inside a root leaves the stamp identical -- the wrong
/// fingerprint is written under a stamp that still validates, and every later run
/// hits it without walking anything. There is no self-correcting run to wait for.
struct ToolchainFileScan
{
    /// One entry per readable file, unsorted (the digest sorts).
    std::vector<ToolchainFile> files;

    /// False when content was omitted for a reason other than not being there.
    ///
    /// The signals that clear it are a root that could not be opened or stat'd, a walk
    /// that ended early, a file with no relative spelling, and a regular file whose
    /// bytes could not be read -- the last being what an antivirus holding a header
    /// looks like. What they share is that they are accidents of one moment on one
    /// machine, so two ends running this same code disagree.
    ///
    /// Two omissions deliberately do NOT clear it, and both would refuse healthy
    /// toolchains. A failed `is_regular_file` is one: that query fails on a dangling
    /// symlink, which a real toolchain tree contains. A root whose bytes this process
    /// cannot decode into a path is the other, and it is the subtler of the two --
    /// whether those bytes decode is a property of the bytes and of the narrow
    /// encoding every executable here pins to UTF-8, so a launcher and a worker reach
    /// the same answer and digest the same narrower tree, which still matches.
    bool complete { true };
};

/// Walk include search roots and digest every file under them.
///
/// **This is the I/O half** — it opens files, and it is deliberately not
/// something the pure digest calls.
///
/// Each file is recorded by its path RELATIVE to the root it was found under,
/// which is what lets two machines running the same toolchain at different
/// install prefixes agree. A root that does not exist is skipped rather than
/// failing: a driver lists search paths it would use if they existed, and a
/// missing one is normal (`/usr/local/include` on a machine that has none).
///
/// **Cost is the reason the caller must cache this, and the reason it is
/// parallel.** A figure here once read "about 2 s warm", which was measured
/// honestly and then cited elsewhere without the word `warm` — and the design
/// downstream was reasoned from the citation. Warm is not the condition that
/// matters: a first touch on a fresh machine reads every byte, and that is when
/// this runs.
///
/// | toolchain | files | bytes | per file |
/// |---|---|---|---|
/// | Xcode, warm | 14,600 | 288 MB | ~0.14 ms |
/// | MSVC 14.4x + SDK 10.0.26100, warm | 4,771 | 345 MB | 0.21 ms |
/// | the same, cold, with anti-malware active | 4,771 | 345 MB | **5.00 ms** |
/// | gcc 14 on Linux, cold | 12,192 | 145 MB | 0.26 ms |
///
/// So one Windows toolchain is ~24 s of walking on a fast local box and was
/// measured exceeding **300 s** on a CI runner, against ~3 s for the same
/// operation on Linux. The cost is per-file OPEN latency rather than bytes, which
/// is why the hashing is spread across `IParallelFor` — overlapping the waiting is
/// the entire win, and it is a Windows defect with a portable mechanism rather
/// than a throughput improvement.
///
/// The MSVC rows are measurements of the WALK and stand as such; since #1656 no
/// fingerprint walks those trees (`FingerprintTree`), so `cl` pays none of it.
///
/// Enumeration stays serial. Only the content hashing is parallel, and the digest
/// sorts, so the fingerprint does not depend on the order slices finish in.
///
/// @param roots Include search paths, as a driver reported them.
/// @param parallel Runs the hashing slices; a `SerialParallelFor` is legal and
///        yields an identical result.
/// @return The files, and whether every root was walked to the end AND every
///         file's bytes arrived AND every slice finished.
[[nodiscard]] ToolchainFileScan ProbeToolchainFiles(std::span<std::string const> roots, IParallelFor& parallel);

/// How this compiler is invoked to learn what it is.
///
/// `argv[0]` plus its driver's `DriverSpec::versionFlags`, which for MSVC is
/// nothing at all -- `cl` has no version option and prints its banner regardless.
///
/// Exposed because TWO questions are asked with this one command and they must be
/// asked identically: what the compiler calls itself (`CompilerBanner`), and
/// whether it can be spawned at all (`NodeToolchains`' `CanSpawn`, which reads only
/// the "could not spawn" answer). Built here once, so the day a driver's row moves
/// it moves for both -- a second spelling would make a node judge spawnability from
/// an invocation it then never uses.
///
/// @param compiler argv[0] as invoked.
/// @return The full argv for the probe.
[[nodiscard]] std::vector<std::string> VersionProbeCommand(std::string const& compiler);

/// The compiler's own version banner: the first line it prints when asked the way
/// `DriverSpec::versionFlags` says to ask it.
///
/// Shared rather than private to the launcher because the compile node needs the
/// identical string. The node derives its own fingerprint from the compiler it
/// was configured with, and a fingerprint is a digest OF this banner among other
/// things -- so two spellings of "what does this compiler call itself" would put
/// a worker and its clients permanently out of agreement, with no error anywhere,
/// just a scheduler that never finds a match.
///
/// It is also the cache key's compiler identity -- `main.cpp`'s `toolchainStamp`,
/// which reaches `ComputeKey`, `ComputeManifestKey` and `ValidateManifest` -- and
/// that is the harsher of the two contracts. A banner that fails to tell two
/// compilers apart is not a fleet that matches nothing; it is one compiler's
/// object replayed for another compiler's compile, under a zero exit code. Which
/// is why every driver's probe is one it answers with a zero exit rather than one
/// spelling assumed to work everywhere (issue #195).
///
/// Falls back to `NormalizedCompilerName` (in `CmdLine.hpp`) when the compiler
/// cannot be run or says nothing. A weak identity beats an empty one: an empty
/// banner would make every unrunnable compiler look like every other. Where that
/// fallback is ALSO the whole identity, `IdentityDefect::NoEvidence` says so.
///
/// @param runner Process-spawning seam.
/// @param compiler The compiler to ask.
/// @return The banner line, or the basename.
[[nodiscard]] std::string CompilerBanner(IProcessRunner& runner, std::string const& compiler);

/// What one identity probe learned, so a caller need not spawn the driver twice.
///
/// The banner and the target triple are two questions with ONE answer on a clang
/// driver: `-###` prints the version line first and the `-cc1` line below it. Asking
/// `--version` and then `-###` is a second spawn per translation unit -- and the
/// launcher is one process per unit, so that is a second spawn per unit of the whole
/// build (#1237).
///
/// `driverOutput` is empty exactly when the merged probe was NOT taken, which is the
/// signal a caller needs: it must then discover the target the ordinary way. It is
/// not a `bool` beside the string, because two fields that can disagree are two
/// states nothing could describe.
/// Whether a driver identified itself, or was named by its file name because it did not.
/// Private to the launcher, never transmitted or persisted.
enum class IdentityEvidence : std::uint8_t
{
    Answered, ///< The driver printed a banner.
    NameOnly, ///< The probe failed or printed nothing; `banner` is the normalized basename.
};

struct DriverIdentityProbe
{
    std::string banner;       ///< The identity line, or the basename fallback.
    std::string driverOutput; ///< The `-###` output the banner came from; empty otherwise.
    /// Which of the two `banner` is. A name keys every version of that compiler alike, so a
    /// cache must not key on it (#1698); a fingerprint already treats it as no evidence.
    IdentityEvidence evidence { IdentityEvidence::NameOnly };
};

/// Ask a driver who it is, in as few spawns as that driver allows.
///
/// `CompilerBanner` is this function's `banner` and nothing else, so both ends of the
/// fleet move together: the compile node folds that same string into its fingerprint,
/// and two spellings would put every worker permanently out of agreement with every
/// client -- silently, as a scheduler that simply never matches.
///
/// ## Why the saving is worth a branch at all
///
/// The launcher is ONE PROCESS PER TRANSLATION UNIT, so a second spawn here is a
/// second spawn per unit of the whole build rather than a one-off. Measured rather
/// than assumed: a 5-unit project built through a real `pace-cc` produced 5
/// records in its `invocations.log`, with a positive control on the launcher being
/// wired (5 `LAUNCHER =` bindings in `build.ninja`; zero would have voided the run).
/// That is also why memoizing the triple buys nothing -- a within-process memo has
/// nothing to hit -- and a cross-process one is unsound, `clang-cl` taking
/// `-fms-compatibility-version` from an MSVC install that can be upgraded beside a
/// byte-identical driver. This is not a cache: nothing is remembered.
///
/// ## What it actually buys, measured end to end on both platforms
///
/// Measured 2026-09-11 by running a launcher built BEFORE this change and one built
/// after against the same translation unit and the same daemon, interleaved A/B so a
/// drift in machine load cannot be attributed to the change, `time.monotonic`, min
/// and median of 20 pairs (15 for clang-cl). Pinned rather than pointed at: these
/// are two machines at one instant.
///
///   platform / driver              before      after      saved
///   ---------------------------- --------- ---------- ----------
///   Windows 11 NTFS, clang++       34.2 ms    22.4 ms    11.8 ms   (34%)
///   Windows 11 NTFS, clang-cl      51.8 ms    40.1 ms    11.8 ms   (23%)
///   WSL2 on DrvFs, clang++ [SLOW] 133.3 ms   112.5 ms    20.8 ms   (16%)
///
/// **The third row is a SLOW PATH and must not be differenced against the first
/// two.** It is a Linux VM reaching a Windows filesystem over DrvFs, where every
/// per-file operation costs an order of magnitude more than native
/// (`.agent/rules/`'s DrvFs measurements say 11x-104x), so its absolute numbers
/// describe that arrangement and nothing else. Read each row against ITSELF: the
/// saving is one driver spawn on every row, and the rows differ in what a spawn
/// costs there. Subtracting 22.4 from 112.5 measures the filesystem.
///
/// The mechanism is confirmed by COUNT rather than inferred from the clock: a
/// logging wrapper standing in for the driver recorded **4 compiler spawns before
/// and 3 after** -- `--version`, the target probe, the preprocess and the compile,
/// with the first of those gone.
///
/// Against ~679 compile edges in this repository's own tree, that DERIVES (not
/// measures) roughly 8 s per Windows build and 14 s per Linux one.
///
/// **#1237 inferred about 20 s per Windows build, and that figure is too high.** It
/// came from #188's ~40 ms, which is the cost of the target probe rather than of the
/// `--version` spawn this removes; the removed spawn measures 8.7 ms in isolation
/// here and ~12 ms inside the launcher. The prize is real and it is about half what
/// the ticket projected.
///
/// One arrangement note, because it cost a wrong answer first: with
/// `PACE_ADDR`/`SOURCE_DIR`/`BINARY_DIR` unset the launcher declines before it
/// probes anything, so both binaries run one spawn and the measured saving is
/// exactly zero. A timing run that does not set them is measuring a path on which
/// this code never executes.
///
/// ## Why keying on the STEM is sound rather than merely convenient
///
/// `ClassifyCompilerFromBanner` moves a flavour in ONE direction only -- `Gcc` to
/// `Clang`, on positive evidence. So a driver whose NAME already says clang cannot be
/// reclassified, and the row read here, before the banner is known, is the row the
/// caller reads after the correction. A triple parsed from the wrong row is a wrong
/// cache key, and that one-directional property is what rules it out.
///
/// It is also what GENERATES the `cc`/`c++` carve-out, rather than that being a
/// separate rule to remember: those two name a policy rather than a product -- on
/// macOS, Apple clang -- so they classify as `Gcc` here and keep both spawns. `gcc`
/// and `g++` keep them too, their `-###` leading with `Using built-in specs.` rather
/// than a banner (measured, g++ 14.2.0). `cl` has neither flag and is untouched.
///
/// ## The identity is CHECKED, which is why no fingerprint bump rides with this
///
/// Measured 2026-09-11 byte-identical to `--version`'s first line on seven drivers
/// over two hosts and three clang builds -- clang, clang++ and clang-cl from VS 18's
/// LLVM 22.1.3; clang and clang++ from Ubuntu's 20.1.2; clang-22 and clang++-22 from
/// Ubuntu's 22.1.8 -- with `-###` exiting 0 on all seven, which is load-bearing
/// because the fallback below requires a zero exit and an empty banner IS an
/// identity. GCC discriminates the measurement rather than passing it: g++ 14.2.0's
/// `-###` leads with `Using built-in specs.`, so a comparison that could not tell the
/// two apart would have been visible.
///
/// Asserted ACROSS THE CHANGE as well, which is the question the comparison above
/// does not answer: the launcher's own `--print-toolchain-fingerprint`, run from a
/// binary built before this change and one built after, over 11 drivers on one host
/// (2026-09-11, Release, `USE_COMPILER_CACHE=OFF`, both binaries from the same
/// tree). **11 identical, 0 differing** -- 8 clang-family and, as the arm that must
/// not move because it takes no merged path at all, gcc, g++ and gcc-13.
///
/// Three controls, because that table is worthless if the measurement cannot see a
/// difference:
///
///   * DETERMINISM -- the before binary against itself, twice per driver: stable.
///   * DISCRIMINATION -- the 11 rows carry 5 distinct fingerprints, so the
///     comparison is not reporting one constant.
///   * SENSITIVITY TO THE BANNER, which is the one that matters. A stand-in that is
///     `clang-22` in every respect except that it doctors the first line of
///     `--version`, passing `-###` through: the BEFORE binary moves from
///     `347f188d...` to `368004917...`, so the banner really is folded into the
///     fingerprint; the AFTER binary reads `-###` and answers `347f188d...`, the
///     real one. That third reading is also the failure mode drawn in miniature --
///     when the two spellings disagree, the fingerprint moves.
///
/// Eleven drivers on one host is not a fleet, so the property is not left as an
/// assumption. `scripts/check-banner-probe-identity.sh` asks it of every merged-path
/// driver on whatever machine runs the suite, skipping-and-naming where there is
/// none. **That check is what stands in for the bump.** Bumping unconditionally
/// would discard every stored object to record a change that -- if the lines really
/// are identical -- did not happen; the check costs a few spawns and turns the
/// remaining doubt into a red build on the first platform that breaks it. A driver
/// found disagreeing is the finding that reopens the bump question, and it goes to
/// whoever owns the fleet rather than being absorbed by adjusting the check.
///
/// @param runner Process-spawning seam.
/// @param compiler The compiler to ask.
/// @return The banner, and the driver output it came from when the two were merged.
[[nodiscard]] DriverIdentityProbe ProbeDriverIdentity(IProcessRunner& runner, std::string const& compiler);

/// A short, readable name for a compiler: what it is, and which version.
///
/// The fingerprint is the right IDENTITY and the wrong label. It stopped being
/// something a person can derive -- `NodeToolchains`' own comment records that it used
/// to be the `--version` line an operator could read -- so `/fleet` showed two opaque
/// hashes for the two MSVC toolsets an ordinary Visual Studio update leaves on a
/// machine, with no way to tell which was which (#194).
///
/// Derived ONCE, here, rather than formatted per surface. A renderer that shortened a
/// banner would be a second place the value is decided, and this string travels to a
/// leader that renders it in two formats -- so the page and the JSON would then be two
/// spellings of one fact.
///
/// **Display only, and never an identity.** Nothing matches on it, keys on it, or
/// compares it: the fingerprint decides a match, and both are shown side by side
/// because they answer different questions. `ToolchainDiscovery`'s warning is the
/// reason -- a worker that derived its identity differently from its clients would
/// register successfully, heartbeat happily, and never be matched, with nothing
/// anywhere reporting why.
///
/// The version is the banner's first token that is only digits and dots, found with
/// the same `LooksLikeVersion` predicate that decides which SDK subdirectory is a kit
/// version and which `gcc-` suffix is a version -- a third question that must answer
/// alike, rather than a fourth set of rules. That is what makes this need no
/// per-driver table: `Microsoft (R) C/C++ Optimizing Compiler Version 19.44.35207 for
/// x64` yields `19.44.35207`, and `g++ (Ubuntu 14.2.0-4ubuntu2) 14.2.0` yields
/// `14.2.0`, because the Ubuntu revision carries letters and is passed over.
///
/// @param compiler The compiler as invoked; names the tool half.
/// @param banner What `CompilerBanner` returned for it.
/// @return e.g. `cl 19.44.35207`, or just the tool when the banner states no version.
///         Empty only when the compiler is.
[[nodiscard]] std::string ToolchainLabel(std::string_view compiler, std::string_view banner);

/// Which compiler family a toolchain belongs to, for the upgrade report: versions are compared within a family and
/// never across one.
///
/// **From the banner, not the name** -- the rule `cc` and `c++` taught (`ClassifyCompilerFromBanner`): the name
/// says what was invoked, the banner says what answered. `/usr/bin/gcc` on macOS is Apple clang and is
/// `apple-clang` here; a `cc` that is GNU is `gcc`. Apple clang is distinct from LLVM `clang`, whose version
/// numbers mean something else, and a `++` driver (`CompilesEverythingAsCxx`) is the `++` family of its flavour.
///
/// Display and advice only, like `ToolchainLabel`: the fingerprint decides every match.
/// @param compiler The compiler as invoked.
/// @param banner What `CompilerBanner` returned for it.
/// @return e.g. `gcc`, `g++`, `clang++`, `apple-clang`, `cl`, `clang-cl`; empty when the banner is the
///         unrun-driver fallback or the driver is one no row knows (a cross driver such as `aarch64-none-elf-gcc`
///         classifies as no flavour, and joins no family rather than a native one).
[[nodiscard]] std::string ToolchainFamily(std::string_view compiler, std::string_view banner);

/// Whether a name is made only of digits and dots, with at least one digit: the ONE predicate, shared header-only
/// with the scheduler (`CompileCache::LooksLikeVersion`, `<Pace/CompileCache/VersionName.hpp>`), so the launcher and
/// the upgrade report cannot disagree about what counts as a version.
using CompileCache::LooksLikeVersion;

/// The VC half of an MSVC toolchain's include roots, from its own install layout.
///
/// Derived from the COMPILER'S PATH rather than from anything ambient, which is
/// what lets a service -- with no `INCLUDE` and no developer prompt -- reach the
/// same answer a build system does. A bare name is resolved on the search path
/// first, so `cl` and `C:\...\cl.exe` land on one set of roots.
///
/// The toolset root is found by walking up from the compiler until an ancestor's
/// PARENT is named `MSVC`, which is the `VC\Tools\MSVC\<version>` layout every
/// Visual Studio since 2017 uses. Counting a fixed number of levels would break on
/// a cross-targeting `bin\Hostx64\arm64` the moment somebody used one.
///
/// The roots and their order mirror what `vcvarsall` puts in `INCLUDE` --
/// `<toolset>\include`, `<toolset>\atlmfc\include`, `<vs>\VC\Auxiliary\VS\include`
/// -- so the two mechanisms agree on a machine where both can answer. A root that
/// is not present is skipped rather than emitted: `ProbeToolchainFiles` would skip
/// it anyway, and listing it would only make the roots harder to read in a log.
///
/// @param host The machine's filesystem and search path.
/// @param compiler The compiler being identified, bare name or path.
/// @return Its VC include roots; empty when the layout cannot be determined.
[[nodiscard]] std::vector<std::string> MsvcToolsetIncludeRoots(IToolchainHost& host, std::string const& compiler);

/// The Windows SDK half of an MSVC toolchain's include roots.
///
/// Separate from the VC half because it is a separate install with a separate
/// version, located through the registry rather than through the compiler: nothing
/// about a `cl.exe` says which SDK it will be used with.
///
/// The kit ROOT comes from the registry -- nothing else knows where it is -- and the
/// kit VERSION from the subdirectories of `<root>/Include`. Not from the value names
/// under `Installed Roots`: only a version with an `Include` directory is usable, so
/// the listing is already the complete set of answers and a registry name could add
/// none. (Telling an installed kit from a directory an uninstall left behind is a
/// real question the registry could answer, but it needs its names treated as
/// authoritative rather than unioned in, and that changes which kit is chosen.)
///
/// **The HIGHEST installed kit is chosen, not the one the build selected**, and the
/// imprecision is deliberate rather than overlooked. A build pins its kit through
/// `INCLUDE`, `vcvarsall <version>` or `WindowsTargetPlatformVersion`, none of which
/// a service can see -- so honouring it would put the launcher and the worker back
/// on different answers, which is the failure `MsvcLayout` exists to close. Picking
/// the highest is a rule both ends reach identically from the machine alone.
///
/// What that gives up is bounded, and bounded by the shape of a dispatched compile:
/// a worker compiles text that is ALREADY PREPROCESSED, so no SDK header is opened
/// on the far side and the kit a machine pinned cannot change the object that comes
/// back. Two machines pinned to different kits therefore look interchangeable here
/// and genuinely are, for this purpose.
///
/// @param host The machine's filesystem and registry.
/// @return The SDK include roots for the highest installed kit; empty when no kit
///         is installed, and always empty off Windows.
[[nodiscard]] std::vector<std::string> WindowsKitIncludeRoots(IToolchainHost& host);

/// Where a driver searches for system headers, and whether it could be asked.
///
/// The second field exists because the first cannot carry it. An empty root list is
/// an ORDINARY answer -- `IncludeDiscovery::None` has none by construction, an MSVC
/// install whose layout is not derivable has none to give, and a wrapper that does
/// not understand `-print-resource-dir` names none -- and every one of those is
/// deliberately served on a banner-only fingerprint (see `ToolchainIdentity`). A
/// driver that could not be SPAWNED is none of them: nothing was measured, so the
/// digest that follows describes no toolchain at all while looking exactly like the
/// digest of one whose include tree is genuinely empty.
///
/// Conflating the two is issue #225. A transient spawn failure at fingerprint time
/// yielded a well-formed hex string no other machine agrees with; `NoEvidence` did
/// not fire, because the banner was a real version line; and the value was written to
/// the fingerprint cache, so a machine that keeps failing settles on it permanently.
/// Both ends stay silent -- the worker registers and is never matched, the client
/// sees `NoWorker` and compiles locally.
struct IncludeSearchRoots
{
    /// The search paths, in the driver's own order. Empty is an ordinary answer.
    std::vector<std::string> roots;

    /// The target the same probe's output names, read the way the driver's
    /// `TargetDiscovery` row says to read it; empty where nothing was printed to read.
    ///
    /// Only `IncludeDiscovery::GnuVerbose` fills it: `-E -v` prints the `-cc1` line and
    /// the `Target:` header beside the search list, so this costs no spawn. It is what
    /// `FingerprintTree::OwnTrees` decides on -- and it is NOT the cache
    /// key's target, which `DiscoverTargetTriple` asks for per invocation.
    std::string targetTriple;

    /// The multiarch directory name the same output states (`ParseMultiarchName`); empty on a
    /// distribution without one, and for every mechanism but `IncludeDiscovery::GnuVerbose`.
    std::string multiarch {};

    /// False ONLY when a mechanism that has to run the driver could not run it.
    ///
    /// True where nothing is spawned at all -- `IncludeDiscovery::None`, and
    /// `MsvcLayout`, which reads the filesystem, the registry and the environment.
    /// "Nothing was asked" and "the answer is missing" are different states, and a
    /// mechanism that asks no process has genuinely answered.
    ///
    /// A non-zero exit does NOT clear this, deliberately: a driver prints its search
    /// list before anything that could fail and exits non-zero for reasons that leave
    /// the list perfectly good. Only `CompileRun::exitCode == NotSpawned`, which
    /// `IProcessRunner` defines as "could not be spawned at all", clears it.
    bool answered { true };
};

/// Whether a target triple names the MSVC environment (`*-windows-msvc*`).
///
/// The `-cc1` spelling carries a version suffix (`x86_64-pc-windows-msvc19.51.36231`)
/// and the `Target:` header does not; both answer yes. A MinGW or Cygwin triple
/// (`*-windows-gnu`, `*-windows-cygnus`) answers no: those read their own headers.
///
/// @param triple A triple as `TargetTripleFromDriverOutput` returns it.
/// @return True when a driver generating for it borrows the VC toolset and the SDK.
[[nodiscard]] bool TargetsMsvc(std::string_view triple) noexcept;

/// One include directory a GNU-family driver searches that belongs to the MACHINE rather
/// than to the toolchain.
struct SystemIncludeDirectory
{
    /// The directory, as an absolute POSIX path. Compared by what it resolves to.
    std::string_view path;
    /// Which of GCC's configuration values places it there -- documentation, never read.
    std::string_view origin;
};

/// The machine's own include directories, which no toolchain fingerprint folds.
///
/// They hold glibc's headers and those of every `-devel` package and hand install on the
/// machine -- never the compiler's. A worker compiles text the client ALREADY preprocessed
/// and reads no header from either directory to generate code (measured: a clean
/// preprocessed compile under gcc 16.2 and clang 22.1 and 20.1, C and C++, opens nothing
/// beneath them; gcc opens one only to print the source excerpt of a diagnostic that points
/// into it, which reaches stderr and never the object), and the cache key hashes that text,
/// so what was installed beside the compiler is covered where it matters. Folded, the two directories split machines with
/// byte-identical compiler packages on how many `-devel` packages each had installed, and nothing dispatched between them.
///
/// Recognised by EQUALITY of resolved paths, never containment: libstdc++ resolves to
/// `/usr/include/c++/<version>`, nested under a row, and must stay folded. Debian's
/// `/usr/include/<multiarch>` -- glibc's and every `-dev` package's per-architecture headers --
/// is each row's directory again under the name the DRIVER states (`ParseMultiarchName`, #1783).
///
/// Exactly the native paths, never a sysroot's spelling of them, and that is the narrow
/// direction: a sysroot is more than headers to a driver (Apple clang derives
/// `-target-sdk-version` from the SDK's `SDKSettings.json`), so its tree stays folded as the evidence of
/// which SDK a worker would build against. libstdc++ and the compiler's resource
/// directory are roots of their own in every `-v` list and are untouched by this table.
inline constexpr std::array<SystemIncludeDirectory, 2> SystemIncludeDirectories { {
    { .path = "/usr/local/include", .origin = "LOCAL_INCLUDE_DIR" },
    { .path = "/usr/include", .origin = "NATIVE_SYSTEM_HEADER_DIR" },
} };

/// The multiarch directory name a GNU-family driver states in its `-E -v` output.
///
/// Debian and Ubuntu keep architecture-dependent headers in `/usr/include/<multiarch>`, and
/// both drivers name that directory on the frontend line the include probe already prints, so
/// this costs no spawn: gcc as `-imultiarch x86_64-linux-gnu`, clang (which refuses
/// `-print-multiarch`) as `-internal-externc-isystem /usr/include/x86_64-linux-gnu`, the option
/// it reserves for the platform's C headers -- libstdc++ arrives as `-internal-isystem`.
///
/// Read rather than derived from the target triple: clang targets `x86_64-pc-linux-gnu` there,
/// and an i686 gcc's directory is `i386-linux-gnu`.
/// @param verboseOutput What the driver printed under `-E -v`.
/// @return The name, a single path component; empty when the driver states none.
[[nodiscard]] std::string ParseMultiarchName(std::string_view verboseOutput);

/// Whether @p root is one of `SystemIncludeDirectories`, or its @p multiarch subdirectory, judged
/// by what both resolve to.
///
/// Resolved rather than compared as text, because neither spelling is stable: gcc lists
/// libstdc++ as `/usr/lib/gcc/<target>/<version>/../../../../include/c++/<version>`, and
/// an image-based system links `/usr/local` into `/var`. A root that cannot be resolved,
/// and every root on a host where a leading `/` is drive-relative, is NOT a system root --
/// the direction that keeps a tree folded rather than drops one on a guess.
/// @param host The machine's filesystem.
/// @param root A root as the driver listed it.
/// @param multiarch The multiarch name the driver stated; empty when it stated none.
/// @return True when it resolves to the same directory as a table row, or a row's multiarch
///         subdirectory, does.
[[nodiscard]] bool IsSystemIncludeRoot(IToolchainHost& host, std::string_view root, std::string_view multiarch);

/// @p discovered with every root `IsSystemIncludeRoot` recognises removed, order kept. The
/// multiarch name is the one @p discovered carries.
/// @param host The machine's filesystem.
/// @param discovered What discovery answered.
/// @return The same answer -- target and `answered` included -- over the toolchain's roots.
[[nodiscard]] IncludeSearchRoots WithoutSystemIncludeRoots(IToolchainHost& host, IncludeSearchRoots discovered);

/// The include roots a toolchain FINGERPRINT walks, chosen from those discovery found.
///
/// Dispatches on `spec.fingerprintTree` with no `default:`. The answer is a subset of
/// the toolchain's trees, never a superset, so it can only make two machines AGREE
/// where they disagreed on a tree the driver does not own -- the MSVC it borrows
/// (#1656), the machine's `/usr/include` (`SystemIncludeDirectories`); the banner, the
/// grammar and the trees the driver does own still separate one compiler from another.
///
/// Called on the walk's path only, so a cache hit spawns nothing for it. A clang that
/// targets MSVC is asked `-print-resource-dir` here -- one spawn, on a miss, and only on
/// that driver -- and one that could not be spawned is reported as `answered == false`,
/// exactly as `ClangResourceIncludeRoots` reports it.
///
/// @param runner Process-spawning seam.
/// @param host The machine's filesystem.
/// @param compiler The compiler being identified, bare name or path.
/// @param spec The driver's table row.
/// @param discovered What `DiscoverIncludePaths` answered for it.
/// @return The roots to walk, and whether any probe this needed could be run.
[[nodiscard]] IncludeSearchRoots FingerprintIncludeRoots(IProcessRunner& runner,
                                                         IToolchainHost& host,
                                                         std::string const& compiler,
                                                         DriverSpec const& spec,
                                                         IncludeSearchRoots const& discovered);

/// A clang driver's own resource directory: the headers that ship WITH it.
///
/// `<prefix>/lib/clang/<version>/include` -- `stddef.h`, `stdarg.h`, the intrinsics
/// headers -- which belong to this exact clang build rather than to whatever else
/// the machine has installed. **The driver is asked** (`-print-resource-dir`)
/// rather than having it derived from its path, and the difference is correctness
/// rather than taste: `/usr/bin/clang-cl-20` has `/usr` for a prefix, whose
/// `lib/clang` holds `20`, `20.1.2`, `22` and `22.1.8` on an ordinary Debian, and
/// no rule over those names picks the right one. `cl` is modelled from its layout
/// only because `cl` cannot be asked anything; this driver can.
///
/// Nothing ambient reaches the answer, which is the point. `clang-cl` took its
/// search list from `INCLUDE`, which `vcvarsall` sets per shell and a Windows
/// service never inherits, so a launcher in a developer prompt and a worker under
/// the SCM fingerprinted one compiler two ways and the scheduler matched nothing.
/// A resource directory is a property of the binary, so both ends reach it.
///
/// **What is deliberately NOT here is the VC toolset and the Windows SDK.** `clang-cl`
/// announces a genuine version, and it borrows whichever MSVC the machine happens to
/// have. Folding a borrowed tree in would buy no discrimination -- a worker compiles
/// text the client already preprocessed, so it opens no MSVC header -- while costing
/// real matches, since the newest-kit rule would split two boxes running one
/// clang-cl with different SDKs installed. The argument outgrew `clang-cl` (#1656):
/// `cl`'s banner names its toolset and target since #195, so `cl` folds none of
/// those trees either (`FingerprintTree::None`), and a GNU-grammar clang targeting
/// MSVC folds this directory and nothing else
/// (`FingerprintTree::OwnTrees`).
///
/// @param runner Process-spawning seam.
/// @param host The machine's filesystem.
/// @param compiler The compiler being identified, bare name or path.
/// @return Its resource include root, and whether the driver could be asked at all.
[[nodiscard]] IncludeSearchRoots ClangResourceIncludeRoots(IProcessRunner& runner,
                                                           IToolchainHost& host,
                                                           std::string const& compiler);

/// Extract the target triple from a clang driver's `-###` output.
///
/// Pure, like `ParseGnuIncludeSearchPaths` and for the same reason: the outputs this
/// has to get right come from drivers that cannot all be installed on whatever
/// machine runs the tests, so the parsing is exercised against captured text.
///
/// Read from the `-cc1` line, and **not** from the `Target:` header three lines
/// above it. That distinction is the entire value of this function. Both name a
/// triple, but the header's is unversioned -- `x86_64-pc-windows-msvc` -- while the
/// frontend is really run with `x86_64-pc-windows-msvc19.51.36252`. The suffix is
/// where `-fms-compatibility-version` lives, so a parser that read the easier line
/// would return a triple that looks right, pins the architecture, and silently drops
/// the very thing it was written to pin.
///
/// The answer is validated rather than trusted, because it becomes both a cache key
/// input and a command-line argument. A triple is letters, digits, dots, underscores
/// and dashes; anything carrying a separator or a space is a parse that went wrong,
/// and returning it would poison a key with a path and hand a worker an argument it
/// must refuse.
///
/// @param driverOutput The driver's `-###` output (it writes to STDERR).
/// @return The triple, or empty when the output names none it can trust.
[[nodiscard]] std::string ParseDriverTargetTriple(std::string_view driverOutput);

/// Extract the target from the `Target:` header a GNU driver prints under `-###`.
///
/// The companion to `ParseDriverTargetTriple`, and deliberately a separate function
/// rather than a fallback inside it, because the two disagree about the same line.
/// For `gcc` this header is the ANSWER: it prints no `-cc1` invocation and its
/// frontend takes no `-triple`, so there is nothing more precise to read. For a
/// clang driver the very same header is the WRONG answer -- unversioned, dropping
/// the `-fms-compatibility-version` that the whole probe exists to carry. Which one
/// is authoritative is a property of the driver, so it is decided by the table and
/// not by whichever line a parser happened to find first.
///
/// @param driverOutput The driver's `-###` output (it writes to STDERR).
/// @return The triple, or empty when the output names none it can trust.
[[nodiscard]] std::string ParseDriverTargetHeader(std::string_view driverOutput);

/// Ask a driver which target it will generate for.
///
/// Dispatches on `spec.targetDiscovery` with no `default:`, so a mechanism added to
/// the table is a compile error here rather than a silent empty result.
///
/// Fails open, exactly as `DiscoverIncludePaths` does, and the error direction is
/// safe as far as it goes -- but only that far, so it is worth stating exactly. An
/// empty answer on ONE end leaves that end keying as it did before, so the two
/// machines key differently and stop sharing: a MISS. An empty answer on BOTH ends
/// is the original defect returning in silence, since both fall back to the banner
/// alone. Failing open therefore never turns a working match into a wrong one, and
/// never repairs a pair that was already wrong. The caller says so when a driver
/// that has a mechanism declines to use it.
///
/// One spawn, and it is a real cost: this runs per launcher invocation rather than
/// per machine, because the value it returns is a cache key input and a cache key is
/// needed on hits too. Caching it under the fingerprint's stamp was considered and
/// rejected -- that stamp covers the compiler binary and its include roots, none of
/// which move when the MSVC install beside `clang-cl` is upgraded, so a cached triple
/// would go stale in the one direction that produces a WRONG HIT rather than a miss.
///
/// @param runner Process-spawning seam.
/// @param compiler The compiler to interrogate.
/// @param spec The driver's table row.
/// @return Its target triple; empty when this driver has none to state or would not
///         say.
[[nodiscard]] std::string DiscoverTargetTriple(IProcessRunner& runner, std::string const& compiler, DriverSpec const& spec);

/// Read a target triple out of driver output already in hand.
///
/// The half of `DiscoverTargetTriple` that does not spawn, so a caller holding the
/// `-###` output from `ProbeDriverIdentity` reaches the same answer without asking
/// the driver a second time. Which line is authoritative stays the TABLE's answer
/// rather than the caller's -- there is no second place that decides it.
///
/// @param spec The driver's table row.
/// @param driverOutput What the driver printed, as `DriverIdentityProbe::driverOutput`.
/// @return Its target triple; empty when this driver has none to state.
[[nodiscard]] std::string TargetTripleFromDriverOutput(DriverSpec const& spec, std::string_view driverOutput);

/// Ask a driver where it searches for system headers.
///
/// Dispatches on `spec.includeDiscovery` with no `default:`, so a mechanism added
/// to the table is a compile error here rather than a silent empty result.
///
/// A driver that ANSWERS badly yields an empty list rather than an error:
/// discovery is best-effort by construction. A toolchain whose paths cannot be
/// discovered falls back to a banner-only fingerprint, which is weaker but still
/// correct in the direction that matters -- it can only cause two
/// genuinely-identical toolchains to be treated as identical, never two different
/// ones.
///
/// A driver that could not be RUN is the one case that argument does not cover, and
/// it is reported rather than folded into the empty list: see
/// `IncludeSearchRoots::answered`. Best-effort is a statement about how much of a
/// toolchain was measured, and it needs something to have been measured.
///
/// @param runner Process-spawning seam.
/// @param host The machine's filesystem, registry and environment.
/// @param compiler The compiler to interrogate.
/// @param spec The driver's table row.
/// @return Search paths in the driver's own order, and whether it answered at all.
[[nodiscard]] IncludeSearchRoots DiscoverIncludePaths(IProcessRunner& runner,
                                                      IToolchainHost& host,
                                                      std::string const& compiler,
                                                      DriverSpec const& spec);

/// Schema tag for the validity stamp of a cached toolchain fingerprint.
///
/// Separate from `FingerprintSchema`, because the two version different things: this one
/// versions what the stamp COVERS and which cache entries are TRUSTED. Moving it misses every
/// entry written before it -- a one-time rewalk per toolchain on every machine -- and leaves
/// every machine's fingerprint VALUE unchanged, so a fleet mid-upgrade still matches.
///
/// v2 added `FingerprintSchema` itself as an input (#1656). Until then nothing tied a cached
/// value to the rules that computed it: bumping the fingerprint's schema changed every freshly
/// computed value while a cache entry written under the old one still validated.
///
/// v3 retires every entry written before a stopped walk stopped being cached (#1774). A node
/// told to stop mid-walk reported the walk whole and cached the short digest, under a stamp
/// that folds each root's path and mtime and never its contents -- so the entry validated
/// forever, and every later node on the machine served a fingerprint no client computes.
/// The fix stops new entries like that; only a schema move reaches the ones already written,
/// since nothing in an entry tells a truncated digest from a whole one.
inline constexpr std::string_view ToolchainStampSchema = "toolchain-stamp-v3";

/// A cheap check that a cached fingerprint still describes this toolchain.
///
/// Digested rather than stored field-by-field, so validation is a string compare
/// and the cache file needs no parser -- a format with a parser is a format that
/// can be misparsed, and this one is written and read by short-lived processes
/// racing each other.
///
/// What it covers, and what it deliberately does not. The compiler binary's size
/// and mtime catch a toolchain UPGRADE, which is the case that actually happens.
/// Each search root's own mtime catches headers being added or removed. Neither
/// catches a header edited IN PLACE without changing any directory -- accepted,
/// because a system toolchain's headers are installed rather than edited, and the
/// alternative is the full walk this exists to avoid. `--print-toolchain
/// -fingerprint` recomputes unconditionally for when someone needs to be sure.
///
/// That alternative used to be described here as "the 2-second full walk". The
/// figure came from `ProbeToolchainFiles`, where it was recorded WITH its
/// condition -- "about 2 s warm" -- and arrived here without it. See the table
/// there: cold, on Windows, it is minutes. A number is not portable away from the
/// conditions it was taken under, and this cache is exactly the mechanism that
/// makes the warm case warm, so quoting the warm cost as the price of missing it
/// was circular as well as wrong.
///
/// The fingerprint's SCHEMA is stamped too (#1656), so a cache entry written under
/// other fingerprint rules is a miss rather than a value those rules would not give.
///
/// @param banner The compiler's version line.
/// @param compiler Path to the compiler binary.
/// @param roots Its include search roots.
/// @param schema The fingerprint schema the cached value was computed under; a
///        parameter only so a test can stamp an entry as another build would.
/// @param stampSchema The stamp's own schema (`ToolchainStampSchema`); a parameter only so a
///        test can stamp an entry as an older build did.
/// @return A hex digest, or empty when the compiler cannot be stat'd at all.
[[nodiscard]] std::string ComputeToolchainStamp(std::string_view banner,
                                                std::string const& compiler,
                                                std::span<std::string const> roots,
                                                std::string_view schema = FingerprintSchema,
                                                std::string_view stampSchema = ToolchainStampSchema);

/// Why a computed fingerprint must not be served as a toolchain's identity.
///
/// Both members name a digest that is a perfectly well-formed hex string and means
/// nothing -- which is why neither can be spotted by looking at the value, and why
/// this travels beside it.
enum class IdentityDefect : std::uint8_t
{
    /// Usable: the digest tells this toolchain from a different one.
    None,

    /// The digest carries no information about WHICH compiler this is.
    ///
    /// Decided where both halves are known, because reconstructing it outside meant
    /// guessing which branch `CompilerBanner` took and deriving the include roots a
    /// second time. The condition: the driver has a way to find its include roots,
    /// the fingerprint folds no tree -- that way found none, or the driver's row folds
    /// none by construction (`FingerprintTree::None`, `cl` since #1656) -- AND the
    /// banner is itself the fallback name. All three, because each alone is ordinary
    /// -- `IncludeDiscovery::None` has no roots by construction, a real version banner
    /// is an identity whatever its roots, and a fallback banner over a folded include
    /// tree still digests that tree's content.
    ///
    /// Together they are not a weak identity but no identity:
    /// `KeyDigest("toolchain-v1").Field("cl")` is a value this repository could
    /// print with no compiler installed. The "weaker but still correct" argument for
    /// a banner-only fingerprint has an unstated precondition -- that the banner is
    /// a real version string -- and this is that precondition, checked.
    ///
    /// `cl` used to fail it on every machine, which is what made a digest of the
    /// string `cl` the identity of every MSVC toolset in existence (issue #195). It
    /// answers now, so an MSVC toolchain whose layout could not be derived is served
    /// on a banner-only fingerprint rather than refused -- correctly, and on the same
    /// argument `ClangResourceLayout` already rests on: a worker compiles text the
    /// client preprocessed, so it opens no header from the roots that are missing.
    NoEvidence,

    /// The include probe could not be RUN, so nothing about the tree was measured.
    ///
    /// Distinct from `NoEvidence` in the direction that matters: the banner here is
    /// usually a real version line, so the digest looks like a strong identity and
    /// is simply a different one from what every machine that probed successfully
    /// computes. Issue #225 -- observed as a `clang++` that fingerprinted one value,
    /// then another, then the first again across five node startups.
    ///
    /// Transient by nature, which is exactly why it must be reported rather than
    /// absorbed: the cheap remedy is to probe again, and nothing can choose that
    /// remedy if the failure is indistinguishable from success.
    UnrunProbe,

    /// Part of the include tree could not be read, so the digest covers less of the
    /// toolchain than the toolchain has.
    ///
    /// The same shape as `UnrunProbe` one layer down, and the more dangerous of the
    /// two on its own: an unrun probe empties the root list and so moves the stamp,
    /// while a short walk inside a root that IS there leaves every stamped input
    /// identical. Cached, it would validate forever against a walk that never
    /// happens again. See `ToolchainFileScan::complete` for what does and does not
    /// count as short.
    PartialTree,

    Last, ///< Not a defect, and has no row: the table's length.
};

/// One row per defect: the enumerator, what an operator is told, and what to do.
///
/// A table rather than prose at each surface, because there are two surfaces --
/// `NodeToolchains`' refusal and `--print-toolchain-fingerprint`'s warning -- and
/// they were already spelling one defect's reason two ways by hand. One fact, two
/// audiences.
struct IdentityDefectRow
{
    IdentityDefect defect;   ///< The defect this row names.
    std::string_view reason; ///< Why the fingerprint cannot be trusted, as a clause.
    std::string_view remedy; ///< What the operator can do about it, as a sentence.
};

/// The defect table, in enumerator order so a defect indexes its own row.
inline constexpr EnumTable<IdentityDefect, IdentityDefectRow> IdentityDefectTable { {
    { .defect = IdentityDefect::None, .reason = {}, .remedy = {} },
    { .defect = IdentityDefect::NoEvidence,
      .reason = "it could not be asked its version and its fingerprint folds no include tree, so the fingerprint "
                "carries nothing about which compiler it is -- every install of it digests the same",
      .remedy = "Pin one with --toolchain=<fingerprint>=<compiler> if that is deliberate." },
    { .defect = IdentityDefect::UnrunProbe,
      .reason = "its include search paths could not be discovered, because the driver could not be run at all -- so "
                "its fingerprint describes an empty include tree instead of this toolchain's, and no machine that "
                "probed it successfully computes the same value",
      .remedy = "Nothing was cached, so probing again is the remedy; a spawn that fails only sometimes is usually "
                "a scanner or a resource limit rather than the toolchain." },
    { .defect = IdentityDefect::PartialTree,
      .reason = "part of its include tree could not be read, so its fingerprint covers less of the toolchain than "
                "the toolchain has -- and a root that is merely absent does not count, so this is an I/O failure "
                "rather than a layout this machine does not have",
      .remedy = "Nothing was cached, so probing again is the remedy; check whether a scanner or a permission is "
                "holding files under the compiler's include roots." },
} };

static_assert(RowsInEnumeratorOrder(IdentityDefectTable, &IdentityDefectRow::defect),
              "IdentityDefectTable must hold one row per IdentityDefect, in enumerator order -- the order is what "
              "lets a defect index its own row");

/// The row describing @p defect.
/// @param defect The defect to explain.
/// @return Its row; `IdentityDefect::None`'s carries empty text.
[[nodiscard]] constexpr IdentityDefectRow const& ExplainDefect(IdentityDefect defect) noexcept
{
    return IdentityDefectTable[static_cast<std::size_t>(defect)];
}

/// What a fingerprint's cache entry was validated AGAINST, handed back rather than left
/// to be re-derived.
///
/// The STAMP is a hash of exactly these, so anything that wants to notice the
/// toolchain moving underneath it needs them and nothing else. `roots` is the
/// DISCOVERED set, which since #1656 is wider than the tree the digest folds (`cl`
/// folds none of it, an MSVC-targeting clang only its resource directory): watching
/// the wider set costs at most a re-survey that reaches the same fingerprint, while
/// watching a narrower one would miss a change the digest does fold. They were previously
/// recomputed by the caller, which cost one extra driver spawn per toolchain per
/// survey -- on every node in the fleet, on every start, warm ones included, since
/// the second derivation ran whether or not the first hit the cache (#259).
///
/// It is also the stronger guarantee, not merely the cheaper one. Two derivations a
/// few milliseconds apart can disagree: a package manager replacing a compiler
/// between them leaves a witness describing an include tree the digest does not
/// cover, and such a toolchain then never reports itself stale. Returning what was
/// actually stamped makes "the same" a property of the code rather than of the
/// machine holding still.
struct ToolchainEvidence
{
    /// The compiler as it was STAT'd -- resolved on the search path, not as typed.
    ///
    /// A bare `cc` or `cl` cannot be stat'd from an arbitrary working directory, so
    /// this is the spelling `ComputeToolchainStamp` was given and the one the cache
    /// file is named after.
    std::string compiler;

    std::string banner;             ///< The version line folded into the digest and the stamp.
    std::vector<std::string> roots; ///< The DISCOVERED include search roots the stamp covers, in probe order.

    /// What those three hashed to, or empty when this toolchain cannot be stamped.
    ///
    /// Empty is a real answer -- an unstattable compiler, or a root whose name this
    /// process cannot decode -- and means the toolchain is simply never found stale,
    /// which is the same "refusing to stamp is refusing to cache" trade
    /// `ComputeToolchainStamp` documents. It is never a change.
    std::string stamp;

    /// Whether this record can be compared against the machine later.
    ///
    /// Asked rather than compared against an empty field, so what counts as
    /// re-checkable stays one decision the day a second reason to skip a toolchain
    /// appears. The launcher never asks it -- it recomputes per invocation -- but the
    /// fact is a property of THIS record rather than of what any consumer does with
    /// it, so it lives beside the field it reads.
    ///
    /// It is a different question from whether the evidence EXISTS, which is the
    /// enclosing `std::optional`. A record that was never taken has nothing to
    /// compare; a record that was taken over an unstampable compiler has nothing to
    /// compare EITHER, and the two are the same skip and different causes. Collapsing
    /// them is what the optional exists to prevent -- see `ToolchainIdentity::evidence`.
    ///
    /// @return True when a stamp exists to compare against.
    [[nodiscard]] bool Watchable() const noexcept
    {
        return !stamp.empty();
    }
};

/// A toolchain fingerprint, and whether it says anything about WHICH compiler it is.
struct ToolchainIdentity
{
    std::string fingerprint; ///< The digest a client must match. Never empty.

    /// Why this digest must not be served, or `None` when it may be.
    IdentityDefect defect { IdentityDefect::None };

    /// What the digest was derived from, or nothing when there was nothing to derive.
    ///
    /// Disengaged in exactly two cases, and both mean the same thing: nothing was
    /// measured. A probe that could not be SPAWNED is one (`IdentityDefect::UnrunProbe`,
    /// which is `IncludeSearchRoots::answered` being false); an identity nobody probed
    /// at all -- an operator's `<fingerprint>=<compiler>` pin, constructed directly --
    /// is the other.
    ///
    /// Disengaged rather than an empty `roots`, for the reason `IncludeSearchRoots`
    /// documents at length: several mechanisms legitimately find no roots, an empty
    /// stamp is ordinary too, and neither field can carry "there was no probe". Making
    /// it structural is what stops a caller building a record of evidence on a probe
    /// that never ran -- a node would then watch a narrower set of roots than its own
    /// fingerprint covers and stop noticing SDK-side changes, permanently and in
    /// silence.
    std::optional<ToolchainEvidence> evidence;

    /// The inputs the digest was computed from in THIS call, or nothing when it computed none.
    ///
    /// Engaged exactly when this call walked the tree and digested it -- the record is the argument list
    /// `ComputeToolchainFingerprint` was handed (`CaptureFingerprintInputs`), so it recomputes to `fingerprint`
    /// by construction. Disengaged for a cache HIT, which returns a digest written by an earlier run and walked
    /// nothing, and for an identity nobody probed (an operator's pin): there was no argument list to keep, and
    /// re-gathering one afterwards would describe whatever the tree is NOW rather than what was digested.
    std::optional<FingerprintInputs> inputs;

    /// Whether this identity may be registered, matched on, or dispatched with.
    ///
    /// Asked rather than compared, so the two consumers cannot drift on what counts
    /// as usable the day a third defect is added.
    /// @return True when the digest identifies a toolchain.
    [[nodiscard]] constexpr bool Usable() const noexcept
    {
        return defect == IdentityDefect::None;
    }
};

/// A toolchain fingerprint, computed once per machine and remembered.
///
/// The full walk is expensive enough that the launcher -- which runs once per
/// translation unit -- would spend far more on the fingerprint than on the compile
/// it exists to distribute. That is why the cache is part of the design rather
/// than an optimization. `ProbeToolchainFiles` carries the measurements; this is
/// the THIRD place the old "about 2 seconds over 288 MB" figure appeared, and the
/// second to drop the `warm` it was originally recorded with.
///
/// Concurrency is handled by tolerating it rather than locking: a cold cache and
/// `-j16` means sixteen launchers all walk the tree and all write the answer.
/// They write the SAME answer, the write is atomic (temp file plus rename), and
/// duplicated work once per machine is cheaper than a lock protocol between
/// short-lived processes that must never deadlock a build.
///
/// @param runner Process-spawning seam.
/// @param host The machine's filesystem, registry and environment.
/// @param compiler Path to the compiler.
/// @param banner Its version line, already obtained by the caller.
/// @param spec The driver's table row.
/// @param parallel Runs the walk's hashing slices when the cache misses.
/// @param forceRefresh Skip the cached value and rewrite it.
/// @return The fingerprint, whether it means anything, and what it was derived
///         from; the digest is never empty (it degrades to a banner-only one).
///         The evidence is derived on every call, cache hit included -- it is
///         what the stamp comparison is made OF, so it cannot be cached behind
///         that stamp, and it is therefore free to return.
[[nodiscard]] ToolchainIdentity CachedToolchainFingerprint(IProcessRunner& runner,
                                                           IToolchainHost& host,
                                                           std::string const& compiler,
                                                           std::string_view banner,
                                                           DriverSpec const& spec,
                                                           IParallelFor& parallel,
                                                           bool forceRefresh = false);

} // namespace Pace::Cc
