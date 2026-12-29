#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>

#include "codegen/target.hh"
#include "codegen/type_translator.hh"
#include "helpers/analysis.hh"
#include "helpers/analysis_run.hh"
#include "support/test.hh"
#include "target/triple.hh"

namespace ghoti::tests {

namespace {

// Every shape whose layout differs by target or by how its fields are aligned
constexpr std::string_view TYPES{R"(
    pub const I8 = i8;
    pub const I16 = i16;
    pub const I32 = i32;
    pub const I64 = i64;
    pub const I128 = i128;
    pub const U24 = u24;
    pub const U65 = u65;
    pub const U200 = u200;
    pub const I256 = i256;
    // Not a power of two: LLVM rounds its 38 bytes up to its alignment, 48
    pub const U300 = u300;
    pub const BitsWide = packed union { whole: u300, low: u8 };
    pub const Tagged128 = union(enum) { a: u128, b: u8 };
    pub const Wide128 = struct { a: u8, b: i128, c: u8 };
    pub const F16 = f16;
    pub const F32 = f32;
    pub const F64 = f64;
    pub const F80 = f80;
    pub const F128 = f128;
    pub const Mixed = struct { a: u8, b: u64, c: u8, d: u16, e: u128, f: bool };
    pub const Floats = struct { a: f16, b: f64, c: f32, d: f128, e: i8 };
    pub const Wide = struct { a: u8, b: f80, c: u8 };
    pub const Aligned = struct { a: u8, @[align(16)] b: u8, c: u8 };
    // Needs no padding, so only the recorded alignment says it is 64
    pub const AlignedFull = struct { @[align(64)] a: [64]u8 };
    pub const Nested = struct<'r> { inner: Mixed, arr: [3]u16, p: ^u8, s: []'r u8, w: Wide };
    pub const Ext = extern struct { a: u8, b: f64, c: u16, d: i64 };
    pub const Bits = packed struct { a: u3, b: u5, c: u24 };
    pub const Tagged = union(enum) { a: u8, b: u64, c: void };
    pub const TaggedWide = union(enum) { a: f80, b: u8 };
    pub const Niche = union<'r>(enum) { some: &'r u8, none: void };
    pub const NicheBool = union(enum) { some: bool, none: void, other: void };
    pub const Untagged = extern union { a: f32, b: [3]f32, d: f64 };
    pub const V2u8 = @Vector(2, u8);
    pub const V3u16 = @Vector(3, u16);
    pub const V4u32 = @Vector(4, u32);
    pub const V8u64 = @Vector(8, u64);
    pub const V16u8 = @Vector(16, u8);
    pub const V32u8 = @Vector(32, u8);
    pub const V64u8 = @Vector(64, u8);
    pub const V2f64 = @Vector(2, f64);
    pub const V3f32 = @Vector(3, f32);
    pub const V4f32 = @Vector(4, f32);
    pub const V8f32 = @Vector(8, f32);
    pub const V4f64 = @Vector(4, f64);
    pub const InStruct = struct { a: u8, v: @Vector(4, f32), b: u8 };
    pub const Arrays = [5]Mixed;
    pub const WideArrays = [3]f80;
)"};

// C has an `f80` only on x86
constexpr std::string_view X86_TYPES{R"(
    pub const ExtF80 = extern struct { a: u8, b: f80 };
    pub const UntaggedWide = extern union { a: f80, b: i64 };
)"};

constexpr std::string_view NAMES[]{
    "I8",    "I16",   "I32",      "I64",        "I128",    "U24",        "U65",         "U200",
    "I256",  "U300",  "BitsWide", "Tagged128",  "Wide128", "F16",        "F32",         "F64",
    "F80",   "F128",  "Mixed",    "Floats",     "Wide",    "Aligned",    "AlignedFull", "Nested",
    "Ext",   "Bits",  "Tagged",   "TaggedWide", "Niche",   "NicheBool",  "Untagged",    "V2u8",
    "V3u16", "V4u32", "V8u64",    "V16u8",      "V32u8",   "V64u8",      "V2f64",       "V3f32",
    "V4f32", "V8f32", "V4f64",    "InStruct",   "Arrays",  "WideArrays",
};

} // namespace

TEST_CASE("LLVM lays out every type where gir::layout does, on every common triple") {
    codegen::initialize_all_targets();
    for (const auto triple : target::common_triples()) {
        INFO(triple);
        const bool x86{target::resolve_target_triple(triple).isX86()};
        const auto source{x86 ? fmt::format("{}{}", TYPES, X86_TYPES) : std::string{TYPES}};
        const helpers::analysis_run run{source,
                                        {.target_opts = {.triple_str = std::string{triple}}}};
        INFO(fmt::format("{}", fmt::join(run.messages(), "; ")));
        REQUIRE(run.out().succeeded());

        auto machine{codegen::create_target_machine({.triple_str = std::string{triple}})};
        if (!machine) { continue; } // A backend this build doesn't link
        llvm::LLVMContext context;
        llvm::Module      mod{"layout", context};
        codegen::configure_module_for_target(mod, **machine);
        codegen::type_translator translator{context, mod};

        std::vector<std::string_view> names{std::begin(NAMES), std::end(NAMES)};
        if (x86) { names.insert(names.end(), {"ExtF80", "UntaggedWide"}); }
        for (const auto name : names) {
            INFO(name);
            const auto& type{run.type(name)};
            auto*       translated{translator.translate(type)};
            const auto  disagreements{translator.layout_disagreements(type, translated)};
            INFO(fmt::format("{}", fmt::join(disagreements, "; ")));
            CHECK(disagreements.empty());
        }
    }
}

} // namespace ghoti::tests
