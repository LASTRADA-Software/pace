// SPDX-License-Identifier: Apache-2.0
#include <Pace/CompileCache/CompileValue.hpp>
#include <Pace/CompileCache/PathCanon.hpp>
#include <Pace/Core/Bytes.hpp>
#include <Pace/Core/Sha256.hpp>
#include <Pace/Core/WireFields.hpp>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <core/Ranges.hpp>
#include <tests/DeclaredCountBlob.hpp>
#include <tests/ForeignGenerationValue.hpp>
#include <tests/RetiredGenerations.hpp>

using namespace Pace;
using PathCanon::Grammar;

TEST_CASE("EncodeCompileValue writes the layout its header documents, byte for byte")
{
    // **The assertion that distinguishes.** The round-trip case below agrees with
    // whatever layout and byte order `EncodeCompileValue` and `DecodeCompileValue`
    // happen to share, so it passes under the hand-rolled `AppendU32`/`AppendBytes`
    // this encoder used to carry and under `ByteAppender` alike (#305). These bytes are
    // spelled field by field through a builder sharing no code with the encoder,
    // against the layout `CompileValue.hpp` writes out:
    // `[u8 generation][u32 objectLen][object][u32 extraCount]{[u8 kind][u32 len][bytes]}`
    // `[u32 regionCount]{[u8 grammar][u32 len][text]}`.
    //
    // The generation byte is read from `CompileValueVersion` rather than typed, because
    // a literal here would have to be edited at every bump and would then be asserting
    // its own edit. The GRAMMAR tags are typed, because those ARE a wire contract: an
    // enum whose ordinal is written to a stored value states `= N`, and a literal is
    // what makes a renumbering show up here as a changed number rather than as an
    // invisible consequence of one inserted enumerator. The extra-output KIND is typed
    // for the same reason.
    CompileValue value;
    value.objectBlob = { std::byte { 0x01 }, std::byte { 0xFE } };
    value.textRegions.push_back({ .grammar = Grammar::ShowIncludes, .bytes = "note" });
    value.textRegions.push_back({ .grammar = Grammar::GccDepfile, .bytes = "" });
    value.extraOutputs.push_back({ .kind = ExtraOutputKind::GcovNotes, .bytes = { std::byte { 0xAB } } });

    auto const expected = Testing::DeclaredCountBlob {}
                              .Byte(CompileValueVersion)
                              .U32(2)
                              .Byte(0x01)
                              .Byte(0xFE) // the object blob, length-prefixed
                              .U32(1)     // extraCount
                              .Byte(1)    // ExtraOutputKind::GcovNotes
                              .U32(1)
                              .Byte(0xAB) // its bytes, length-prefixed
                              .U32(2)     // regionCount
                              .Byte(0)    // Grammar::ShowIncludes
                              .Field("note")
                              .Byte(2) // Grammar::GccDepfile
                              .Field("")
                              .Vector();

    CHECK(EncodeCompileValue(value) == expected);

    // And the tags above really are those grammars, so a renumbering fails the CHECK
    // rather than being absorbed by two literals moving together.
    CHECK(static_cast<std::uint8_t>(Grammar::ShowIncludes) == 0);
    CHECK(static_cast<std::uint8_t>(Grammar::GccDepfile) == 2);
    CHECK(static_cast<std::uint8_t>(ExtraOutputKind::GcovNotes) == 1);
    CHECK(static_cast<std::uint8_t>(ExtraOutputKind::ClangModuleInterface) == 2);
}

TEST_CASE("CompileValue encode/decode round-trips object blob and regions")
{
    CompileValue v;
    v.objectBlob = { std::byte { 0x00 }, std::byte { 0xFF }, std::byte { 0x10 } };
    v.textRegions.push_back({ .grammar = Grammar::ShowIncludes, .bytes = "Note: including file: <SRCROOT>/a.h\r\n" });
    v.textRegions.push_back({ .grammar = Grammar::MsvcDiagnostics, .bytes = "<SRCROOT>/a.cpp(1): warning\r\n" });

    auto const bytes = EncodeCompileValue(v);
    auto const back = DecodeCompileValue(bytes);
    REQUIRE(back.has_value());
    CHECK(back->objectBlob == v.objectBlob);
    REQUIRE(back->textRegions.size() == 2);
    CHECK(back->textRegions[0].grammar == Grammar::ShowIncludes);
    CHECK(back->textRegions[0].bytes == v.textRegions[0].bytes);
    CHECK(back->textRegions[1].grammar == Grammar::MsvcDiagnostics);
    CHECK(back->textRegions[1].bytes == v.textRegions[1].bytes);
}

TEST_CASE("CompileValue with an empty object and no regions round-trips")
{
    CompileValue const v {};
    auto const bytes = EncodeCompileValue(v);
    auto const back = DecodeCompileValue(bytes);
    REQUIRE(back.has_value());
    CHECK(back->objectBlob.empty());
    CHECK(back->textRegions.empty());
}

TEST_CASE("DecodeCompileValue rejects truncated input")
{
    auto const bytes = EncodeCompileValue({ .objectBlob = { std::byte { 1 } }, .textRegions = {}, .extraOutputs = {} });
    auto const truncated = std::span<std::byte const> { bytes.data(), bytes.size() - 1 };
    CHECK_FALSE(DecodeCompileValue(truncated).has_value());
}

TEST_CASE("DecodeCompileValue refuses another generation, and does not call it malformed")
{
    // An EMPTY value on purpose -- this case is about the DECODER, which reaches its
    // generation check before there is anything else to read. `StampGeneration` is what
    // knows the generation is the leading byte, here and in the three other places this
    // was hand-rolled (#649); it refuses an encoder that produced nothing rather than
    // reading off the end.
    auto const bytes = Testing::StampGeneration(
        EncodeCompileValue({ .objectBlob = {}, .textRegions = {}, .extraOutputs = {} }), Testing::ForeignGeneration);

    auto const decoded = DecodeCompileValue(bytes);
    REQUIRE_FALSE(decoded.has_value());

    // The code, not merely the refusal. Damaged bytes and a value written by another
    // build are different facts and the servers on this wire apply opposite policies
    // to them, so a decoder that answers `MalformedFrame` for both leaves every
    // caller unable to tell them apart -- which is how a node came to store a
    // foreign-generation value verbatim (#483).
    CHECK(decoded.error().code == ProtocolErrorCode::UnsupportedFeature);
    CHECK(decoded.error().context.contains("generation"));
}

TEST_CASE("The shared foreign-generation helper refuses to stamp a value it does not recognise")
{
    // It lives here rather than beside an implementation because there is no
    // implementation: `src/tests/ForeignGenerationValue.hpp` is a builder for the four
    // cases that need a value from a generation this build does not implement, and the
    // property under test is a fact about THIS file's encoder (#649).
    //
    // The guard is the whole point of consolidating them. All four hand-rolled copies
    // wrote the leading byte unconditionally, so a generation that moved off byte 0 would
    // have them stamping some other field: the value is then damaged rather than foreign,
    // every case still asserts a refusal, and every case still passes.
    //
    // Both directions, because a guard nobody has watched ACCEPT is not known to work --
    // a helper that threw unconditionally would satisfy the refusing half alone.
    CHECK_NOTHROW(Testing::ForeignGenerationValue());

    // Already carrying a generation this build does not implement, which is what a
    // second stamp of the same bytes looks like and what a moved generation byte looks
    // like from here: the helper cannot tell the difference and must not guess.
    CHECK_THROWS_AS(Testing::StampGeneration(Testing::ForeignGenerationValue(), Testing::ForeignGeneration),
                    std::logic_error);

    // Nothing to stamp is its own arm: indexing it is the read off the end that the
    // hand-rolled copies each had to guard against on their own.
    CHECK_THROWS_AS(Testing::StampGeneration({}, Testing::ForeignGeneration), std::logic_error);
}

TEST_CASE("DecodeCompileValue rejects empty input")
{
    CHECK_FALSE(DecodeCompileValue(std::span<std::byte const> {}).has_value());
}

namespace
{
/// A compile-value frame declaring `regionCount` regions and carrying
/// `trailingBytes` bytes after the header for them to be decoded from.
[[nodiscard]] std::vector<std::byte> FrameDeclaring(std::uint32_t regionCount, std::size_t trailingBytes)
{
    // The constant, not a literal: this helper exists to exercise the region-count
    // guard and needs a frame of the CURRENT generation to do it. The literal that
    // used to sit here was the byte's only anchor by accident, and a generation
    // bump then failed two tests that have nothing to do with versioning. The byte
    // is pinned deliberately instead, in its own case below.
    //
    // The assembly is shared (#306); which fields a compile-value header has is not.
    return Pace::Testing::DeclaredCountBlob {}
        .Byte(CompileValueVersion)
        .U32(0) // objectLen
        .U32(0) // extraCount
        .U32(regionCount)
        .Pad(trailingBytes)
        .Vector();
}
} // namespace

TEST_CASE("The generation byte is pinned by value, not only by name")
{
    // A wire constant has TWO facts -- its name and its value -- and a symbol both
    // ends spell can only test the first. Every other case in this file compares
    // against `CompileValueVersion` or against `CompileValueVersion + 1`, so all of
    // them would still agree if the constant moved, while every already-deployed
    // launcher disagreed and nobody here could recompile them.
    //
    // So one case reads the raw byte. It is the anchor, not the code smell it looks
    // like, and it is expected to be edited by a deliberate generation bump -- which
    // is exactly the moment somebody should have to think about it.
    //
    // Generation 9 since a value may carry a clang module interface unit's BMI beside its
    // object (`ExtraOutputKind::ClangModuleInterface`), the second extra-output kind.
    auto const encoded = EncodeCompileValue(CompileValue {});
    REQUIRE_FALSE(encoded.empty());
    CHECK(encoded.front() == std::byte { 9 });
}

TEST_CASE("DecodeCompileValue refuses a region count the frame cannot supply")
{
    // Issue #267. `regionCount` is a `u32` read off the wire, and this reserved from
    // it before a single region had been read. A region costs five wire bytes at the
    // very least -- a grammar tag and a length prefix -- so the frame below, nine bytes
    // then and thirteen since generation 8 framed an empty extra-output count,
    // declared four billion of them and asked for roughly 172 GB. Measured rather than
    // estimated: `sizeof(TextRegion)` is 40, and 0xFFFFFFFF * 40 is 171.8e9.
    //
    // Reachable from the daemon's STORE path, so `pace-kv` itself was exposed and
    // not only the compile fleet, and from a worker's reply to the launcher. Run under
    // a 2 GiB address-space cap, the pre-fix decoder aborts on `std::bad_alloc`.
    auto const frame = FrameDeclaring(Pace::Testing::ImpossibleCount, 0);
    REQUIRE(frame.size() == 13);

    auto const decoded = DecodeCompileValue(frame);
    // The refusal itself is the assertion, not merely "it did not crash": a decoder
    // that survived by luck would pass a crash test and still be reserving.
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error().code == ProtocolErrorCode::MalformedFrame);
    CHECK(decoded.error().context.contains("region count"));
}

TEST_CASE("DecodeCompileValue bounds a region count by the bytes actually left")
{
    // The boundary from both sides, so the guard is neither off by one nor a constant
    // somebody picked. With `n` bytes left and five needed per region, `n / 5` regions
    // is the most the frame could possibly carry.

    // Ten bytes left could carry two regions. Three is impossible, and is refused on
    // the count alone before anything is decoded.
    auto const impossible = DecodeCompileValue(FrameDeclaring(3, 10));
    REQUIRE_FALSE(impossible.has_value());
    CHECK(impossible.error().context.contains("region count exceeds"));

    // Two is exactly achievable, and those ten zero bytes really are two regions --
    // grammar tag 0 is `ShowIncludes` and a zero length is empty text, five bytes
    // each. So the guard admits precisely what the frame can carry: it refuses
    // impossible claims, and is not merely a ceiling on large ones.
    auto const achievable = DecodeCompileValue(FrameDeclaring(2, 10));
    REQUIRE(achievable.has_value());
    CHECK(achievable->textRegions.size() == 2);
    CHECK(achievable->textRegions[0].grammar == Grammar::ShowIncludes);
    CHECK(achievable->textRegions[0].bytes.empty());

    // And zero regions with nothing left is the ordinary empty value.
    CHECK(DecodeCompileValue(FrameDeclaring(0, 0)).has_value());
}

TEST_CASE("MinRegionBytes tracks the encoder rather than a comment")
{
    // The guard's per-element minimum is derived by hand from `EncodeCompileValue`'s
    // loop, which is comment discipline. This pins it structurally: the cost of one
    // EMPTY region is measured from the encoder itself, so a field added to that loop
    // fails here rather than quietly leaving the guard weaker than the format it
    // guards.
    CompileValue const empty {};
    CompileValue one;
    one.textRegions.push_back(TextRegion { .grammar = Grammar::ShowIncludes, .bytes = {} });

    CHECK(EncodeCompileValue(one).size() - EncodeCompileValue(empty).size() == 5);
}

TEST_CASE("An empty extra output costs what the decoder's bound assumes", "[compilevalue][1796]")
{
    // `MinExtraOutputBytes` is derived by hand from the encoder's loop, as `MinRegionBytes`
    // is: a kind tag and a length prefix. Measured off the encoder, so a field added to
    // that loop fails here rather than leaving the count bound weaker than the format.
    CompileValue const empty {};
    CompileValue one;
    one.extraOutputs.push_back(ExtraOutput { .kind = ExtraOutputKind::GcovNotes, .bytes = {} });

    CHECK(EncodeCompileValue(one).size() - EncodeCompileValue(empty).size() == 5);
}

namespace
{
/// A value carrying an object, both streams and a coverage-notes file whose bytes spell
/// a producer path -- which a server must carry through untouched.
[[nodiscard]] CompileValue ValueWithNotes()
{
    CompileValue value;
    value.objectBlob = { std::byte { 0x7F }, std::byte { 'E' }, std::byte { 'L' }, std::byte { 'F' } };
    value.textRegions.push_back({ .grammar = Grammar::GccDiagnostics, .bytes = "" });
    value.textRegions.push_back({ .grammar = Grammar::GccDiagnostics, .bytes = "/home/dev/proj/a.cpp:1:1: warning: x\n" });
    constexpr std::string_view notes = "oncg\x01/home/dev/proj/build\x01/home/dev/proj/a.cpp";
    ExtraOutput gcno { .kind = ExtraOutputKind::GcovNotes, .bytes = {} };
    for (char const c: notes)
        gcno.bytes.push_back(static_cast<std::byte>(c));
    value.extraOutputs.push_back(std::move(gcno));
    return value;
}
} // namespace

TEST_CASE("A value's extra outputs round-trip beside its object and regions", "[compilevalue][1796]")
{
    auto const value = ValueWithNotes();
    auto const back = DecodeCompileValue(EncodeCompileValue(value));
    REQUIRE(back.has_value());
    CHECK(back->objectBlob == value.objectBlob);
    REQUIRE(back->textRegions.size() == 2);
    CHECK(back->textRegions[1].bytes == value.textRegions[1].bytes);
    REQUIRE(back->extraOutputs.size() == 1);
    CHECK(back->extraOutputs.front().kind == ExtraOutputKind::GcovNotes);
    CHECK(back->extraOutputs.front().bytes == value.extraOutputs.front().bytes);
    CHECK(ExtraOutputKindName(ExtraOutputKind::GcovNotes) == "coverage notes");
}

TEST_CASE("A value carrying a file this build does not know is refused whole", "[compilevalue][1796]")
{
    // Served without the file, the object is the partial hit the section exists to rule
    // out: a `.gcno` from another compile, or none, beside an object whose stamp names it.
    // Malformed rather than foreign: the leading byte IS this build's, so calling it another
    // generation would be a lie about which build wrote it.
    auto bytes = EncodeCompileValue(ValueWithNotes());
    // `[gen][u32 4][4 object bytes][u32 1]` puts the kind tag at offset 13.
    constexpr std::size_t KindOffset = 1 + 4 + 4 + 4;
    REQUIRE(bytes.size() > KindOffset);
    REQUIRE(bytes[KindOffset] == static_cast<std::byte>(ExtraOutputKind::GcovNotes));

    for (auto const tag: { 0, 3, 0x7F, 0xFF })
    {
        CAPTURE(tag);
        bytes[KindOffset] = static_cast<std::byte>(tag);
        auto const decoded = DecodeCompileValue(bytes);
        REQUIRE_FALSE(decoded.has_value());
        CHECK(decoded.error().code == ProtocolErrorCode::MalformedFrame);
        CHECK(decoded.error().context.contains("extra-output kind"));
        CHECK(CanonicalStoredValue(bytes, "/home/dev/proj", "/home/dev/proj/build").outcome
              == CanonicalizationOutcome::NotACompileValue);
    }
}

TEST_CASE("A module interface's BMI round-trips beside its object and the notes", "[compilevalue][1796]")
{
    // The second kind (generation 9): a clang `.pcm` that embeds the producer's absolute
    // source path, beside gcov's notes -- both kinds in one value, each at most once, in
    // the order they were carried.
    auto value = ValueWithNotes();
    constexpr std::string_view pcm = "CPCH\x01/home/dev/proj/src/m.cppm";
    ExtraOutput bmi { .kind = ExtraOutputKind::ClangModuleInterface, .bytes = {} };
    for (char const c: pcm)
        bmi.bytes.push_back(static_cast<std::byte>(c));
    value.extraOutputs.push_back(bmi);

    auto const back = DecodeCompileValue(EncodeCompileValue(value));
    REQUIRE(back.has_value());
    CHECK(back->extraOutputs == value.extraOutputs);
    CHECK(ExtraOutputKindName(ExtraOutputKind::ClangModuleInterface) == "module interface (BMI)");

    // And canonicalizing never rewrites it, though it spells the producer's source root.
    auto const canonical = CanonicalStoredValue(EncodeCompileValue(value), "/home/dev/proj", "/home/dev/proj/build");
    REQUIRE(canonical.outcome == CanonicalizationOutcome::Canonicalized);
    auto const stored = DecodeCompileValue(canonical.bytes);
    REQUIRE(stored.has_value());
    CHECK(stored->extraOutputs == value.extraOutputs);

    // A BMI twice is refused like notes twice: a restore writes it to one path.
    value.extraOutputs.push_back(bmi);
    auto const twice = DecodeCompileValue(EncodeCompileValue(value));
    REQUIRE_FALSE(twice.has_value());
    CHECK(twice.error().context.contains("twice"));
}

TEST_CASE("A value carrying one kind of extra output twice is refused", "[compilevalue][1796]")
{
    // A restore writes a kind to ONE path, so a second copy could only be served by
    // picking one -- and nothing could say which the object was compiled with.
    auto value = ValueWithNotes();
    value.extraOutputs.push_back(value.extraOutputs.front());
    auto const decoded = DecodeCompileValue(EncodeCompileValue(value));
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error().code == ProtocolErrorCode::MalformedFrame);
    CHECK(decoded.error().context.contains("twice"));
}

TEST_CASE("A truncated extra-output section is refused at every length", "[compilevalue][1796]")
{
    // Every prefix of a valid frame, so no field of the new section -- count, kind,
    // length, bytes -- can be cut short and still decode.
    auto const bytes = EncodeCompileValue(ValueWithNotes());
    REQUIRE(DecodeCompileValue(bytes).has_value());
    for (auto const length: std::views::iota(std::size_t { 0 }, bytes.size()))
    {
        CAPTURE(length);
        CHECK_FALSE(DecodeCompileValue(std::span<std::byte const> { bytes.data(), length }).has_value());
    }
}

TEST_CASE("DecodeCompileValue bounds an extra-output count by the bytes actually left", "[compilevalue][1796]")
{
    // The same #267 guard the regions have: a count is a claim about bytes the frame
    // must already carry, refused before anything is sized from it.
    auto const frame = Testing::DeclaredCountBlob {}
                           .Byte(CompileValueVersion)
                           .U32(0) // objectLen
                           .U32(Testing::ImpossibleCount)
                           .Vector();
    auto const decoded = DecodeCompileValue(frame);
    REQUIRE_FALSE(decoded.has_value());
    CHECK(decoded.error().code == ProtocolErrorCode::MalformedFrame);
    CHECK(decoded.error().context.contains("extra-output count"));
}

TEST_CASE("Canonicalizing a stored value never rewrites an extra output", "[compilevalue][1796]")
{
    // The notes carry the producer's source root and build tree as plain strings -- gcc
    // writes both -- and a region carrying the same text IS rewritten. The file is binary
    // and is bound at the store rather than rewritten here, so it must come back byte for
    // byte; the region beside it is the control that canonicalization ran at all.
    auto const value = ValueWithNotes();
    auto const canonical = CanonicalStoredValue(EncodeCompileValue(value), "/home/dev/proj", "/home/dev/proj/build");
    REQUIRE(canonical.outcome == CanonicalizationOutcome::Canonicalized);
    auto const stored = DecodeCompileValue(canonical.bytes);
    REQUIRE(stored.has_value());
    REQUIRE(stored->textRegions.size() == 2);
    CHECK(stored->textRegions[1].bytes == "<SRCROOT>/a.cpp:1:1: warning: x\n");
    CHECK(stored->objectBlob == value.objectBlob);
    REQUIRE(stored->extraOutputs.size() == 1);
    CHECK(stored->extraOutputs.front().bytes == value.extraOutputs.front().bytes);
}

TEST_CASE("CanonicalStoredValue tells a foreign generation from bytes that are not a value")
{
    // What a launcher sends: absolute paths plus the roots to rewrite them against.
    CompileValue produced;
    produced.objectBlob = { std::byte { 0x01 } };
    produced.textRegions.push_back(
        TextRegion { .grammar = Grammar::ShowIncludes, .bytes = "Note: including file: /home/dev/proj/inc/a.hpp\n" });
    auto const wire = EncodeCompileValue(produced);

    SECTION("this generation is canonicalized")
    {
        auto const canonical = CanonicalStoredValue(wire, "/home/dev/proj", "/home/dev/proj/build");
        REQUIRE(canonical.outcome == CanonicalizationOutcome::Canonicalized);
        auto const stored = DecodeCompileValue(canonical.bytes);
        REQUIRE(stored.has_value());
        REQUIRE(stored->textRegions.size() == 1);
        CHECK(stored->textRegions[0].bytes == "Note: including file: <SRCROOT>/inc/a.hpp\n");
    }

    SECTION("another generation is named, and carries nothing to store")
    {
        // The whole of the mixed-version hazard in one arrangement: byte-identical
        // content, one leading byte apart. A server holding this cannot rewrite the
        // region, so the paths in it are the PRODUCER's -- and a server that stored
        // it anyway would put `/home/dev/proj/inc/a.hpp` into a shared cache under a
        // key every machine computes. Before this outcome existed the two SECTIONs
        // below were one `std::nullopt` and no caller could separate them.
        // `wire` is encoded above, so it is never empty; GCC cannot see that through the
        // copy and read the subscript as a null dereference (#805). `StampGeneration`
        // refuses an empty vector rather than indexing one, which answers that and keeps
        // the SECTION honest if the encoder above ever returns nothing (#649).
        auto const foreign = Testing::StampGeneration(wire, Testing::ForeignGeneration);

        auto const canonical = CanonicalStoredValue(foreign, "/home/dev/proj", "/home/dev/proj/build");
        CHECK(canonical.outcome == CanonicalizationOutcome::ForeignGeneration);
        CHECK(canonical.generation == Testing::ForeignGeneration);
        // Nothing to store: a server has no bytes it may write, which is what makes
        // "store it verbatim" unavailable rather than merely discouraged.
        CHECK(canonical.bytes.empty());
    }

    SECTION("bytes that are not a value at all stay the caller's own policy")
    {
        // The same emptiness the SECTION above states, and here it matters more:
        // `wire.size() - 1` on an empty vector is a size_t UNDERFLOW, so the span
        // would be 2^64-1 bytes long and `CanonicalStoredValue` would read off the
        // end of the world rather than answering `NotACompileValue`. Stated, not
        // assumed, because the encoder is what the whole case is built on.
        REQUIRE_FALSE(wire.empty());
        auto truncated = std::span<std::byte const> { wire.data(), wire.size() - 1 };
        auto const canonical = CanonicalStoredValue(truncated, "/home/dev/proj", "/home/dev/proj/build");
        CHECK(canonical.outcome == CanonicalizationOutcome::NotACompileValue);
        CHECK(canonical.generation == 0);
        CHECK(canonical.bytes.empty());
    }

    SECTION("opaque bytes are not a foreign generation just for starting with one")
    {
        // The regression for the defect the NODE's tests caught, not this file's.
        // Classifying on the leading byte alone made every opaque value foreign --
        // almost none begins with this build's generation -- and the node's cache
        // tier answers `NotACompileValue` by storing the bytes verbatim, a documented
        // policy this layer does not own. So a foreign generation has to be PROVED by
        // the layout behind the byte.
        //
        // `"not-a-value"` is the node's own fixture string, kept verbatim: its
        // leading `n` is no generation this build implements, and the four bytes an
        // object length would
        // occupy read as ~1.87 billion, which the frame cannot supply.
        constexpr std::string_view opaque = "not-a-value";
        auto const bytes = AsBytes(opaque);
        REQUIRE(static_cast<std::uint8_t>(bytes.front()) != CompileValueVersion);

        auto const canonical = CanonicalStoredValue(bytes, "/home/dev/proj", "/home/dev/proj/build");
        CHECK(canonical.outcome == CanonicalizationOutcome::NotACompileValue);
        CHECK(canonical.generation == 0);
    }

    SECTION("an empty value is not a foreign generation")
    {
        // There is no leading byte to have read, so this cannot be a generation
        // claim -- and reporting one would name a generation nobody wrote.
        auto const canonical = CanonicalStoredValue({}, "/home/dev/proj", "/home/dev/proj/build");
        CHECK(canonical.outcome == CanonicalizationOutcome::NotACompileValue);
        CHECK(canonical.generation == 0);
    }
}

TEST_CASE("A generation that moved the framing is refused, not stored verbatim")
{
    // #552, the residual #483 left behind. #483 refuses a foreign generation whose
    // frame still HOLDS TOGETHER, because a parseable layout is positive evidence
    // that these bytes are a stored value. A future generation that moves the
    // FRAMING as well leaves no such evidence: it parses as junk, comes back
    // `NotACompileValue`, and a node's cache tier stores what it cannot decode
    // VERBATIM -- so the producing checkout's absolute paths land under a key every
    // machine computes, which is #229 arriving through the door #483 closed.
    //
    // The tests here could not reach this, and that is why it survived #483: every
    // foreign-generation case above re-stamps a frame THIS build encoded, so the
    // layout always holds and the evidence path always fires. The value below is
    // synthesised instead.
    //
    // The framing bump modelled is the cheapest realistic one -- the frame gains a
    // field, a `u16` flags word directly after the generation byte -- which is
    // squarely what `CompileValueVersion` is allowed to mean. Nothing couples it to
    // an `objkey-v*` bump, so this is an ordinary future event, not a hypothetical.
    auto const futureFramed = [](std::uint8_t generation) {
        std::vector<std::byte> v;
        v.push_back(static_cast<std::byte>(generation));
        v.push_back(std::byte { 0x00 }); // the new field, high byte
        v.push_back(std::byte { 0x07 }); // the new field, low byte
        constexpr std::string_view obj = "OBJECT";
        auto const len = static_cast<std::uint32_t>(obj.size());
        for (auto const shift: { 24U, 16U, 8U, 0U })
            v.push_back(static_cast<std::byte>((len >> shift) & 0xFFU));
        for (char const c: obj)
            v.push_back(static_cast<std::byte>(c));
        for ([[maybe_unused]] auto const i: std::views::iota(0, 4))
            v.push_back(std::byte { 0x00 }); // region count 0
        return v;
    };

    SECTION("the frame does not parse here, which is the whole point")
    {
        // Asserted rather than assumed: if this ever started parsing, the case would
        // be exercising #483's evidence-from-layout path and would say nothing about
        // #552 while staying green.
        auto const decoded = DecodeCompileValue(futureFramed(CompileValueVersion + 1));
        REQUIRE_FALSE(decoded.has_value());
    }

    SECTION("and it is still named as a foreign generation")
    {
        for (auto const bump: { 1, 2, 3 })
        {
            auto const generation = static_cast<std::uint8_t>(CompileValueVersion + bump);
            CAPTURE(generation);
            auto const canonical = CanonicalStoredValue(futureFramed(generation), "/home/dev/proj", "/home/dev/proj/build");
            CHECK(canonical.outcome == CanonicalizationOutcome::ForeignGeneration);
            CHECK(canonical.generation == generation);
            // Nothing to store is what makes "store it verbatim" unavailable to a
            // caller rather than merely discouraged -- the same property #483 relies
            // on, now reached without a parseable layout.
            CHECK(canonical.bytes.empty());
        }
    }
}

TEST_CASE("The reserved generation range is the boundary between a stored value and an opaque blob")
{
    // The contract `MaxCompileValueGeneration` states, tested at both edges rather
    // than in the middle: an off-by-one either way is the difference between
    // reopening #552 and re-committing the defect the node's tests caught, where
    // classifying on the leading byte alone refused EVERY opaque value.
    //
    // These frames deliberately do not parse, so the leading byte is the only thing
    // that can decide the answer.
    auto const unparseable = [](std::uint8_t leading) {
        std::vector<std::byte> v { static_cast<std::byte>(leading) };
        for ([[maybe_unused]] auto const i: std::views::iota(0, 6))
            v.push_back(std::byte { 0xFF }); // a length no frame this short can supply
        return v;
    };

    SECTION("the last reserved byte is a generation")
    {
        auto const canonical =
            CanonicalStoredValue(unparseable(MaxCompileValueGeneration), "/home/dev/proj", "/home/dev/proj/build");
        CHECK(canonical.outcome == CanonicalizationOutcome::ForeignGeneration);
        CHECK(canonical.generation == MaxCompileValueGeneration);
    }

    SECTION("the first byte past it is not")
    {
        auto const canonical =
            CanonicalStoredValue(unparseable(MaxCompileValueGeneration + 1), "/home/dev/proj", "/home/dev/proj/build");
        CHECK(canonical.outcome == CanonicalizationOutcome::NotACompileValue);
        CHECK(canonical.generation == 0);
    }

    SECTION("and neither is any real object file, which is what the range costs")
    {
        // The cost of the range is that an opaque value starting inside it is
        // refused. These are the leading bytes of the formats this cache actually
        // stores, and none is inside it -- so the cost is a fact rather than a hope,
        // and a future widening of the range has to argue with this list.
        struct Row
        {
            std::uint8_t leading;  ///< First byte of the format.
            std::string_view what; ///< Which format, for `INFO`.
        };
        auto const rows = std::vector<Row> {
            { .leading = 0x7F, .what = "ELF" },
            { .leading = 0x4D, .what = "PE/COFF, 'MZ'" },
            { .leading = 0x64, .what = "COFF, x86-64 machine type" },
            { .leading = 0xCE, .what = "Mach-O 32-bit" },
            { .leading = 0xCF, .what = "Mach-O 64-bit" },
            { .leading = 0xFE, .what = "Mach-O universal" },
            { .leading = 0x21, .what = "ar archive, '!'" },
        };
        for (auto const& row: rows)
        {
            INFO(row.what);
            CHECK(row.leading > MaxCompileValueGeneration);
            auto const canonical = CanonicalStoredValue(unparseable(row.leading), "/home/dev/proj", "/home/dev/proj/build");
            CHECK(canonical.outcome == CanonicalizationOutcome::NotACompileValue);
        }
    }

    SECTION("a zero leading byte is not a generation either")
    {
        // Generations are allocated from 1, so 0 names none -- and reporting one
        // would name a generation nobody wrote, which is the argument the
        // empty-value case above makes for the same reason.
        auto const canonical = CanonicalStoredValue(unparseable(0), "/home/dev/proj", "/home/dev/proj/build");
        CHECK(canonical.outcome == CanonicalizationOutcome::NotACompileValue);
        CHECK(canonical.generation == 0);
    }
}

TEST_CASE("Canonicalizing a stored value twice is not a second rewrite")
{
    // A node with an upstream relies on this: it stores canonically and forwards,
    // and the daemon behind it runs the same recipe again.
    CompileValue produced;
    produced.textRegions.push_back(
        TextRegion { .grammar = Grammar::ShowIncludes, .bytes = "Note: including file: /home/dev/proj/inc/a.hpp\n" });

    auto const once = CanonicalStoredValue(EncodeCompileValue(produced), "/home/dev/proj", "/home/dev/proj/build");
    REQUIRE(once.outcome == CanonicalizationOutcome::Canonicalized);
    auto const twice = CanonicalStoredValue(once.bytes, "/home/dev/proj", "/home/dev/proj/build");
    REQUIRE(twice.outcome == CanonicalizationOutcome::Canonicalized);
    CHECK(twice.bytes == once.bytes);
}

// ---------------------------------------------------------------------------
// The canonicalization conformance vector -- what makes `CompileValueVersion` a
// statement about BEHAVIOUR rather than about a byte layout.
// ---------------------------------------------------------------------------

namespace
{

/// What a row claims one side of the transformation does to its text.
///
/// **A row that exercises nothing is byte-identical, inside a digest, to one that
/// does real work** — both just contribute their bytes — so a corpus can grow, read
/// as thorough, and assert progressively less. That is not a flaw in the digest; it
/// is the class of thing a digest structurally cannot check, and this column is what
/// covers it (issue #547).
///
/// It is a declaration rather than a blanket "every row must change something",
/// because two rows here are *deliberately* inert and a guard that has to be waived
/// twice is a guard on its way to becoming decoration: canonicalizing a region that
/// already carries tokens must be a no-op, or canonicalizing twice would be a second
/// rewrite, and the empty region exists to prove the framing survives with no text
/// at all. Saying which it is per side keeps both honest.
enum class RegionEffect : std::uint8_t
{
    Rewrites,  ///< This side must CHANGE the text. A row that stops doing so is inert.
    Preserves, ///< This side must leave the text byte-identical, deliberately.
};

/// One case of the conformance corpus: what a producer captured, the roots it
/// captured it under, and the roots a consumer localizes it back into.
///
/// The roots are `string_view`s rather than a `PathCanon::Layout`, so the whole
/// corpus is a `constexpr` table and adding a case is adding a row. Layouts are
/// built from them at the point of use.
struct ConformanceCase
{
    std::string_view name;               ///< What this row is here to pin.
    std::string_view producerSourceRoot; ///< `<SRCROOT>` on the producing machine.
    std::string_view producerBuildTree;  ///< `<BUILDTREE>` on the producing machine.
    std::string_view consumerSourceRoot; ///< `<SRCROOT>` on the consuming machine.
    std::string_view consumerBuildTree;  ///< `<BUILDTREE>` on the consuming machine.
    /// The prefix the PRODUCER's `/showIncludes` notes carry, i.e. its
    /// `msvc_deps_prefix`. `PathCanon::IncludeNoteMarker` for a machine whose
    /// toolchain speaks English, which is every row that predates #879.
    std::string_view producerMarker { PathCanon::IncludeNoteMarker };
    /// The prefix the CONSUMER's build matches. A row where this differs from
    /// `producerMarker` is two machines in different UI languages sharing a cache,
    /// which is the case #700 introduced and #879 closes.
    std::string_view consumerMarker { PathCanon::IncludeNoteMarker };
    std::string_view text; ///< The captured region, exactly as a driver wrote it.
    // The byte-wide members sit together at the end, which is this tree's layout rule
    // wherever a struct mixes them with wider ones.
    Grammar grammar; ///< Which grammar locates path spans in `text`.
    /// What normalizing the producer's marker must do to `text`. Defaulted to
    /// `Preserves` beside `producerMarker`'s own default, and the pair is the point:
    /// a row that says nothing about markers is CLAIMING to be about something else,
    /// and this column is what holds it to that rather than letting it pass silently.
    RegionEffect storeMarkerEffect { RegionEffect::Preserves };
    RegionEffect producerEffect; ///< What canonicalization must do to the normalized text.
    RegionEffect consumerEffect; ///< What localization must do to the canonical form.
    /// What restoring the consumer's marker must do to the localized text. Its own
    /// column rather than sharing `storeMarkerEffect`, because the two sides are
    /// independent — a value produced in German and replayed in English rewrites on
    /// one side only, and that asymmetry IS #700's peer edge.
    RegionEffect replayMarkerEffect { RegionEffect::Preserves };
};

/// One row driven through the whole stored-value pipeline, stage by stage.
///
/// Both the digest and the per-row effect assertions need these, and they need the
/// SAME ones: a digest taken over one pipeline while the effects are asserted against
/// another is two claims about two things wearing one name. Four stages rather than
/// two since #879, because the marker is a canonical form as much as `<SRCROOT>` is
/// and the launcher's two rewrites are where a fleet agrees about it.
struct PipelineTrace
{
    std::string normalized;             ///< Producer's marker rewritten to the canonical one.
    std::vector<std::byte> storedBytes; ///< What a server holds: the canonical value, framing included.
    std::string canonical;              ///< The stored region's text alone.
    std::string localized;              ///< Paths localized into the consumer's roots.
    std::string replayed;               ///< Canonical marker rewritten to the consumer's own.
};

/// Every extra-output kind this build's decoder accepts, asked OF the decoder.
///
/// Derived for the reason `AcceptedGrammarTags` is: a kind added to the decoder is a
/// generation bump, and the conformance pipeline below carries one file of EVERY kind
/// this answers, so such a kind moves every row's digest rather than shipping under the
/// generation it was not part of.
/// @return The accepted kind bytes, ascending.
[[nodiscard]] std::vector<std::uint8_t> AcceptedExtraOutputKinds()
{
    std::vector<std::uint8_t> accepted;
    for (auto const tag: std::views::iota(0, 256))
    {
        CompileValue probe;
        probe.extraOutputs.push_back(
            ExtraOutput { .kind = static_cast<ExtraOutputKind>(static_cast<std::uint8_t>(tag)), .bytes = {} });
        if (DecodeCompileValue(EncodeCompileValue(probe)).has_value())
            accepted.push_back(static_cast<std::uint8_t>(tag));
    }
    return accepted;
}

/// Run one row through producer-normalize, canonicalize, localize and
/// replay-restore.
/// @param row The corpus row.
/// @return Every stage's output.
[[nodiscard]] PipelineTrace RunConformanceRow(ConformanceCase const& row)
{
    PipelineTrace trace;
    trace.normalized = PathCanon::RewriteIncludeNoteMarker(row.text, row.producerMarker, PathCanon::IncludeNoteMarker);

    CompileValue produced;
    // A real object blob, because the contract includes leaving it untouched.
    produced.objectBlob = { std::byte { 0x7F }, std::byte { 0x45 }, std::byte { 0x4C }, std::byte { 0x46 } };
    produced.textRegions.push_back(TextRegion { .grammar = row.grammar, .bytes = trace.normalized });
    // And one file of every kind the decoder accepts, spelling the producer's source root:
    // the contract leaves it untouched as it leaves the object, and a kind added to the
    // decoder moves the digest, which is what makes it a bump rather than a repin.
    for (auto const kind: AcceptedExtraOutputKinds())
    {
        auto const root = AsBytes(row.producerSourceRoot);
        produced.extraOutputs.push_back(
            ExtraOutput { .kind = static_cast<ExtraOutputKind>(kind), .bytes = { root.begin(), root.end() } });
    }

    auto const canonical = CanonicalStoredValue(EncodeCompileValue(produced), row.producerSourceRoot, row.producerBuildTree);
    REQUIRE(canonical.outcome == CanonicalizationOutcome::Canonicalized);
    trace.storedBytes = canonical.bytes;

    auto const stored = DecodeCompileValue(canonical.bytes);
    REQUIRE(stored.has_value());
    REQUIRE(stored->extraOutputs == produced.extraOutputs);
    REQUIRE(stored->textRegions.size() == 1);
    trace.canonical = stored->textRegions.front().bytes;

    PathCanon::Layout const consumer { .sourceRoot = std::string { row.consumerSourceRoot },
                                       .buildTree = std::string { row.consumerBuildTree } };
    trace.localized = PathCanon::LocalizeRegion(trace.canonical, row.grammar, consumer);
    trace.replayed = PathCanon::RewriteIncludeNoteMarker(trace.localized, PathCanon::IncludeNoteMarker, row.consumerMarker);
    return trace;
}

/// The corpus the stored-value contract is digested over.
///
/// Chosen so that every rule the canonicalization spec actually has moves the
/// digest if it moves: each grammar, both separator styles, a nested build tree, a
/// drive-relative root, a UNC root, a bare root, case folding, a path under neither
/// root (which must survive verbatim), text that already carries tokens (which must
/// be left alone, or canonicalizing twice is a second rewrite), both line endings,
/// a final line without one, and an empty region.
///
/// A row is cheap and a rule nothing covers is invisible here, so err towards
/// adding one. What the corpus must NOT do is depend on the host: every entry point
/// in `PathCanon` derives its conventions from the layout rather than from the
/// running binary, so this digest is the same on Windows, Linux and macOS -- and a
/// change that broke that would make a Windows and a POSIX server disagree about a
/// value they both hold, which is the whole failure this vector exists to catch.
/// The corpus, in the order it is digested.
constexpr std::array ConformanceCorpus {
    ConformanceCase { .name = "posix showIncludes under both roots",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "Note: including file: /home/dev/proj/inc/a.hpp\n"
                              "Note: including file:  /home/dev/proj/build/gen/cfg.hpp\n"
                              "Note: including file: /usr/include/stdio.h\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "windows showIncludes, mixed case, CRLF",
                      .producerSourceRoot = R"(C:\src\Proj)",
                      .producerBuildTree = R"(C:\src\Proj\out)",
                      .consumerSourceRoot = R"(D:\work\proj)",
                      .consumerBuildTree = R"(D:\work\proj\build)",
                      .text = "Note: including file: c:\\SRC\\proj\\inc\\A.hpp\r\n"
                              "Note: including file: C:\\src\\Proj\\out\\gen\\cfg.hpp\r\n"
                              "Note: including file: C:\\Program Files\\MSVC\\include\\vector\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "showIncludes final line with no newline",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "Note: including file: /home/dev/proj/z.h",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "showIncludes already carrying tokens is left alone",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "Note: including file: <SRCROOT>/inc/a.hpp\n"
                              "Note: including file: <BUILDTREE>/gen/cfg.hpp\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Preserves,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "msvc diagnostics, line and column",
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(E:\ci\proj)",
                      .consumerBuildTree = R"(E:\ci\proj\out)",
                      .text = "C:\\src\\proj\\a.cpp(17): warning C4100: unreferenced\r\n"
                              "C:\\src\\proj\\a.cpp(17,9): note: see reference\r\n"
                              "cl : Command line warning D9002\r\n",
                      .grammar = Grammar::MsvcDiagnostics,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "gcc depfile, target, continuations and escaped space",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "/home/dev/proj/build/a.o: /home/dev/proj/a.cpp \\\n"
                              "  /home/dev/proj/inc/a\\ b.hpp \\\n"
                              "  /usr/include/stdio.h\n"
                              "\n"
                              "/home/dev/proj/inc/a\\ b.hpp:\n",
                      .grammar = Grammar::GccDepfile,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "depfile under a drive-relative root",
                      .producerSourceRoot = R"(C:src\proj)",
                      .producerBuildTree = R"(C:src\proj\out)",
                      .consumerSourceRoot = R"(D:\work\proj)",
                      .consumerBuildTree = R"(D:\work\proj\out)",
                      .text = "C:src\\proj\\out\\a.obj: C:src\\proj\\a.cpp\n",
                      .grammar = Grammar::GccDepfile,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "showIncludes under a UNC root",
                      .producerSourceRoot = R"(\\build01\share\proj)",
                      .producerBuildTree = R"(\\build01\share\proj\out)",
                      .consumerSourceRoot = R"(C:\local\proj)",
                      .consumerBuildTree = R"(C:\local\proj\out)",
                      .text = "Note: including file: \\\\build01\\share\\proj\\inc\\a.hpp\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "a bare root produces, and a bare root consumes",
                      // A bare root IS its own trailing separator, which is the
                      // whole of issue #547 on both sides at once: the producer
                      // matched nothing (so the value kept absolute paths) and
                      // the consumer emitted `//inc/a.hpp`.
                      //
                      // This row is why the `RegionEffect` columns exist. It was
                      // added for #483 with a comment claiming it covered both
                      // sides, and it covered NEITHER -- with nothing
                      // canonicalized there was no token, so localization had
                      // nothing to localize. A digest cannot tell that from a row
                      // doing real work; both just contribute bytes. The columns
                      // below are the assertion the digest structurally cannot
                      // make.
                      .producerSourceRoot = "/",
                      .producerBuildTree = "/build",
                      .consumerSourceRoot = "/",
                      .consumerBuildTree = "/out",
                      .text = "Note: including file: /inc/a.hpp\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "a bare drive root produces, and a bare drive root consumes",
                      // The Windows half of the row above. It was absent from the
                      // corpus in ANY form -- not inert, missing -- so neither the
                      // inertness check nor the one-sided-variation check would
                      // have found it on its own. Only enumerating every shape
                      // against both sides did.
                      .producerSourceRoot = R"(C:\)",
                      .producerBuildTree = R"(C:\out)",
                      .consumerSourceRoot = R"(D:\)",
                      .consumerBuildTree = R"(D:\out)",
                      .text = R"(Note: including file: C:\inc\a.hpp)"
                              "\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "an untrimmed root produces, and an untrimmed root consumes",
                      // The other shape that ends in a separator, and the one the
                      // bare-root fix claimed in a comment to have picked up on the
                      // way past. A claim in a comment is not coverage, so it gets a
                      // row -- and the row pays for itself, because the claim was
                      // half true: untrimmed roots now MATCH, and until `RootDepth`
                      // the trailing byte also made the build tree beat the source
                      // root on length alone. Both roots untrimmed on both sides, and
                      // the second line sits under the build tree so the tie-break is
                      // what decides it.
                      //
                      // `RootReconciler` trims these, so only a client that does not
                      // reaches here -- which the daemon and the node are, taking the
                      // roots straight off a STORE frame.
                      .producerSourceRoot = "/home/dev/proj/",
                      .producerBuildTree = "/home/dev/proj/build/",
                      .consumerSourceRoot = R"(C:\work\proj\)",
                      .consumerBuildTree = R"(C:\work\proj\out\)",
                      .text = "Note: including file: /home/dev/proj/inc/a.hpp\n"
                              "Note: including file: /home/dev/proj/build/gen/cfg.hpp\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "a drive-relative root consumes",
                      // The mirror of the drive-relative PRODUCER row above. It
                      // passes, and it is here for that reason: nothing
                      // distinguished it from the bare roots before it was run, so
                      // a row documenting a shape as sound is worth as much as one
                      // that catches a defect. "We checked once by hand" is not
                      // coverage.
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(C:src\proj)",
                      .consumerBuildTree = R"(C:src\proj\out)",
                      .text = R"(Note: including file: C:\src\proj\inc\a.hpp)"
                              "\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "a UNC root consumes",
                      // The mirror of the UNC PRODUCER row above, and here for the
                      // same reason. It also pins the one shape where a leading
                      // double separator is CORRECT, so a future "collapse the
                      // double separator" fix cannot quietly break it.
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(\\host\share\proj)",
                      .consumerBuildTree = R"(\\host\share\proj\out)",
                      .text = R"(Note: including file: C:\src\proj\inc\a.hpp)"
                              "\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "a bare drive root consumes",
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(D:\)",
                      .consumerBuildTree = R"(D:\out)",
                      .text = "Note: including file: C:\\src\\proj\\inc\\a.hpp\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "a localized producer normalizes its marker, and an English consumer matches it",
                      // #879's first half, and the shape #229 records. Before the
                      // marker was a canonical form the grammar found no note here at
                      // all, so the region was stored with `/home/dev/proj` still in
                      // it and every consumer replayed the producing checkout.
                      //
                      // The consumer is deliberately ENGLISH rather than a mirror of
                      // the producer: that is #700's peer edge, where a machine
                      // setting PACE_MSVC_DEPS_PREFIX made previously-healthy
                      // differently-localized peers under-rebuild. Both marker
                      // columns are asserted, so a row that stopped rewriting on
                      // EITHER side is a failure and not a quieter pass.
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .producerMarker = "Hinweis: Einlesen der Datei:",
                      .text = "Hinweis: Einlesen der Datei: /home/dev/proj/inc/a.hpp\r\n"
                              "Hinweis: Einlesen der Datei: /usr/include/stdio.h\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .storeMarkerEffect = RegionEffect::Rewrites,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites,
                      .replayMarkerEffect = RegionEffect::Preserves },
    ConformanceCase { .name = "an English producer's value replays under a localized consumer's marker",
                      // The mirror, and it is not decoration: the two rewrites are
                      // separate calls in separate binaries -- the store side runs
                      // before the value leaves the launcher, the replay side after
                      // the stale-hit guard -- so a fix to one says nothing about the
                      // other. Without this row `replayMarkerEffect` would be
                      // `Preserves` everywhere and could never fail.
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(D:\work\proj)",
                      .consumerBuildTree = R"(D:\work\proj\build)",
                      .consumerMarker = "Hinweis: Einlesen der Datei:",
                      .text = "Note: including file: C:\\src\\proj\\inc\\a.hpp\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .storeMarkerEffect = RegionEffect::Preserves,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites,
                      .replayMarkerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "a depth-indented note canonicalizes, and its depth survives",
                      // What `cl` actually emits, measured rather than assumed
                      // (#1270): the marker sits at COLUMN ZERO on every note and the
                      // inclusion depth is a run of blanks BETWEEN the marker and the
                      // path, one per level. So depth lands inside the blank run the
                      // path grammar already skips, and it survives a round trip
                      // without the recognition rule knowing it exists.
                      //
                      // #891 read the shape the other way round and widened the rule
                      // to skip blanks BEFORE the marker, which no driver emits; the
                      // row that pinned that is the one this replaces. The line below
                      // it -- blanks in FRONT of the marker -- is the refusal that
                      // replaced it, and the two are deliberately adjacent.
                      //
                      // The first line is at depth zero deliberately -- the control,
                      // in the same region as the thing it controls, so "recognise a
                      // depth-indented note" and "recognise a note at all" cannot be
                      // one passing assertion. All three must rewrite, and the blanks
                      // between marker and path must come through untouched.
                      .producerSourceRoot = R"(C:\ci\deep\src)",
                      .producerBuildTree = R"(C:\ci\deep\build)",
                      .consumerSourceRoot = R"(D:\project)",
                      .consumerBuildTree = R"(D:\project\build)",
                      .text = "Note: including file: "
                              R"(C:\ci\deep\src\a.h)"
                              "\r\n"
                              "Note: including file:  "
                              R"(C:\ci\deep\src\b.h)"
                              "\r\n"
                              "Note: including file:      "
                              R"(C:\ci\deep\build\gen\cfg.h)"
                              "\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .storeMarkerEffect = RegionEffect::Preserves,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites,
                      .replayMarkerEffect = RegionEffect::Preserves },
    ConformanceCase { .name = "a line with blanks in front of the marker is not a note",
                      // The other half of the anchor, and the one #891 gave away
                      // (#1270). Nothing may precede the marker, blanks included --
                      // measured, no MSVC-family driver puts a note anywhere but
                      // column zero, so this admits no real note and costs nothing.
                      //
                      // What it buys is the launcher's side of the same rule, where
                      // `SplitIncludeNotes` runs over preprocessed SOURCE: an
                      // indented raw string literal whose continuation line begins
                      // with the marker is the ordinary shape of a C++ line inside a
                      // function, and under the widened rule it was DELETED from the
                      // bytes the cache key is hashed over. Two revisions differing
                      // only there keyed identically and the second was served the
                      // first's object.
                      //
                      // Preserves on every side, and that is the assertion rather
                      // than the absence of one: the path lies under the producer's
                      // source root, so a grammar that matched would canonicalize it
                      // and this row would fail on `producerEffect` rather than
                      // quietly not firing.
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "  Note: including file: /home/dev/proj/inc/a.hpp\n"
                              "\tNote: including file: /home/dev/proj/inc/b.hpp\n",
                      .grammar = Grammar::ShowIncludes,
                      .storeMarkerEffect = RegionEffect::Preserves,
                      .producerEffect = RegionEffect::Preserves,
                      .consumerEffect = RegionEffect::Preserves,
                      .replayMarkerEffect = RegionEffect::Preserves },
    ConformanceCase { .name = "a diagnostic quoting the marker mid-line is not a note",
                      // The anchor, on the side that matters. Both regions a launcher
                      // stores are tagged `ShowIncludes` and one of them is the
                      // DIAGNOSTIC stream, so a marker rule matching anywhere in a
                      // line would rewrite a path a compiler merely quoted -- and on
                      // the launcher's side of the same rule it would delete an
                      // ordinary source line from the bytes the key is hashed over.
                      //
                      // Preserves on every side, and that is the assertion: the path
                      // in it lies under the producer's source root, so a grammar
                      // that matched would canonicalize it and this row would fail on
                      // `producerEffect` rather than merely not fire.
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "warning: the string \"Note: including file: /home/dev/proj/inc/a.hpp\" is unused\n",
                      .grammar = Grammar::ShowIncludes,
                      .storeMarkerEffect = RegionEffect::Preserves,
                      .producerEffect = RegionEffect::Preserves,
                      .consumerEffect = RegionEffect::Preserves,
                      .replayMarkerEffect = RegionEffect::Preserves },
    ConformanceCase { .name = "empty region",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "",
                      .grammar = Grammar::MsvcDiagnostics,
                      .producerEffect = RegionEffect::Preserves,
                      .consumerEffect = RegionEffect::Preserves },
    // #202: GCC/Clang diagnostics. A replayed warning used to name the checkout
    // that stored it, because stderr was tagged `ShowIncludes` -- a grammar that
    // cannot see a diagnostic's path -- so nothing was ever rewritten.
    ConformanceCase { .name = "gcc diagnostic under the source root",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "/home/dev/proj/src/a.cpp:12:5: warning: unused variable 'x'\n",
                      .grammar = Grammar::GccDiagnostics,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    // The include chain: its header and its indented continuations, both anchored.
    ConformanceCase { .name = "gcc include chain, header and continuation",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "In file included from /home/dev/proj/inc/a.hpp:3,\n"
                              "                 from /home/dev/proj/src/a.cpp:1:\n"
                              "/home/dev/proj/build/gen/cfg.hpp:9:1: note: expanded here\n",
                      .grammar = Grammar::GccDiagnostics,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    // A path OUTSIDE both roots is left standing, as every other grammar leaves it.
    ConformanceCase { .name = "gcc diagnostic in a toolchain header is untouched",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "/usr/include/c++/16/vector:120:7: note: candidate\n",
                      .grammar = Grammar::GccDiagnostics,
                      .producerEffect = RegionEffect::Preserves,
                      .consumerEffect = RegionEffect::Preserves },
    // Generation 6: the MSVC family's streams carry notes AND diagnostics, one tag for both.
    // Every line language `cl` writes on one stream, in the order it writes them: the echoed
    // source name, a note, a header warning, an error, its `note:` continuation, a TU-level
    // warning, a toolchain warning (outside both roots, so untouched) and a command-line
    // warning with no location at all.
    ConformanceCase { .name = "msvc stream: notes, warnings, an error and its note",
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(E:\ci\proj)",
                      .consumerBuildTree = R"(E:\ci\proj\out)",
                      .text = "a.cpp\r\n"
                              "Note: including file: C:\\src\\proj\\inc\\probe.h\r\n"
                              "C:\\src\\proj\\inc\\probe.h(4): warning C4100: 'x': unreferenced parameter\r\n"
                              "C:\\src\\proj\\a.cpp(9,5): error C2065: 'y': undeclared identifier\r\n"
                              "C:\\src\\proj\\a.cpp(3): note: see declaration of 'f'\r\n"
                              "C:\\src\\proj\\a.cpp(2): warning C4101: 'z': unreferenced local variable\r\n"
                              "C:\\Program Files (x86)\\MSVC\\include\\vector(10): warning C4996: 'q'\r\n"
                              "cl : Command line warning D9002 : ignoring unknown option '/foo'\r\n",
                      .grammar = Grammar::MsvcStream,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    // clang-cl writes `<path>(line,col): warning: ...` with no code, a GCC-style include chain
    // in front of a header's diagnostic, and an indented `N | source` caret echo -- all on the
    // MSVC stream, as measured with VS 18's clang-cl.
    ConformanceCase { .name = "msvc stream: clang-cl's diagnostic shape",
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(E:\ci\proj)",
                      .consumerBuildTree = R"(E:\ci\proj\out)",
                      .text =
                          "In file included from C:\\src\\proj\\a.cpp:1:\r\n"
                          "C:\\src\\proj\\inc/probe.h(3,29): warning: unused parameter 'x' [-Wunused-parameter]\r\n"
                          "    3 | inline int unused_param(int x) { return 0; }\r\n"
                          "      |                             ^\r\n"
                          "C:\\src\\proj\\out\\gen\\cfg.h(2,3): note: 'old' has been explicitly marked deprecated here\r\n",
                      .grammar = Grammar::MsvcStream,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    // `/diagnostics:caret` puts SOURCE on the stream: the head is rewritten, the echoed line
    // and its caret are not, even where the source quotes an in-root path and a location.
    ConformanceCase { .name = "msvc stream: a caret source echo is left alone",
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(E:\ci\proj)",
                      .consumerBuildTree = R"(E:\ci\proj\out)",
                      .text = "C:\\src\\proj\\a.cpp(3,20): warning C4100: 'x': unreferenced parameter\r\n"
                              "    Log(\"C:\\src\\proj\\a.h(3): \");\r\n"
                              "                   ^\r\n"
                              "C:\\src\\proj\\a.h(see Frob()): the header this reads\r\n",
                      .grammar = Grammar::MsvcStream,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    // #1593: a span is `..`-collapsed before it meets the roots, so a header reached through the
    // build tree canonicalizes under the source root -- and replays correctly into a consumer whose
    // build tree is NOT under its source root, where `<BUILDTREE>/../inc` would name nothing.
    ConformanceCase { .name = "a dot-dot span canonicalizes under the root it collapses into",
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(E:\ci\proj)",
                      .consumerBuildTree = R"(E:\ci\build-x64)",
                      .text = "Note: including file: C:\\src\\proj\\out\\..\\inc\\a.hpp\r\n"
                              "C:\\src\\proj\\out\\..\\inc\\a.hpp(3): warning C4100: 'x'\r\n",
                      .grammar = Grammar::MsvcStream,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    ConformanceCase { .name = "a depfile dot-dot dependency canonicalizes collapsed",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/out",
                      .text = "/home/dev/proj/build/u.o: /home/dev/proj/build/../inc/a.hpp \\\n"
                              " /home/dev/proj/src/./b.hpp\n",
                      .grammar = Grammar::GccDepfile,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    // A span that climbs OUT of every root once collapsed is stored as that collapsed absolute
    // spelling: matched as written it was `<SRCROOT>/../third/x.h`, a token that resolves against
    // the CONSUMER's root depth and so names a different file there (Job 2 review, I1).
    ConformanceCase { .name = "a dot-dot span that leaves every root is stored collapsed and absolute",
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(E:\ci\proj)",
                      .consumerBuildTree = R"(E:\ci\proj\out)",
                      .text = "Note: including file: C:\\src\\proj\\..\\third\\x.h\r\n"
                              "Note: including file: C:\\elsewhere\\a\\..\\x.h\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      // Stored as the collapsed absolute spelling, which carries no token: the
                      // consumer localizes nothing, and replays the file the producer read.
                      .consumerEffect = RegionEffect::Preserves },
    // A UNC share is one root: a span climbing out of a checkout on a share stops AT the share,
    // where Windows resolves it, never at the host (Job 2 review, M3).
    ConformanceCase { .name = "a dot-dot span on a UNC share is never ascended past the share",
                      .producerSourceRoot = R"(\\build\share\proj)",
                      .producerBuildTree = R"(\\build\share\proj\out)",
                      .consumerSourceRoot = R"(\\ci\share\proj)",
                      .consumerBuildTree = R"(\\ci\share\proj\out)",
                      .text = "Note: including file: \\\\build\\share\\proj\\..\\..\\x.h\r\n"
                              "Note: including file: \\\\build\\share\\proj\\out\\..\\inc\\a.hpp\r\n",
                      .grammar = Grammar::ShowIncludes,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    // The `#pragma message(__FILE__ "(" STR(__LINE__) ") : ...")` idiom's spaced head, which direct
    // mode shares across checkouts (Job 2 review, I2), and clang-cl's GCC-format head under
    // `-fdiagnostics-format=clang` (M4) -- both on the MSVC family's one stream.
    ConformanceCase { .name = "msvc stream: the pragma-message head and clang-cl's GCC-format head",
                      .producerSourceRoot = R"(C:\src\proj)",
                      .producerBuildTree = R"(C:\src\proj\out)",
                      .consumerSourceRoot = R"(E:\ci\proj)",
                      .consumerBuildTree = R"(E:\ci\proj\out)",
                      .text = "C:\\src\\proj\\inc\\probe.h(12) : warning: TODO fix this\r\n"
                              "C:\\src\\proj\\inc\\probe.h:3:29: warning: unused parameter 'x'\r\n",
                      .grammar = Grammar::MsvcStream,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
    // clang-cl runs on POSIX too, so the grammar must hold under a POSIX layout.
    ConformanceCase { .name = "msvc stream under a posix layout",
                      .producerSourceRoot = "/home/dev/proj",
                      .producerBuildTree = "/home/dev/proj/build",
                      .consumerSourceRoot = "/srv/ci/checkout",
                      .consumerBuildTree = "/srv/ci/checkout/out",
                      .text = "Note: including file: /home/dev/proj/inc/a.hpp\n"
                              "/home/dev/proj/inc/a.hpp(7,3): warning: unused variable 'v' [-Wunused-variable]\n",
                      .grammar = Grammar::MsvcStream,
                      .producerEffect = RegionEffect::Rewrites,
                      .consumerEffect = RegionEffect::Rewrites },
};

/// One generation of the stored-value contract: the `CompileValueVersion` it was
/// written under, and the digest the corpus above produces under it.
///
/// The table is what makes the version byte a claim about behaviour. Change how a
/// path span is found or rewritten, or how a value is framed, and the live digest
/// stops matching this generation's row -- the only way back to green is to bump
/// `CompileValueVersion` and add a row, which is exactly what a mixed-version fleet
/// needs to happen. A digest alone would not do it: the behaviour and the golden
/// value are one edit two hunks apart, so moving both leaves the suite green and
/// every server still calling itself generation N. Pairing the digest with the
/// version is what closes that.
///
/// A retired row's digest is a DATED RECORD and not a second guard, which is worth
/// saying out loud because the obvious reading is the wrong one. It describes the
/// corpus as that generation met it -- this table's first retirement added three
/// rows in the same commit, so `be1728...` no longer describes anything the live
/// corpus can produce. And the live digest could not reproduce a retired one even
/// if the corpus had stood still: `ConformanceDigest` frames `canonical.bytes`,
/// whose FIRST BYTE is `CompileValueVersion`, so comparing across generations is
/// unequal by construction. What catches a bump being put back is structural and
/// lives in the case below.
/// A generation of the stored-value contract, keyed on its `CompileValueVersion`.
///
/// The shape and its guards are shared with the key space's schema-tag table through
/// `<tests/RetiredGenerations.hpp>` (#548). The two tables assert DIFFERENTLY and the
/// header says why: a retired digest is only re-derivable while the digested inputs
/// are frozen, and this corpus grows.
using StoredValueGeneration = Pace::Testing::Generation<std::uint8_t>;

/// Every generation of the stored-value contract this build knows about.
///
/// The live one is LAST and that ordering is load-bearing -- see the case below.
/// @return The table, newest last.
constexpr std::array StoredValueGenerations {
    // Generation 1 is RETIRED (#547): a bare root canonicalized nothing on the
    // producer side and doubled its separator on the consumer side.
    StoredValueGeneration { .key = 1, .digest = "be1728170060f3f786faa7084585a7035385b9a6ab888cb386bbb63c89c72f5c" },
    // Generation 2 is RETIRED (#879, #891): `Grammar::ShowIncludes` matched only the
    // literal English marker, so a localized `cl` canonicalized to nothing and its
    // regions kept the producing checkout's absolute paths. #891 rode along on a
    // reading of `cl`'s indentation that generation 5 reverses.
    StoredValueGeneration { .key = 2, .digest = "04e18f13a5e1004d23f5f6b738609ff17d3d23a44b0bd39437084df531727af4" },
    // Generation 3 is RETIRED (#202): stderr was tagged `Grammar::ShowIncludes`, a
    // grammar that cannot see a diagnostic's path, so a replayed warning named the
    // checkout that STORED it -- on a machine with several checkouts, a path that
    // resolves to a different tree at a different revision, so the line number
    // lands on unrelated code.
    StoredValueGeneration { .key = 3, .digest = "01678295e5663e51cda388e8334ed57e01ab9326b8b2754811b53afd8ed9a90e" },
    // Generation 4 is RETIRED (#1270): `Grammar::ShowIncludes` skipped blanks in front
    // of the marker, which is a shape no MSVC-family driver emits -- measured on both
    // installed toolsets and on clang-cl, the marker is at column zero and the
    // inclusion depth is blanks BETWEEN marker and path. What the widening admitted
    // instead was an indented line that merely begins with the marker, which a
    // diagnostic region can carry and preprocessed source routinely does.
    StoredValueGeneration { .key = 4, .digest = "53089e7f32b6881cb354df3af4850c75f7fee50fed240c7ca5eaf3b448597edf" },
    // Generation 5 is RETIRED: the MSVC family's two console streams were tagged
    // `Grammar::ShowIncludes`, which rewrites note lines only, so every warning, error and
    // `note:` a hit replayed named the checkout that STORED it. Generation 6 tags them
    // `Grammar::MsvcStream`, notes AND diagnostics, and collapses `..` out of a span before
    // matching the roots (#1593).
    StoredValueGeneration { .key = 5, .digest = "97d625c0408e91238872947738821f167c69baf82a22b348ff09b8ddc225461f" },
    // Generation 6 is RETIRED (Job 2 review): a span leaving every root was matched as it was
    // written, so `<SRCROOT>/../third/x.h` resolved against the CONSUMER's root depth; the
    // `) : ` head and clang-cl's GCC-format head were not read; and a UNC collapse climbed past
    // the share. It never left the branch that introduced it, and is retired anyway.
    StoredValueGeneration { .key = 6, .digest = "648044ebb1e95a4ce9dc085b542ba818ab03426685595d8bfa726af8a6f4e60c" },
    // Generation 7 is RETIRED (#1796): a value carried the object alone, so a compile that
    // writes gcov's notes beside it could not be cached. Generation 8 frames `extraOutputs`
    // between the object and the regions; no text rewrites differently.
    StoredValueGeneration { .key = 7, .digest = "d0d9b6a4bd49f2578c3bc23d12cb5c0355c441a54b4b740f013be91e71cf87ae" },
    // Generation 8 is RETIRED (#1796): its decoder knew gcov's notes as the only extra-output
    // kind. Generation 9 adds a clang module interface unit's BMI; the framing and every text
    // rewrite are generation 8's.
    StoredValueGeneration { .key = 8, .digest = "70e75a542ece16a334af4cc2f7db35312499ad52a0936463ee1a2de0c6acea7a" },
    StoredValueGeneration { .key = 9, .digest = "9f1be3234c70b6d626a814166e0e0abcb3e02940233cfb156fe76fed5bec0da5" },
};

/// One corpus row's own contribution to a generation's conformance digest.
///
/// The aggregate digest is a FOLD, and a fold destroys precisely what
/// [#583](https://github.com/LASTRADA-Software/pace/issues/583) needs: it
/// answers *the contract's behaviour moved* and cannot answer WHICH rows moved, so it
/// cannot check the one claim a bump actually makes.
struct RowDigest
{
    std::string_view row;    ///< The `ConformanceCase::name` this covers.
    std::string_view digest; ///< That row's covered stages, digested alone.
};

/// Generation 4's rows, frozen as this build produces them.
///
/// **The freeze starts HERE and does not run backwards.** Generations 1 to 3 keep
/// only their aggregate digest and stay DATED RECORDS, for a reason worth stating
/// rather than leaving as an omission: re-deriving one means running THAT
/// generation's behaviour, which is gone, and running today's behaviour over its
/// corpus yields a confident number that is neither its digest nor anything a reader
/// can interpret -- worse than no number, because it would look like a re-derivation.
/// Recovering them needs old trees built, which is not what this mechanism is for.
constexpr std::array Generation4Rows {
    RowDigest { .row = "posix showIncludes under both roots",
                .digest = "14df5a11169bc099b908969bfa598dbd1bd5af12f4042fa66d3fa8c7ce239c09" },
    RowDigest { .row = "windows showIncludes, mixed case, CRLF",
                .digest = "9d6cb862c0a9f2eb9d51d2336fcea8b6734073fed8bf7850fd3be41646847026" },
    RowDigest { .row = "showIncludes final line with no newline",
                .digest = "0d6e5bab4b4ea85cd1225b1591e0a325c313a1b06dfc75dd30564bb9b78f79d5" },
    RowDigest { .row = "showIncludes already carrying tokens is left alone",
                .digest = "e3cfd9ba878c360606dfbdb5ee25cece0268dd048034d35631b863c25fd5ba0f" },
    RowDigest { .row = "msvc diagnostics, line and column",
                .digest = "39f4621416681297a2d93a856cea4b53a7af0b23409995fcc8d00b3f15351e2e" },
    RowDigest { .row = "gcc depfile, target, continuations and escaped space",
                .digest = "7f982a9fdc5f6c1d0478f370f9726f08bd823a28d6f31baf8fd04ec66c84a222" },
    RowDigest { .row = "depfile under a drive-relative root",
                .digest = "106c4c40b209bc9a686c7cfd3d7baf79df4f236d229ea688dc5e7a8665639c83" },
    RowDigest { .row = "showIncludes under a UNC root",
                .digest = "acfd322dbf79226e1090352581d7d5964f6a5dde5aa5767a7b10edc41fbde8cb" },
    RowDigest { .row = "a bare root produces, and a bare root consumes",
                .digest = "4b4691413029e66261df20c6075e1d6e3cd4612d4943015450ceda30f1435e61" },
    // This digest and "a bare drive root consumes" below are EQUAL, and that is the
    // canonicalization working rather than a redundant row. The two differ only on the
    // PRODUCER side -- a bare `C:\` root against a nested `C:\src\proj` one -- and
    // erasing exactly that difference is what the stored form is for, so identical
    // stored bytes is the property this cache exists to have. They are not
    // interchangeable: a defect in the bare-drive-root producer path moves this row
    // and leaves the other standing, which is the whole reason both are here. Equal
    // today is not redundant.
    RowDigest { .row = "a bare drive root produces, and a bare drive root consumes",
                .digest = "62f9934c4822d8bd526b0e24bb8697b1c13226f734e28aed21c90a64c08e47ae" },
    RowDigest { .row = "an untrimmed root produces, and an untrimmed root consumes",
                .digest = "e6b6b9c572cf0ebe03bbbf9cd0635b42941308e584f8b4cc6a47b4ef8acb3311" },
    RowDigest { .row = "a drive-relative root consumes",
                .digest = "763f779e22bcdb69025f0c75c43e3f3dcb3ca9516cfa72845bdbfd42be175b0d" },
    RowDigest { .row = "a UNC root consumes", .digest = "1f4cbb8b5b91b84a0470524f64c959e4929679ba3e5c24e7bc2f7cfaee981713" },
    RowDigest { .row = "a bare drive root consumes",
                .digest = "62f9934c4822d8bd526b0e24bb8697b1c13226f734e28aed21c90a64c08e47ae" },
    RowDigest { .row = "a localized producer normalizes its marker, and an English consumer matches it",
                .digest = "7fc2e9b7e11fc499187b98cd570200b2ff1244bb3b68610df8e779738a68daf9" },
    RowDigest { .row = "an English producer's value replays under a localized consumer's marker",
                .digest = "920b678d7d302237bbac8322218492f3bb5914c003b4311fce054ce0adf08968" },
    RowDigest { .row = "an indented note canonicalizes, and its depth survives",
                .digest = "697f9fdbcfb486cc563d9c5919ea4714e60b1e5b56abca9faaba092dd22b4344" },
    RowDigest { .row = "a diagnostic quoting the marker mid-line is not a note",
                .digest = "d41d57eafffe2a9a78b4ca327db1c822a55bef0ae56434677f1f8ccf31e2a1ce" },
    RowDigest { .row = "empty region", .digest = "ff7acbd998d5e32f2ba3a47c779137140e018b16b2a9875b6d4945b86975469b" },
    RowDigest { .row = "gcc diagnostic under the source root",
                .digest = "e6bbb746df126c4529546cc65c85e61c1b8676e11b9b05269c201fa7ee5dbc05" },
    RowDigest { .row = "gcc include chain, header and continuation",
                .digest = "b11f9576be6f2394a2aa132c633cf62ab15bf72c4899d508b1c9f9cfa71e3361" },
    RowDigest { .row = "gcc diagnostic in a toolchain header is untouched",
                .digest = "28a4d31422770fbb7a6a0926830fb4006cfaba358a0b62524684e68d2c974bfa" },
};

/// A generation whose per-row output this build has frozen.
struct FrozenGeneration
{
    std::span<RowDigest const> rows; ///< Its rows, one per corpus row.
    std::uint8_t generation;         ///< The `CompileValueVersion` they were taken under.
};

/// Generation 5's rows, frozen as this build produces them.
///
/// Every row moved between 4 and 5, and that is the mechanism working rather than a
/// pasted list: `AppendCoveredStages` digests `trace.storedBytes`, whose LEADING BYTE
/// is `CompileValueVersion`, so a bump moves every row's digest by construction. The
/// per-row table is still worth what #583 says it is -- it answers WHICH rows moved
/// *within* a generation, which is the check that fires when somebody changes
/// behaviour without bumping. What it cannot do is name the behavioural subset of a
/// bump, and pretending otherwise by hand-pruning the claim would make the bump row a
/// second source of truth that nothing checks.
///
/// That is [#1568](https://github.com/LASTRADA-Software/pace/issues/1568), and it
/// has a DEADLINE rather than a backlog slot: repairing it means re-deriving
/// `Generation4Rows` under a material layout that excludes the version byte, which can
/// only be done while generation 4 is still the generation this build implements. After
/// generation 5 ships, gen 4's rows are a dated record no tree can reproduce.
constexpr std::array Generation5Rows {
    RowDigest { .row = "posix showIncludes under both roots",
                .digest = "81bf9b03d8bd0d796c1901fa8af5bd6f1276d05fd560b314755d0fc3b97a0b20" },
    RowDigest { .row = "windows showIncludes, mixed case, CRLF",
                .digest = "0420c827575855d2fe1f4a31fb50eaaf0ef7da1799cada1e2409b0c404cf56e3" },
    RowDigest { .row = "showIncludes final line with no newline",
                .digest = "43cfec256b8dfec8930a2ef5762e8049b8ed5bc0db383ea04b3712d48bddce33" },
    RowDigest { .row = "showIncludes already carrying tokens is left alone",
                .digest = "fd84adab3c8c18c6f723a0df106df3e3a6b218357cc8d935d33771d2e8a7d170" },
    RowDigest { .row = "msvc diagnostics, line and column",
                .digest = "b474fc42ab723dce1b6b77c49ed1d76f2d43d9c9a575abcb108041ad89127ab5" },
    RowDigest { .row = "gcc depfile, target, continuations and escaped space",
                .digest = "16eef7eb739934c69725706f7024157d746c140cfd255c3016a8a2315f36d363" },
    RowDigest { .row = "depfile under a drive-relative root",
                .digest = "262878f8a1ba0309a12cb684451a4f0d1dc1267c4904b8f53073b722abe41426" },
    RowDigest { .row = "showIncludes under a UNC root",
                .digest = "080dacf5ae25e18d006a4edc5333f68166d787ae1777e581ce103b18e8868722" },
    RowDigest { .row = "a bare root produces, and a bare root consumes",
                .digest = "49e09e9594dc4a9f21c411b2cbb2784e21f51f71b4c5e7ebb70ca32db86cf02d" },
    // Equal to "a bare drive root consumes" below, exactly as generation 4's pair was:
    // the two differ only on the PRODUCER side and erasing that difference is what the
    // stored form is for. Equal is the property, not a redundancy.
    RowDigest { .row = "a bare drive root produces, and a bare drive root consumes",
                .digest = "aa7ccd3574424a67ca573df097783af517f521393c5f6b7a86023fbb3e9c6712" },
    RowDigest { .row = "an untrimmed root produces, and an untrimmed root consumes",
                .digest = "697959941d1277a48d2bcb7f72e04fd1c9d409f1fb6f6c0828640c68d4ae2b11" },
    RowDigest { .row = "a drive-relative root consumes",
                .digest = "d890f929423c68407ae020beb7395c0cae90a5e20e2c7be64adb31a43a94a92a" },
    RowDigest { .row = "a UNC root consumes", .digest = "3a9aca2833342d0bf4c13e372ceb6c457acd68037806d229c6dfea12c1c7da76" },
    RowDigest { .row = "a bare drive root consumes",
                .digest = "aa7ccd3574424a67ca573df097783af517f521393c5f6b7a86023fbb3e9c6712" },
    RowDigest { .row = "a localized producer normalizes its marker, and an English consumer matches it",
                .digest = "587ba1be3ded23bf6a4438b7ec2df139ee10715327da4575904c3ef3aeee8dcc" },
    RowDigest { .row = "an English producer's value replays under a localized consumer's marker",
                .digest = "1393bb0a0b84eb43895efe5c17ff66b6b5f8f38dbf03e17885dd638f5479333b" },
    RowDigest { .row = "a depth-indented note canonicalizes, and its depth survives",
                .digest = "4db0c0f1644ea4af201799cc9344970efc9c56901564291ea0ea90d13cf53178" },
    RowDigest { .row = "a line with blanks in front of the marker is not a note",
                .digest = "5acdf856344c9f87cc1132bfed7d989a36f5c2782b0952afa234b2ebced09876" },
    RowDigest { .row = "a diagnostic quoting the marker mid-line is not a note",
                .digest = "093ea6bd10185861be037a4a70d31fdd414a07b1baa6b170bc146b58e8aaa997" },
    RowDigest { .row = "empty region", .digest = "707d8dfda2e82419a5065aa39a5032ca63e3578adae7b206016c6ec84bb31dee" },
    RowDigest { .row = "gcc diagnostic under the source root",
                .digest = "841a6b57b3708e2b528eadf914e438621239c7267cd957275305dbdf1ec3df45" },
    RowDigest { .row = "gcc include chain, header and continuation",
                .digest = "b2e937e4fbb30a9fb5ee0ac18f8ba023007f1b752de0358cbc4408af50fe79a5" },
    RowDigest { .row = "gcc diagnostic in a toolchain header is untouched",
                .digest = "16fe82ed9c6251e1bcbd244378e69d4fb03670b65d489e180bb4415f24517fcc" },
};

/// Generation 6's rows, frozen as this build produces them.
constexpr std::array Generation6Rows {
    RowDigest { .row = "posix showIncludes under both roots",
                .digest = "04084ef0cad5f146d918ca37fc7ffcfbb8128beb57ef94692221baab0a047b34" },
    RowDigest { .row = "windows showIncludes, mixed case, CRLF",
                .digest = "a0d45d85a3f67faa43e671d6ddf13af5e293ba5726469645861c307f2f707d92" },
    RowDigest { .row = "showIncludes final line with no newline",
                .digest = "52c69b7c7c402954ba13832a22c963d854f22f72e2b81c38e63e9b63388c320c" },
    RowDigest { .row = "showIncludes already carrying tokens is left alone",
                .digest = "91478d116bdeae202dc6917ec44ec6a7886f2c14c441a5576caa36cb46dc9dde" },
    RowDigest { .row = "msvc diagnostics, line and column",
                .digest = "efb740a541c301a244c397606c3db8c8c73ca9ecf070f04efaf1305604a69bed" },
    RowDigest { .row = "gcc depfile, target, continuations and escaped space",
                .digest = "5f4aaf31c73fdeac0b5f77ef51e0ddad8b219d33efdcdabb7142dc9f013fef18" },
    RowDigest { .row = "depfile under a drive-relative root",
                .digest = "2755da51d0ebc3fa4c19d165a81af4ca7e39f7eecdf74c6ecad0eebebad5c78a" },
    RowDigest { .row = "showIncludes under a UNC root",
                .digest = "db3d8128b3c195bba429fce7992ebc8fb2d0e2874e75391e7378e1d4afc348b9" },
    RowDigest { .row = "a bare root produces, and a bare root consumes",
                .digest = "bbf1869228a44f96f2d847936a686b802ebf328d026e967c562ef89cb505d3e1" },
    RowDigest { .row = "a bare drive root produces, and a bare drive root consumes",
                .digest = "efcbe27a6580d08e1368974e1a590a610f26ee20bc16830737602fdfc2bc5f59" },
    RowDigest { .row = "an untrimmed root produces, and an untrimmed root consumes",
                .digest = "b1990a36ab4e2f9c8686cb552cde94c380c116def4e94597eb6ee17c55aaac90" },
    RowDigest { .row = "a drive-relative root consumes",
                .digest = "562dd3728ab0c7d6e9779b3153b85a83f37c225e5e1365e397e04ec58439ec72" },
    RowDigest { .row = "a UNC root consumes", .digest = "2c0393f5a6e47fc2ae7c51a070d7568c449940a3e2f29c0ed2327bd9468ffb23" },
    RowDigest { .row = "a bare drive root consumes",
                .digest = "efcbe27a6580d08e1368974e1a590a610f26ee20bc16830737602fdfc2bc5f59" },
    RowDigest { .row = "a localized producer normalizes its marker, and an English consumer matches it",
                .digest = "3b1751d675da80bf2acd6b0a41783401b766473cc461273cdc7f957a11809a72" },
    RowDigest { .row = "an English producer's value replays under a localized consumer's marker",
                .digest = "f30c8e8bd2e7c9f8331e2f6e28d8ebb439183135c7853ea592d9e612317ae807" },
    RowDigest { .row = "a depth-indented note canonicalizes, and its depth survives",
                .digest = "7d1b1d3b9b514be952278c50571a56162ae791a2c07b75035ccfe29e5902c1e0" },
    RowDigest { .row = "a line with blanks in front of the marker is not a note",
                .digest = "dcc9ea6be024b2f6ad923fdb574803b14e441359e5f780553805a971ac6d4cfe" },
    RowDigest { .row = "a diagnostic quoting the marker mid-line is not a note",
                .digest = "bc27b766c90b989f262a9aba51a6ae05527447eb203e448ab89956d8f83f2ff7" },
    RowDigest { .row = "empty region", .digest = "5216aebc3919a515bd5a1024983145174e22824f51136359855084c5cba7a3ab" },
    RowDigest { .row = "gcc diagnostic under the source root",
                .digest = "76cd93ac13343e6307a2f5708c1e3d37f9d03d18c54833d24784950fae500df1" },
    RowDigest { .row = "gcc include chain, header and continuation",
                .digest = "d6d2d221079a05e3c856bfd32476aa0e79906ba3535b8c48c87a788ea7c268bc" },
    RowDigest { .row = "gcc diagnostic in a toolchain header is untouched",
                .digest = "a1d38c13165897a87e03abc86cbb6649f687184b9d9cf8113dbc343e6c0805fc" },
    RowDigest { .row = "msvc stream: notes, warnings, an error and its note",
                .digest = "4c00a8d1af60b34b7b959687474daf321f621b97b0a9655b835ccecbff8fe451" },
    RowDigest { .row = "msvc stream: clang-cl's diagnostic shape",
                .digest = "b529b97396c384f06442ee93d3142675e76c4f688bbf58ed896061399dde4543" },
    RowDigest { .row = "msvc stream: a caret source echo is left alone",
                .digest = "d1c6139a4f835921e8efe3e0dd51e6942459419779ecb8a199b06e0afa74a43e" },
    RowDigest { .row = "a dot-dot span canonicalizes under the root it collapses into",
                .digest = "444b8595d0af779981ab842ef91ad4966f23bcd8439397117de01629d0170f6b" },
    RowDigest { .row = "a depfile dot-dot dependency canonicalizes collapsed",
                .digest = "afa9e104071321157f0186a2819dc2bfc7e2715effecafeefc3348d20c58b232" },
    RowDigest { .row = "a dot-dot span that leaves every root is matched as spelled",
                .digest = "c2d141c697ee3253ab4a11d0a37b5a29b0297cf8ece169416954c963d93f6987" },
    RowDigest { .row = "msvc stream under a posix layout",
                .digest = "eb32a3e8faf242e9c882e779157cbc004003272ff5338f74d1bd1d1f08f71979" },

};

/// Generation 7's rows, frozen as this build produces them.
constexpr std::array Generation7Rows {
    RowDigest { .row = "posix showIncludes under both roots",
                .digest = "3fc2dae041c521630d12a44a58dae0ca48a3b062edac850093bf8259fae5ded0" },
    RowDigest { .row = "windows showIncludes, mixed case, CRLF",
                .digest = "37d0feb195ac312857168a7b21352c6783c393e7b5c6124bd74ce60f579023f9" },
    RowDigest { .row = "showIncludes final line with no newline",
                .digest = "2a080166212395d37abb1b23c9817de9a4e4b8733616adac8d980df46ed82a3b" },
    RowDigest { .row = "showIncludes already carrying tokens is left alone",
                .digest = "06dd72af6d7710e9f11256553ed270aab0eae74bcecb2c44e5a9bb2ae3817d0e" },
    RowDigest { .row = "msvc diagnostics, line and column",
                .digest = "fe5d96c4f6e93376ec24d10d69897c5346caf8a2bf286002445c9afa25ec21d5" },
    RowDigest { .row = "gcc depfile, target, continuations and escaped space",
                .digest = "33b7e9ac1dfdfb3ecbdfc559a5b57d552ddced3771e0719c06602a47dfa1769e" },
    RowDigest { .row = "depfile under a drive-relative root",
                .digest = "7a839d1c9e33ff14ad4737cee9fb0386ebc189640b9d8183870cae811f99142a" },
    RowDigest { .row = "showIncludes under a UNC root",
                .digest = "22d6067776b37d7ed71f399ac6c46b79a8c3a86cd5ef232f68fffc0d45640c72" },
    RowDigest { .row = "a bare root produces, and a bare root consumes",
                .digest = "356c1a39a6ccb16b4cbca442284f66e729b66fc8668188e9095166d14e0f1889" },
    RowDigest { .row = "a bare drive root produces, and a bare drive root consumes",
                .digest = "840aed0960063592ee725e23c80c4d05f7f6dc98a817d8a815f6851ae5ab7aa6" },
    RowDigest { .row = "an untrimmed root produces, and an untrimmed root consumes",
                .digest = "94b13633855f7dd84aedc564ee975596b10278cccf097e40315106f9f2f2f86d" },
    RowDigest { .row = "a drive-relative root consumes",
                .digest = "1cd994df3c0c0ea9a8bf77e416113ab8a9ac112500c365472b3137fd7f393589" },
    RowDigest { .row = "a UNC root consumes", .digest = "667985abe92c1803a9a8659d25118275e298a18d0b03cdf03393f3ed0ac6cec7" },
    RowDigest { .row = "a bare drive root consumes",
                .digest = "840aed0960063592ee725e23c80c4d05f7f6dc98a817d8a815f6851ae5ab7aa6" },
    RowDigest { .row = "a localized producer normalizes its marker, and an English consumer matches it",
                .digest = "2d5c2422ba9343d681170570560351d6813959f5d4da81fa08f9f92f36f9ddd0" },
    RowDigest { .row = "an English producer's value replays under a localized consumer's marker",
                .digest = "938857153d28535cdc4a5c5285fbdabbadb21a8892663af51f8416692889a10d" },
    RowDigest { .row = "a depth-indented note canonicalizes, and its depth survives",
                .digest = "b8c827f94f541a7e816eeb3d9de88e3b4dad26bbc14be92408e107cd0e37607b" },
    RowDigest { .row = "a line with blanks in front of the marker is not a note",
                .digest = "90a1ba94942a1604f1373bbdfbb56365c4673c8f5c8cbc834fd6c3274b0b9fd2" },
    RowDigest { .row = "a diagnostic quoting the marker mid-line is not a note",
                .digest = "6b78d2e4dab1cd61f257844b5a994cf1be6ec21d700ae64a94da474fb0869bb5" },
    RowDigest { .row = "empty region", .digest = "6d946b89040574ccf121eeda5effd5a76d0c4f9314b951db11ff09641cf5762a" },
    RowDigest { .row = "gcc diagnostic under the source root",
                .digest = "4a7be47a603147d56bf4cc55121040ecb589df7bce997a638837d827e16008b4" },
    RowDigest { .row = "gcc include chain, header and continuation",
                .digest = "b072f2a832629da02578e9b5ff3f24384f12c842083fe92ff8c96b6237033a45" },
    RowDigest { .row = "gcc diagnostic in a toolchain header is untouched",
                .digest = "c382f49cab00b1bce9ec022a4909ef22270c1ebece3365fdc791113e0435d04f" },
    RowDigest { .row = "msvc stream: notes, warnings, an error and its note",
                .digest = "d5d4646129b9721e30da808ca3248320bbd820f107a4667f037a84117f5c8223" },
    RowDigest { .row = "msvc stream: clang-cl's diagnostic shape",
                .digest = "20a5a35868a416f8125c27e5cb40069612aa7dd69d77b0c38a808e251e8999d5" },
    RowDigest { .row = "msvc stream: a caret source echo is left alone",
                .digest = "eed857cb4255f0b5c323fffdf4c5ba1126e6b147dfc0627571023694dce895b3" },
    RowDigest { .row = "a dot-dot span canonicalizes under the root it collapses into",
                .digest = "16c630db0768a491e436f76912903301300f35e4a66628a273b8bad91cd55447" },
    RowDigest { .row = "a depfile dot-dot dependency canonicalizes collapsed",
                .digest = "fd2199d14f4cc58a61d5e177d2abf37073af71b1d563245948c8e482ff5c1bd5" },
    RowDigest { .row = "a dot-dot span that leaves every root is stored collapsed and absolute",
                .digest = "762ecd4244fd95a5430d315d4fa4b3523bbdf7a06b9f35410c699a8ebfdeb3ac" },
    RowDigest { .row = "a dot-dot span on a UNC share is never ascended past the share",
                .digest = "a3af5e2f0c8236f585a465d4129a6ac28a3b65314bdcf5d70d2010aac2938a35" },
    RowDigest { .row = "msvc stream: the pragma-message head and clang-cl's GCC-format head",
                .digest = "ad0b8f3c0642ba8383ed86243e68693f019dbfe8d1e3ba335fb291f78c696ba0" },
    RowDigest { .row = "msvc stream under a posix layout",
                .digest = "d15f021fcd72f9ed25404338a235ab4c6334ba9d9a5239148865adf58189a891" },
};

/// Generation 8's rows, frozen as this build produces them.
constexpr std::array Generation8Rows {
    RowDigest { .row = "posix showIncludes under both roots",
                .digest = "8d3d9b68d8d69cc6e43ce420862c84bef4e4c3e837c7b2a1c1ebed3387450a0a" },
    RowDigest { .row = "windows showIncludes, mixed case, CRLF",
                .digest = "fe091b88bed34c7ef858ae4ae49d4517e4d41479a22d533246894642cb6b4082" },
    RowDigest { .row = "showIncludes final line with no newline",
                .digest = "43e8d450d465c303525138dd77d862a8e13f371baf6ff1d52ec61530d88839b1" },
    RowDigest { .row = "showIncludes already carrying tokens is left alone",
                .digest = "fed2523420a431666d4e2cd107a89410491b1acf5baf04e46946dac9fbf3b7e4" },
    RowDigest { .row = "msvc diagnostics, line and column",
                .digest = "a636ebd521aeef44a0b78d5518768f710f867a9dcafbbbb73ace29632359a8f5" },
    RowDigest { .row = "gcc depfile, target, continuations and escaped space",
                .digest = "9dc5b44ea5e7bacee9af580dee261d07566198264c3a0a5cde7b067a8984e2ac" },
    RowDigest { .row = "depfile under a drive-relative root",
                .digest = "9888ddbb5dfa480e649d8e41f344bad9f512bf8569bb4ca99ab1db0929225abb" },
    RowDigest { .row = "showIncludes under a UNC root",
                .digest = "10c547b0462af031cb85147e4c4b89a2264984c358863f47cb8f0bcb2c8bc350" },
    RowDigest { .row = "a bare root produces, and a bare root consumes",
                .digest = "939f838c75c7ab79e8dfbe1bc225d1151f19cb2ff3f9ffbe8e9ae0361de63dac" },
    RowDigest { .row = "a bare drive root produces, and a bare drive root consumes",
                .digest = "c6b9aa69cd30cf81049a4786294b1ae30e3b0978b6659c66d90532ab0864a6e6" },
    RowDigest { .row = "an untrimmed root produces, and an untrimmed root consumes",
                .digest = "7506efb722eaef7ff7d13ce0c9d509103cd4c47b787a60699ff4687e77462635" },
    RowDigest { .row = "a drive-relative root consumes",
                .digest = "1090bec3de9d986ad0e633c077e619d1caf0841d41516699686480477ba07636" },
    RowDigest { .row = "a UNC root consumes", .digest = "03e109a01e16d2c2e4dc4d327a38913e33b79fd2d0230dc62219376b39abc290" },
    RowDigest { .row = "a bare drive root consumes",
                .digest = "c7e05ae06dae3bdf160a9e9b7009ce1ed4c33aef6ad5329079a1686b1e695860" },
    RowDigest { .row = "a localized producer normalizes its marker, and an English consumer matches it",
                .digest = "6905aef7656c0255847d49375a3254293fddaccd774d558d511b327b90a21876" },
    RowDigest { .row = "an English producer's value replays under a localized consumer's marker",
                .digest = "3f4ff145f238397208b97b3f53c436cd347ea5ee4484a38dcd5fcc4de12a2f15" },
    RowDigest { .row = "a depth-indented note canonicalizes, and its depth survives",
                .digest = "c72df84cfb122fbc1d118f96cd7a97371e6bf77140abe72ae75c5d13f464ede4" },
    RowDigest { .row = "a line with blanks in front of the marker is not a note",
                .digest = "17bc6f75b17c3a80564c610ae44b59ec63e985905af0cd6d2957c5756425dab2" },
    RowDigest { .row = "a diagnostic quoting the marker mid-line is not a note",
                .digest = "0448d993d699bde056c428f35383c5c23fb388d2f883ae949894f36799f84177" },
    RowDigest { .row = "empty region", .digest = "b56b10aecaece14982b13e1aea0f558465a65c240537dd941fb9a0df907c3b49" },
    RowDigest { .row = "gcc diagnostic under the source root",
                .digest = "0797849b327719c830d4a4c5ec9252dd5fdf5f3b6ed2ff520f7df09fd89a32f7" },
    RowDigest { .row = "gcc include chain, header and continuation",
                .digest = "565f4bcf41d6e0f39fa19fe3d13963faff3f98a9da73c61c6e88af1e6415281b" },
    RowDigest { .row = "gcc diagnostic in a toolchain header is untouched",
                .digest = "3fced87a48497c1f5f1412a990a2928994935fd2979fdae329ca26579d049a79" },
    RowDigest { .row = "msvc stream: notes, warnings, an error and its note",
                .digest = "28424cc80f3b71a5d64716896d91cca4d816313b56d51e13018ba89e1ada4cc0" },
    RowDigest { .row = "msvc stream: clang-cl's diagnostic shape",
                .digest = "362e1d39075ab111f67c8cfda5c3c94ce5c39a08f31c8db73e69d3c0eed8bc6d" },
    RowDigest { .row = "msvc stream: a caret source echo is left alone",
                .digest = "62f44203065fb0c76827bdf9d4f2d466b66bb9ea6e6a339eadf0390c0d2596b7" },
    RowDigest { .row = "a dot-dot span canonicalizes under the root it collapses into",
                .digest = "a654b28562ce120494e8c563cbda114e5bbcebdfed30335b40db9fa8bdcf9c86" },
    RowDigest { .row = "a depfile dot-dot dependency canonicalizes collapsed",
                .digest = "8f0ecac311a33f5ee546852ff693d81aaa7a6a88c7ddd7c2ed00642c8b82b227" },
    RowDigest { .row = "a dot-dot span that leaves every root is stored collapsed and absolute",
                .digest = "3e0335e71cb1c986f37de0c54a2fc085e9bf5c09b7f2169c6b8c48601b1b40bf" },
    RowDigest { .row = "a dot-dot span on a UNC share is never ascended past the share",
                .digest = "b5be50838a553274b9fa740779d5cff85d65f9b2b2f75570b4a5eca0a70b2374" },
    RowDigest { .row = "msvc stream: the pragma-message head and clang-cl's GCC-format head",
                .digest = "a641fd8defae50d892f3b1c39f6b6196c63420fc60d3ecee8be4255676dda1bc" },
    RowDigest { .row = "msvc stream under a posix layout",
                .digest = "e039ed74fc6a2ec1eee911c3ba40c42f8fa862a01084d53f29b23be294b400e5" },
};

/// Generation 9's rows, frozen as this build produces them.
constexpr std::array Generation9Rows {
    RowDigest { .row = "posix showIncludes under both roots",
                .digest = "002ffcfa45f9a538b74df010abd56677bba63ba941783fbe7427a07e8da21539" },
    RowDigest { .row = "windows showIncludes, mixed case, CRLF",
                .digest = "79869a799d04c96d767a269f646fea72c1d66870436a1713119782f58eea7671" },
    RowDigest { .row = "showIncludes final line with no newline",
                .digest = "ea7e627a95e333ce001fb68727d37661fb75e8c46d49a33bdd776743aa8e9449" },
    RowDigest { .row = "showIncludes already carrying tokens is left alone",
                .digest = "9183facc1715e63b6a7ca017686be96375e7b0c9a477e8cf5df4bae6cefc9227" },
    RowDigest { .row = "msvc diagnostics, line and column",
                .digest = "4f2d83ce61c75d601bd601590d29fa8c4aae60bd2ff3b5785f16e385ced89450" },
    RowDigest { .row = "gcc depfile, target, continuations and escaped space",
                .digest = "287e99f738705a1a027a3f3347ed4820f191b39ccb17e98956035cb86cf81ac2" },
    RowDigest { .row = "depfile under a drive-relative root",
                .digest = "360a99705f6cb1e9b346be97be05a7e30ba6a271fba8095eb102283e2606c76d" },
    RowDigest { .row = "showIncludes under a UNC root",
                .digest = "59064a4783dc20c428a54c71e240eb5123484ce210820c3175ce5a80384e92b3" },
    RowDigest { .row = "a bare root produces, and a bare root consumes",
                .digest = "78079235e6cce58c3b7e06c440b6c38c1ccf28cfdcf04bb768b924e3c67925d5" },
    RowDigest { .row = "a bare drive root produces, and a bare drive root consumes",
                .digest = "9e152ab5ec6523d8d5c6f1ac035cd7bb5d329e64f8c72eea2fde174d9dd80c05" },
    RowDigest { .row = "an untrimmed root produces, and an untrimmed root consumes",
                .digest = "fd16c2ae3fcb463794405f90fb8aea626d0793909ca42270221797ba30b80b62" },
    RowDigest { .row = "a drive-relative root consumes",
                .digest = "fc6ea1a32ca088b9c3220401437fb4ec8ca3323a3c9dd96f3a8d2b75c4c29e82" },
    RowDigest { .row = "a UNC root consumes", .digest = "8b3c1a1cdc02857891c2f754271dc596844fceef1ef9e29fda509f2c4e2fa08a" },
    RowDigest { .row = "a bare drive root consumes",
                .digest = "ba21deab051eaf60f26d38c63ef08ecbc0e087d1499fe977368bd85ba24e6a73" },
    RowDigest { .row = "a localized producer normalizes its marker, and an English consumer matches it",
                .digest = "66d9fd609eb608ccc5c79ae00eb9674911bfcd80104cb94e82290e4ecf701db5" },
    RowDigest { .row = "an English producer's value replays under a localized consumer's marker",
                .digest = "c92de6d0e9d11c2abcaa9df7e9ee0c1781f5c2341d37b2d3e1db16b4278a15a2" },
    RowDigest { .row = "a depth-indented note canonicalizes, and its depth survives",
                .digest = "7ea79accc1f3ba40f60c5defcd06227770475508e6817bab40731ca97edc8f1e" },
    RowDigest { .row = "a line with blanks in front of the marker is not a note",
                .digest = "23f4113565bc9df29fa0127204a1829daaa4baa85fd597e33bd93749cbffa771" },
    RowDigest { .row = "a diagnostic quoting the marker mid-line is not a note",
                .digest = "f03886bdac797940438c60d9dc0bfbbfdf6036fb601acbe5cf182402555cd160" },
    RowDigest { .row = "empty region", .digest = "56de5f0051d80bb17bb0caa058bbf0137d93f990053909f04ccb5c5b5fbea99a" },
    RowDigest { .row = "gcc diagnostic under the source root",
                .digest = "8e3fe4b8d20b3b245973573e92dbd52878e4182dd33e18efd7e8efa7b652429f" },
    RowDigest { .row = "gcc include chain, header and continuation",
                .digest = "2ea3e5f63f54511b4ee3621c117af0105d6d966d5ebd58fea0dc0a9e8631eb3c" },
    RowDigest { .row = "gcc diagnostic in a toolchain header is untouched",
                .digest = "fd166853a60c35de29e799029eb5092b512ded25fba71b4a7579a172fe467cc3" },
    RowDigest { .row = "msvc stream: notes, warnings, an error and its note",
                .digest = "f5c9ff8d4c201c2d8a22bfc5a79f87f699449b6899b645da53d8f5d57d4a1f89" },
    RowDigest { .row = "msvc stream: clang-cl's diagnostic shape",
                .digest = "93628b75e7303c21def83674536228b32139ab073bda8f146c1534cac1ca8caa" },
    RowDigest { .row = "msvc stream: a caret source echo is left alone",
                .digest = "8a7d8b6689c740d0eab6affeeed447bcd26ae57a0055a4b8555555ed36c8630b" },
    RowDigest { .row = "a dot-dot span canonicalizes under the root it collapses into",
                .digest = "3f0c38f236dc45bad4ebea97070480c4af59354d6e2c554067796db7f4fe22c6" },
    RowDigest { .row = "a depfile dot-dot dependency canonicalizes collapsed",
                .digest = "e797f5a40edb9f92fcd1ab4dc4373845180880af8af2bd541dab43053ee336bf" },
    RowDigest { .row = "a dot-dot span that leaves every root is stored collapsed and absolute",
                .digest = "fc37791052490ffee9ab51fce6c869de2e99995767ed3c8a243cbdfc265eab48" },
    RowDigest { .row = "a dot-dot span on a UNC share is never ascended past the share",
                .digest = "f7f41c65a2895b3086aa29f73352142240e5498ad37b1970ef5badc29fa7c435" },
    RowDigest { .row = "msvc stream: the pragma-message head and clang-cl's GCC-format head",
                .digest = "4f60e9543ba2b38b1f6ad46f76c6dd709c31b8cb267364e9c3ae6851bf78a644" },
    RowDigest { .row = "msvc stream under a posix layout",
                .digest = "c743cf37669c9acb04b4b499572cedd7784350ba0d9ae7d877e6dfe10ee6fbb5" },
};

/// Every generation frozen per row, oldest first.
constexpr std::array FrozenGenerations {
    FrozenGeneration { .rows = Generation4Rows, .generation = 4 },
    FrozenGeneration { .rows = Generation5Rows, .generation = 5 },
    FrozenGeneration { .rows = Generation6Rows, .generation = 6 },
    FrozenGeneration { .rows = Generation7Rows, .generation = 7 },
    FrozenGeneration { .rows = Generation8Rows, .generation = 8 },
    FrozenGeneration { .rows = Generation9Rows, .generation = 9 },
};

/// What a bump CLAIMS it changed.
///
/// The claim is the `changed` set alone -- rows present in both generations whose
/// output moved. Rows ADDED or REMOVED by the same commit are reported to the reader
/// and deliberately excluded from the claim: widening the corpus is a repin rather
/// than a behaviour change, and #547 did both in one commit, so demanding one list
/// for two different acts would make the honest case unstatable.
struct GenerationBump
{
    std::span<std::string_view const> changedRows; ///< Rows this bump says it moved.
    std::uint8_t from {};                          ///< The generation left behind.
    std::uint8_t to {};                            ///< The generation adopted.
};

/// Every bump between adjacent frozen generations.
///
/// Never empty once a second generation is frozen: the `static_assert` below fails
/// the BUILD the moment one is added without the row saying what it moved. A runtime
/// check would let that ship and report it afterwards, and this is a *do something*
/// obligation rather than a *say why* one, so it belongs to the type system.
///
/// The 4-to-5 row lists every row the two generations share, and that is not a padded
/// claim: the digested material opens with `trace.storedBytes`, whose leading byte is
/// `CompileValueVersion`, so a bump moves every surviving row by construction. The
/// three rows absent from it are the corpus edit rather than the behaviour change --
/// one renamed (so it reads as one that left and one that arrived) and one added for
/// the refusal #1270 introduces.
constexpr std::array ChangedBy4To5 = std::to_array<std::string_view>({
    "posix showIncludes under both roots",
    "windows showIncludes, mixed case, CRLF",
    "showIncludes final line with no newline",
    "showIncludes already carrying tokens is left alone",
    "msvc diagnostics, line and column",
    "gcc depfile, target, continuations and escaped space",
    "depfile under a drive-relative root",
    "showIncludes under a UNC root",
    "a bare root produces, and a bare root consumes",
    "a bare drive root produces, and a bare drive root consumes",
    "an untrimmed root produces, and an untrimmed root consumes",
    "a drive-relative root consumes",
    "a UNC root consumes",
    "a bare drive root consumes",
    "a localized producer normalizes its marker, and an English consumer matches it",
    "an English producer's value replays under a localized consumer's marker",
    "a diagnostic quoting the marker mid-line is not a note",
    "empty region",
    "gcc diagnostic under the source root",
    "gcc include chain, header and continuation",
    "gcc diagnostic in a toolchain header is untouched",
});

/// The 5-to-6 row, by the argument the 4-to-5 row states: the leading byte moves every row
/// the two generations share, so the claim is all of them. The eight rows generation 6 adds
/// are ARRIVALS, the corpus widening to cover what moved: five for `Grammar::MsvcStream` -- a
/// tag a generation-5 build refuses outright, so no generation-5 row could have exercised it --
/// and three for #1593's collapse, whose inputs no generation-5 row carried.
constexpr std::array ChangedBy5To6 = std::to_array<std::string_view>({
    "posix showIncludes under both roots",
    "windows showIncludes, mixed case, CRLF",
    "showIncludes final line with no newline",
    "showIncludes already carrying tokens is left alone",
    "msvc diagnostics, line and column",
    "gcc depfile, target, continuations and escaped space",
    "depfile under a drive-relative root",
    "showIncludes under a UNC root",
    "a bare root produces, and a bare root consumes",
    "a bare drive root produces, and a bare drive root consumes",
    "an untrimmed root produces, and an untrimmed root consumes",
    "a drive-relative root consumes",
    "a UNC root consumes",
    "a bare drive root consumes",
    "a localized producer normalizes its marker, and an English consumer matches it",
    "an English producer's value replays under a localized consumer's marker",
    "a depth-indented note canonicalizes, and its depth survives",
    "a line with blanks in front of the marker is not a note",
    "a diagnostic quoting the marker mid-line is not a note",
    "empty region",
    "gcc diagnostic under the source root",
    "gcc include chain, header and continuation",
    "gcc diagnostic in a toolchain header is untouched",
});

/// The 6-to-7 row: the leading byte moves every row the two generations share, so the claim is
/// all of them. One row DEPARTS and returns under a new name -- "a dot-dot span that leaves
/// every root" is matched as spelled no more, which is the point of the bump -- and two ARRIVE:
/// the pragma-message and GCC-format heads on the MSVC stream, and the UNC share.
constexpr std::array ChangedBy6To7 = std::to_array<std::string_view>({
    "posix showIncludes under both roots",
    "windows showIncludes, mixed case, CRLF",
    "showIncludes final line with no newline",
    "showIncludes already carrying tokens is left alone",
    "msvc diagnostics, line and column",
    "gcc depfile, target, continuations and escaped space",
    "depfile under a drive-relative root",
    "showIncludes under a UNC root",
    "a bare root produces, and a bare root consumes",
    "a bare drive root produces, and a bare drive root consumes",
    "an untrimmed root produces, and an untrimmed root consumes",
    "a drive-relative root consumes",
    "a UNC root consumes",
    "a bare drive root consumes",
    "a localized producer normalizes its marker, and an English consumer matches it",
    "an English producer's value replays under a localized consumer's marker",
    "a depth-indented note canonicalizes, and its depth survives",
    "a line with blanks in front of the marker is not a note",
    "a diagnostic quoting the marker mid-line is not a note",
    "empty region",
    "gcc diagnostic under the source root",
    "gcc include chain, header and continuation",
    "gcc diagnostic in a toolchain header is untouched",
    "msvc stream: notes, warnings, an error and its note",
    "msvc stream: clang-cl's diagnostic shape",
    "msvc stream: a caret source echo is left alone",
    "a dot-dot span canonicalizes under the root it collapses into",
    "a depfile dot-dot dependency canonicalizes collapsed",
    "msvc stream under a posix layout",
});

/// The 7-to-8 row: the leading byte moves every row the two generations share, so the claim is
/// all of them -- and the framing moved under every one of them too, since each row's value now
/// carries an extra-output count and one file of every kind the decoder accepts. No row arrives
/// or leaves: the bump moved no text rewrite, which is what the per-row comparison confirms.
constexpr std::array ChangedBy7To8 = std::to_array<std::string_view>({
    "posix showIncludes under both roots",
    "windows showIncludes, mixed case, CRLF",
    "showIncludes final line with no newline",
    "showIncludes already carrying tokens is left alone",
    "msvc diagnostics, line and column",
    "gcc depfile, target, continuations and escaped space",
    "depfile under a drive-relative root",
    "showIncludes under a UNC root",
    "a bare root produces, and a bare root consumes",
    "a bare drive root produces, and a bare drive root consumes",
    "an untrimmed root produces, and an untrimmed root consumes",
    "a drive-relative root consumes",
    "a UNC root consumes",
    "a bare drive root consumes",
    "a localized producer normalizes its marker, and an English consumer matches it",
    "an English producer's value replays under a localized consumer's marker",
    "a depth-indented note canonicalizes, and its depth survives",
    "a line with blanks in front of the marker is not a note",
    "a diagnostic quoting the marker mid-line is not a note",
    "empty region",
    "gcc diagnostic under the source root",
    "gcc include chain, header and continuation",
    "gcc diagnostic in a toolchain header is untouched",
    "msvc stream: notes, warnings, an error and its note",
    "msvc stream: clang-cl's diagnostic shape",
    "msvc stream: a caret source echo is left alone",
    "a dot-dot span canonicalizes under the root it collapses into",
    "a depfile dot-dot dependency canonicalizes collapsed",
    "a dot-dot span that leaves every root is stored collapsed and absolute",
    "a dot-dot span on a UNC share is never ascended past the share",
    "msvc stream: the pragma-message head and clang-cl's GCC-format head",
    "msvc stream under a posix layout",
});

/// The 8-to-9 row: every row the two share, for the reason the 7-to-8 row gives -- the leading
/// byte moves them all -- and each row's value also carries one file more, the BMI of the kind
/// the decoder now accepts. No row arrives or leaves, and no text rewrites differently.
constexpr std::array ChangedBy8To9 = std::to_array<std::string_view>({
    "posix showIncludes under both roots",
    "windows showIncludes, mixed case, CRLF",
    "showIncludes final line with no newline",
    "showIncludes already carrying tokens is left alone",
    "msvc diagnostics, line and column",
    "gcc depfile, target, continuations and escaped space",
    "depfile under a drive-relative root",
    "showIncludes under a UNC root",
    "a bare root produces, and a bare root consumes",
    "a bare drive root produces, and a bare drive root consumes",
    "an untrimmed root produces, and an untrimmed root consumes",
    "a drive-relative root consumes",
    "a UNC root consumes",
    "a bare drive root consumes",
    "a localized producer normalizes its marker, and an English consumer matches it",
    "an English producer's value replays under a localized consumer's marker",
    "a depth-indented note canonicalizes, and its depth survives",
    "a line with blanks in front of the marker is not a note",
    "a diagnostic quoting the marker mid-line is not a note",
    "empty region",
    "gcc diagnostic under the source root",
    "gcc include chain, header and continuation",
    "gcc diagnostic in a toolchain header is untouched",
    "msvc stream: notes, warnings, an error and its note",
    "msvc stream: clang-cl's diagnostic shape",
    "msvc stream: a caret source echo is left alone",
    "a dot-dot span canonicalizes under the root it collapses into",
    "a depfile dot-dot dependency canonicalizes collapsed",
    "a dot-dot span that leaves every root is stored collapsed and absolute",
    "a dot-dot span on a UNC share is never ascended past the share",
    "msvc stream: the pragma-message head and clang-cl's GCC-format head",
    "msvc stream under a posix layout",
});

/// Every bump between adjacent frozen generations.
constexpr std::array GenerationBumps {
    GenerationBump { .changedRows = ChangedBy4To5, .from = 4, .to = 5 },
    GenerationBump { .changedRows = ChangedBy5To6, .from = 5, .to = 6 },
    GenerationBump { .changedRows = ChangedBy6To7, .from = 6, .to = 7 },
    GenerationBump { .changedRows = ChangedBy7To8, .from = 7, .to = 8 },
    GenerationBump { .changedRows = ChangedBy8To9, .from = 8, .to = 9 },
};

static_assert(GenerationBumps.size() + 1 == FrozenGenerations.size(),
              "Every adjacent pair of frozen generations needs a bump row saying which corpus rows it "
              "moved. Freeze the new generation's rows and add that row; a bump that moved nothing "
              "spells an empty changedRows, which is a statement rather than an omission.");

/// How two frozen generations differ.
struct RowSetDelta
{
    std::vector<std::string_view> changed; ///< Present in both, output moved.
    std::vector<std::string_view> added;   ///< Only in the newer generation.
    std::vector<std::string_view> removed; ///< Only in the older generation.
};

/// Compare two frozen generations row by row.
/// @param before The older generation's rows.
/// @param after The newer generation's rows.
/// @return Which rows changed, arrived and left, each in its own table's order.
[[nodiscard]] RowSetDelta CompareFrozenRows(std::span<RowDigest const> before, std::span<RowDigest const> after)
{
    RowSetDelta delta;
    for (auto const& row: after)
    {
        auto const* const earlier = core::findOrNull(before, row.row, &RowDigest::row);
        if (earlier == nullptr)
            delta.added.push_back(row.row);
        else if (earlier->digest != row.digest)
            delta.changed.push_back(row.row);
    }
    for (auto const& row: before)
        if (core::findOrNull(after, row.row, &RowDigest::row) == nullptr)
            delta.removed.push_back(row.row);
    return delta;
}

/// Render a row list for a failure message.
/// @param rows The row names.
/// @return Them, comma-separated, or `(none)` -- which a reader must be able to tell
/// from a list, since an empty claim is a real thing to say.
[[nodiscard]] std::string RenderRows(std::span<std::string_view const> rows)
{
    if (rows.empty())
        return "(none)";
    std::string out;
    for (auto const& row: rows)
        out += (out.empty() ? "" : ", ") + std::string { row };
    return out;
}

/// Append the stages a generation's contract covers, framed, to `material`.
///
/// Shared by the aggregate digest and the per-row one (#583) so the two cannot come to
/// cover different stages, which is what two spellings of one list eventually do. They
/// must NOT share a byte LAYOUT: the aggregate's value is pinned to
/// `CompileValueVersion`, so re-folding it -- even into something that looks
/// equivalent -- would move a published number with no behaviour changing, which is
/// the exact failure the pin exists to catch, arriving from the instrument side.
///
/// Each field is length-prefixed through `WireFields`, which is this tree's one
/// definition of that framing — and it needs framing for the reason recorded at the
/// compiler identity: concatenated, `("ab", "c")` and `("a", "bc")` digest alike, so
/// a change that moved a byte from one field to its neighbour would not be seen.
///
/// A row's `name` is deliberately NOT hashed. It is a label for a human reading a
/// failure, so hashing it would make renaming one — a purely editorial change — fail
/// this test with a message telling the author to bump `CompileValueVersion`, which
/// is the one action this design exists to make hard. The per-row table keys ON that
/// name, which is not a contradiction: a rename there is caught as a row that left
/// and a row that arrived, and neither is a claim about behaviour.
///
/// @param trace One row's pipeline output.
/// @param material The digest material to append to.
void AppendCoveredStages(PipelineTrace const& trace, std::vector<std::byte>& material)
{
    auto const append = [&material](std::span<std::byte const> field) {
        auto const framed = WireFields::Encode({ field });
        material.insert(material.end(), framed.begin(), framed.end());
    };
    auto const appendText = [&append](std::string_view text) {
        append(AsBytes(text));
    };

    // The STORED bytes, framing included: what one server writes and another
    // reads is this exact byte string, so this is the thing two generations
    // have to agree about. It is downstream of the producer's marker
    // normalization, which is why that rewrite is inside the digest at all --
    // two builds normalizing differently would put different bytes here under
    // one generation, which is the failure this vector exists for.
    append(trace.storedBytes);

    // And the consumer's half, all the way to what the build system actually
    // reads. Localize is the inverse the producer's rewrite is only useful
    // through, so a change to it splits a fleet exactly as a change to
    // Canonicalize does -- and the marker restore after it is the same argument
    // one field over.
    appendText(trace.replayed);
}

/// Digest the whole stored-value contract over the conformance corpus.
/// @return The hex digest, folded exactly as every earlier generation took it.
[[nodiscard]] std::string ConformanceDigest()
{
    std::vector<std::byte> material;
    for (auto const& row: ConformanceCorpus)
        AppendCoveredStages(RunConformanceRow(row), material);
    return HexDigest(Sha256::Hash(material));
}

/// Digest ONE corpus row's contribution.
/// @param row The corpus row.
/// @return Its covered stages, digested alone.
[[nodiscard]] std::string ConformanceRowDigest(ConformanceCase const& row)
{
    std::vector<std::byte> material;
    AppendCoveredStages(RunConformanceRow(row), material);
    return HexDigest(Sha256::Hash(material));
}

} // namespace

TEST_CASE("The canonicalization spec is pinned to the generation byte that names it")
{
    auto const& rows = StoredValueGenerations;
    // An emptied table would pass every check below vacuously, and read exactly like
    // one that found nothing wrong. Each shared assertion re-asks this for itself, so
    // it holds even for a case that reaches only one of them.
    Pace::Testing::RequireGenerationsPopulated<std::uint8_t>(rows);

    auto const live = ConformanceDigest();

    // `core::findOrNull` rather than an iterator: a `std::array` iterator is a raw pointer
    // on libstdc++ and libc++ and a class type on MSVC's, so the spelling the
    // analyser asks for on one host does not compile on another. That argument is
    // the helper's own, which is why this calls it instead of restating it.
    auto const* const pinnedRow = core::findOrNull(StoredValueGenerations, CompileValueVersion, &StoredValueGeneration::key);
    {
        // Scoped, so this note appears only when it is the thing that failed.
        INFO("CompileValueVersion is " << static_cast<unsigned>(CompileValueVersion)
                                       << " and StoredValueGenerations has no row for it -- a bump adds a row");
        REQUIRE(pinnedRow != nullptr);
    }
    auto const& pinned = *pinnedRow;

    // The message names BOTH ways of arriving here, because they call for opposite
    // actions and only one of them is the interesting one. Editing the CORPUS moves
    // the digest without moving any behaviour, and the answer there is to repin this
    // generation's row. Editing the canonicalization or the framing moves what two
    // servers do with one value, and the answer there is a new generation. A message
    // naming only the second teaches whoever meets the first to bump the byte for
    // nothing, which retires every entry in the fleet to buy exactly that.
    // Scoped, like the note above it: unscoped, this whole paragraph was reprinted
    // under the structural failure below, which is a different fact with a different
    // remedy -- and the reader meets the digest advice first.
    {
        INFO("the stored-value contract produced "
             << live << ", but generation " << static_cast<unsigned>(CompileValueVersion) << " is pinned to "
             << pinned.digest
             << ".\nIf you widened ConformanceCorpus to cover behaviour that was ALREADY in this generation, repin "
                "generation "
             << static_cast<unsigned>(CompileValueVersion) << " to " << live
             << ".\nAdding a PathCanon::Grammar is NOT that -- see the grammar-coverage case, which sends you here "
                "with a row to add and a bump to take"
             << ".\nIf you changed how a path span is found, rewritten, localized or framed, that is a new "
                "canonicalization spec: two servers on one wire at different builds must not both call themselves "
                "generation "
             << static_cast<unsigned>(CompileValueVersion)
             << " while rewriting a value differently. Bump CompileValueVersion and add a row carrying " << live << ".");
        CHECK(live == pinned.digest);
    }

    // What catches a bump being put back afterwards with a freshly pasted golden.
    //
    // This used to be `CHECK(live != row.digest)` over the retired rows, which reads
    // like that guard and cannot be that guard: `ConformanceDigest` frames
    // `canonical.bytes`, whose leading byte IS `CompileValueVersion`, so a digest
    // taken under one generation can never equal one taken under another. The check
    // could not fail, and a check that cannot fail is indistinguishable from one that
    // holds -- which is the same thing `RegionEffect` exists to say one table over.
    //
    // The structure carries it instead, and structure is what the reverting author
    // actually has to defeat. A bump ADDS a row, so the live byte names the LAST one;
    // putting the byte back names an earlier row however good its digest is.
    Pace::Testing::RequireGenerationsAscending<std::uint8_t>(rows);
    Pace::Testing::RequireLiveGenerationIsLast<std::uint8_t>(CompileValueVersion, rows);
}

TEST_CASE("Every corpus row is frozen under the live generation")
{
    auto const* const frozen = core::findOrNull(FrozenGenerations, CompileValueVersion, &FrozenGeneration::generation);
    {
        INFO("CompileValueVersion is " << static_cast<unsigned>(CompileValueVersion)
                                       << " and no frozen row table names it. A bump freezes the new "
                                          "generation's rows beside the old ones and adds the bump row that "
                                          "says which rows it moved.");
        REQUIRE(frozen != nullptr);
    }

    // Every digest is computed BEFORE any view is taken of one. A `std::string_view`
    // into `digests.back()` would dangle the moment the vector reallocated, and a
    // 64-character digest is past every standard library's inline capacity, so the
    // bug would be invisible until somebody shortened the digest.
    //
    // The `reserve` is what clang-tidy asks for, and it REINFORCES that argument
    // rather than replacing it: at an exact reservation the storage never moves, so
    // no view can dangle even transiently. The ordering above is still the guarantee
    // — a reservation holds only while nothing else pushes, and the next person to
    // add a row to this case owes nothing to a `capacity()` they did not read.
    std::vector<std::string> digests;
    digests.reserve(ConformanceCorpus.size());
    for (auto const& row: ConformanceCorpus)
        digests.push_back(ConformanceRowDigest(row));

    std::vector<RowDigest> live;
    live.reserve(ConformanceCorpus.size());
    for (auto const i: std::views::iota(std::size_t { 0 }, ConformanceCorpus.size()))
        live.push_back(RowDigest { .row = ConformanceCorpus[i].name, .digest = digests[i] });

    auto const delta = CompareFrozenRows(frozen->rows, live);

    // The guard's remedy is part of the guard, so it says where each answer leads
    // rather than only that something is wrong -- and the two directions call for
    // OPPOSITE actions, which is the whole reason the aggregate check spells both.
    std::string paste;
    for (auto const& row: live)
    {
        paste += "    RowDigest { .row = \"";
        paste.append(row.row);
        paste += "\", .digest = \"";
        paste.append(row.digest);
        paste += "\" },\n";
    }

    {
        INFO("the corpus has rows this generation's frozen table does not: "
             << RenderRows(delta.added)
             << ".\nAdding a corpus row is a REPIN and not a bump -- it widens what the generation is "
                "measured over without changing what any server does -- so repin the aggregate digest "
                "and paste this table over Generation"
             << static_cast<unsigned>(CompileValueVersion) << "Rows:\n"
             << paste);
        CHECK(delta.added.empty());
    }
    {
        INFO("this generation's frozen table has rows the corpus no longer holds: "
             << RenderRows(delta.removed)
             << ".\nA row RENAMED reads as one that left and one that arrived, and neither is a claim "
                "about behaviour. Paste this table over Generation"
             << static_cast<unsigned>(CompileValueVersion) << "Rows:\n"
             << paste);
        CHECK(delta.removed.empty());
    }
    {
        INFO("these rows produce something other than what generation "
             << static_cast<unsigned>(CompileValueVersion) << " was frozen with: " << RenderRows(delta.changed)
             << ".\nThat is a BEHAVIOUR change and it is not repinnable: two servers on one wire at "
                "different builds would stamp this same generation on text they rewrote differently. "
                "Bump CompileValueVersion, freeze the new generation's rows, and add the bump row naming "
                "exactly these.\nWhat this adds over the aggregate digest is only WHICH rows -- the "
                "aggregate already fails, since it folds these same stages.");
        CHECK(delta.changed.empty());
    }
}

TEST_CASE("A generation bump names the rows it moved")
{
    // Every real bump against its claim. That loop is EMPTY today -- one generation is
    // frozen, so there is no bump to check -- and a case whose only content is an empty
    // loop passes vacuously, which is what this file refuses everywhere else. So the
    // mechanism is driven below against staged tables, and the static_assert beside
    // `GenerationBumps` is what makes the real loop non-empty the moment a second
    // generation is frozen.
    for (auto const& bump: GenerationBumps)
    {
        auto const* const before = core::findOrNull(FrozenGenerations, bump.from, &FrozenGeneration::generation);
        auto const* const after = core::findOrNull(FrozenGenerations, bump.to, &FrozenGeneration::generation);
        INFO("bump " << static_cast<unsigned>(bump.from) << " to " << static_cast<unsigned>(bump.to)
                     << " names a generation with no frozen rows");
        REQUIRE(before != nullptr);
        REQUIRE(after != nullptr);

        auto const delta = CompareFrozenRows(before->rows, after->rows);
        INFO("bump " << static_cast<unsigned>(bump.from) << " to " << static_cast<unsigned>(bump.to) << " claims it moved "
                     << RenderRows(bump.changedRows) << " and actually moved " << RenderRows(delta.changed)
                     << ".\nRows that arrived (" << RenderRows(delta.added) << ") and left (" << RenderRows(delta.removed)
                     << ") are corpus width rather than behaviour and are not part of the claim.\nThe "
                        "order is the corpus's own, so list them as they appear there.");
        CHECK(RenderRows(delta.changed) == RenderRows(bump.changedRows));
    }

    SECTION("a moved row is told apart from one that arrived and one that left")
    {
        constexpr auto Before = std::to_array<RowDigest>({
            { .row = "stays", .digest = "aa" },
            { .row = "moves", .digest = "bb" },
            { .row = "leaves", .digest = "cc" },
        });
        constexpr auto After = std::to_array<RowDigest>({
            { .row = "stays", .digest = "aa" },
            { .row = "moves", .digest = "b2" },
            { .row = "arrives", .digest = "dd" },
        });
        auto const delta = CompareFrozenRows(Before, After);
        CHECK(RenderRows(delta.changed) == "moves");
        CHECK(RenderRows(delta.added) == "arrives");
        CHECK(RenderRows(delta.removed) == "leaves");
    }

    SECTION("two identical generations report nothing at all")
    {
        constexpr auto Rows = std::to_array<RowDigest>({
            { .row = "stays", .digest = "aa" },
            { .row = "also stays", .digest = "bb" },
        });
        auto const delta = CompareFrozenRows(Rows, Rows);
        CHECK(RenderRows(delta.changed) == "(none)");
        CHECK(RenderRows(delta.added) == "(none)");
        CHECK(RenderRows(delta.removed) == "(none)");
    }
}

namespace
{

/// Every grammar tag this build's decoder accepts, asked OF the decoder.
///
/// Derived rather than restated, and that is the whole point: a hand-kept list of
/// grammars would be exact about the ones it knows and silent about the one just
/// added, which is the shape of failure the corpus check below exists to prevent.
/// So each of the 256 possible tag bytes is offered to `DecodeCompileValue` in an
/// otherwise-valid frame, and the ones it takes are the answer.
///
/// @return The accepted tags, ascending.
[[nodiscard]] std::vector<std::uint8_t> AcceptedGrammarTags()
{
    std::vector<std::uint8_t> accepted;
    for (auto const tag: std::views::iota(0, 256))
    {
        // One empty region carrying this tag, built by the encoder so the frame is
        // valid in every respect except possibly the tag.
        CompileValue probe;
        probe.textRegions.push_back(
            TextRegion { .grammar = static_cast<Grammar>(static_cast<std::uint8_t>(tag)), .bytes = {} });
        if (DecodeCompileValue(EncodeCompileValue(probe)).has_value())
            accepted.push_back(static_cast<std::uint8_t>(tag));
    }
    return accepted;
}

/// Render a `RegionEffect` for a failure message.
/// @param effect What a row declared.
/// @return Its spelling.
[[nodiscard]] std::string_view NameOf(RegionEffect effect)
{
    switch (effect)
    {
        case RegionEffect::Rewrites:
            return "Rewrites";
        case RegionEffect::Preserves:
            return "Preserves";
    }
    return "?";
}

} // namespace

TEST_CASE("Every conformance row does what it says on each side")
{
    // The assertion a digest structurally cannot make. A row that rewrites nothing
    // contributes bytes exactly as one that rewrites everything does, so without
    // this the corpus can grow, read as thorough, and assert progressively less --
    // which is what happened to the bare-root row added in #483 and repaired in
    // #547. Declaring the effect per side, rather than requiring every row to change
    // something, is what keeps the two DELIBERATE no-ops honest instead of waived.
    // Four stages, four columns, and each is asserted where it happens. The two
    // marker stages are separate calls in separate binaries -- the store side runs in
    // the launcher before a value is sent, the replay side after the stale-hit guard
    // has read the canonical marker -- so one column could not honestly cover both.
    for (auto const& row: ConformanceCorpus)
    {
        auto const trace = RunConformanceRow(row);

        auto const observed = [](bool changed) {
            return changed ? RegionEffect::Rewrites : RegionEffect::Preserves;
        };

        INFO("row \"" << row.name << "\" declares storeMarkerEffect=" << NameOf(row.storeMarkerEffect)
                      << " but normalizing the producer's marker "
                      << (trace.normalized != row.text ? "CHANGED" : "did not change") << " the text.");
        CHECK(observed(trace.normalized != row.text) == row.storeMarkerEffect);

        INFO("row \"" << row.name << "\" declares producerEffect=" << NameOf(row.producerEffect) << " but canonicalization "
                      << (trace.canonical != trace.normalized ? "CHANGED" : "did not change")
                      << " the text. A row that rewrites nothing asserts nothing, and the digest cannot see the "
                         "difference.");
        CHECK(observed(trace.canonical != trace.normalized) == row.producerEffect);

        INFO("row \"" << row.name << "\" declares consumerEffect=" << NameOf(row.consumerEffect) << " but localization "
                      << (trace.localized != trace.canonical ? "CHANGED" : "did not change") << " the canonical text.");
        CHECK(observed(trace.localized != trace.canonical) == row.consumerEffect);

        INFO("row \"" << row.name << "\" declares replayMarkerEffect=" << NameOf(row.replayMarkerEffect)
                      << " but restoring the consumer's marker "
                      << (trace.replayed != trace.localized ? "CHANGED" : "did not change") << " the localized text.");
        CHECK(observed(trace.replayed != trace.localized) == row.replayMarkerEffect);
    }
}

TEST_CASE("The conformance pipeline carries every extra-output kind the decoder accepts", "[compilevalue][1796]")
{
    // The pipeline derives its kinds from the decoder, so it cannot miss one; what can go
    // wrong is the probe stopping producing decodable frames, which would carry NONE and
    // read exactly like a decoder with no kinds to cover. The positive control.
    auto const accepted = AcceptedExtraOutputKinds();
    REQUIRE_FALSE(accepted.empty());
    CHECK(std::ranges::contains(accepted, static_cast<std::uint8_t>(ExtraOutputKind::GcovNotes)));
    CHECK(std::ranges::contains(accepted, static_cast<std::uint8_t>(ExtraOutputKind::ClangModuleInterface)));
    CHECK_FALSE(std::ranges::contains(accepted, std::uint8_t { 0 }));
}

TEST_CASE("The conformance corpus covers every grammar the decoder accepts")
{
    // A new `PathCanon::Grammar` IS a canonicalization-spec change, and one of the
    // nastier kinds: an older build meets the new tag, `IsKnownGrammar` refuses it,
    // the decoder calls that a malformed frame, and a server whose policy for
    // malformed bytes is "store it verbatim" then stores the producer's absolute
    // paths -- #483's own defect, arriving through a door the generation byte cannot
    // see. The digest only moves for behaviour the corpus exercises, so a grammar no
    // row covers is a spec change that ships under the same generation.
    //
    // `-Wswitch` on `IsKnownGrammar` already forces a DECODE decision for a new
    // enumerator. Nothing forced a CORPUS row, and this is that.
    auto const accepted = AcceptedGrammarTags();
    // Two empty sets agree perfectly: if the probe stopped producing decodable
    // frames this would pass while checking nothing.
    REQUIRE_FALSE(accepted.empty());

    for (auto const tag: accepted)
    {
        INFO("grammar tag "
             << static_cast<unsigned>(tag)
             << " decodes, but no ConformanceCorpus row exercises it -- so a change to how that grammar finds or "
                "rewrites path spans would not move the digest, and would ship under the current "
                "CompileValueVersion.\nAdd a row AND bump CompileValueVersion. Both: a new grammar is a new "
                "canonicalization spec, because an older build meets the tag and refuses it, so the row alone "
                "would repin the CURRENT generation and ship the change under a number that already means "
                "something else. The generation case's repin branch does not apply here.");
        CHECK(std::ranges::any_of(
            ConformanceCorpus, [tag](ConformanceCase const& row) { return static_cast<std::uint8_t>(row.grammar) == tag; }));
    }
}
