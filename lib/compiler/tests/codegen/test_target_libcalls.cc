#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <llvm/TargetParser/Triple.h>

#include "compiler/codegen/backend.hh"
#include "compiler/codegen/opt_level.hh"
#include "compiler/codegen/runtime_libcalls.hh"
#include "compiler/codegen/target.hh"
#include "compiler/target/options.hh"
#include "compiler/target/triple.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/sema.hh"
#include "support/test.hh"

namespace ghoti::tests {

namespace {

[[nodiscard]] auto emit_for(std::string_view  source,
                            std::string_view  triple,
                            target::opt_level level,
                            bool              assembly,
                            bool              keep_handlers = true) -> std::string {
    auto                             ctx{helpers::program(source, {}, triple)};
    const target::target_options     target_opts{.triple_str = std::string{triple}, .level = level};
    const codegen::optimizer_options opt_opts{.level = level};
    return UNWRAP(helpers::emit_library_text(*ctx, target_opts, opt_opts, assembly, keep_handlers));
}

constexpr std::string_view exact_math{R"(
    export const quad = fn(a: f128, b: f128): f128 {
        return @floor(a) + @ceil(b) + @trunc(a) + @sqrt(a) + a % b;
    };
    export const extended = fn(a: f80, b: f80): f80 {
        return @floor(a) + @ceil(b) + @trunc(a) + @sqrt(a) + a % b;
    };
)"};

} // namespace

TEST_CASE("f128 floor, ceil, trunc, sqrt and % call the f128 routines on every target") {
    const auto triple{GENERATE("x86_64-unknown-linux-gnu",
                               "x86_64-pc-windows-msvc",
                               "x86_64-apple-macos",
                               "aarch64-apple-macos",
                               "aarch64-unknown-linux-gnu",
                               "armv7-unknown-linux-gnueabihf",
                               "riscv64-unknown-linux-gnu",
                               "wasm32-unknown-unknown")};
    // `floorl` and friends are `long double`'s, which is f128 on only some of these
    const auto asm_text{emit_for(exact_math, triple, target::opt_level::O2, true)};
    for (const std::string_view name :
         {"floorf128", "ceilf128", "truncf128", "sqrtf128", "fmodf128"}) {
        CHECK(asm_text.contains(name));
    }
    CHECK_FALSE(asm_text.contains("sqrtl"));
}

TEST_CASE("f80 floor, ceil, trunc and % use their own names where long double is double") {
    const auto msvc{emit_for(exact_math, "x86_64-pc-windows-msvc", target::opt_level::O0, false)};
    CHECK(msvc.contains("call x86_fp80 @floorf64x("));
    CHECK(msvc.contains("call x86_fp80 @ceilf64x("));
    CHECK(msvc.contains("call x86_fp80 @truncf64x("));
    CHECK(msvc.contains("call x86_fp80 @fmodf64x("));
    // x87's `fsqrt` needs no routine
    CHECK(msvc.contains("@llvm.sqrt.f80"));

    // Where `long double` is x87, LLVM's own `floorl`/`fmodl` are already right
    const auto linux_out{
        emit_for(exact_math, "x86_64-unknown-linux-gnu", target::opt_level::O0, false)};
    CHECK(linux_out.contains("@llvm.floor.f80"));
    CHECK(linux_out.contains("frem x86_fp80"));

    const auto msvc_triple{target::resolve_target_triple("x86_64-pc-windows-msvc")};
    for (const std::string_view name : {"floorf128", "fmodf128", "sinf128", "fmodf64x"}) {
        CHECK(codegen::is_compiler_rt_symbol(msvc_triple, name));
    }
    CHECK_FALSE(codegen::is_compiler_rt_symbol(msvc_triple, "fmodf129"));
}

TEST_CASE("128-bit atomics are native on x86-64") {
    constexpr std::string_view source{R"(
        export const bump = fn(p: ^mut u128): u128 {
            return @atomicRmw(u128, p, .add, 1, .seq_cst) + @atomicLoad(u128, p, .acquire);
        };
    )"};
    for (const std::string_view triple :
         {"x86_64-unknown-linux-gnu", "x86_64-pc-windows-msvc", "x86_64-apple-macos"}) {
        const auto asm_text{emit_for(source, triple, target::opt_level::O2, true)};
        CHECK(asm_text.contains("cmpxchg16b"));
        CHECK_FALSE(asm_text.contains("__atomic"));
    }
}

TEST_CASE("64-bit atomics on i686 stay instructions where the ABI aligns u64 to 4") {
    constexpr std::string_view source{R"(
        export const bump = fn(p: ^mut u64): u64 {
            @atomicStore(p, 3, .release);
            return @atomicRmw(u64, p, .add, 1, .seq_cst) + @atomicLoad(u64, p, .acquire);
        };
    )"};
    const auto                 triple{
        GENERATE(as<std::string_view>{}, "i686-unknown-linux-gnu", "i686-pc-windows-msvc")};
    const auto ir{emit_for(source, triple, target::opt_level::O0, false)};
    CHECK(ir.contains("load atomic i64, ptr %"));
    CHECK(ir.contains("acquire, align 8"));
    CHECK(ir.contains("release, align 8"));
    CHECK_FALSE(emit_for(source, triple, target::opt_level::O2, true).contains("__atomic"));
}

TEST_CASE("RISC-V Linux defaults to RV64GC with the hard-float ABI") {
    constexpr std::string_view source{R"(
        export const mix = fn(a: f64, b: f64, n: u64, d: u64): f64 {
            return a * b + @floatFromInt(f64, n / d);
        };
        export const bump = fn(p: ^mut u32): u32 {
            return @atomicRmw(u32, p, .add, 1, .seq_cst);
        };
    )"};
    const auto                 linux_out{
        emit_for(source, "riscv64-unknown-linux-gnu", target::opt_level::O2, true)};
    CHECK(linux_out.contains("fmul.d"));
    CHECK(linux_out.contains("divu"));
    CHECK(linux_out.contains("amoadd.w"));
    CHECK_FALSE(linux_out.contains("__muldf3"));
    CHECK_FALSE(linux_out.contains("__atomic"));
    // A double argument arrives in `fa0` as glibc's lp64d expects
    CHECK(linux_out.contains("fa0"));

    // Bare metal keeps the bare `generic` CPU
    const auto elf{emit_for(source, "riscv64-unknown-elf", target::opt_level::O2, true)};
    CHECK(elf.contains("__muldf3"));
}

TEST_CASE("Hard-float ARM passes floats in VFP registers (#439)") {
    constexpr std::string_view source{R"(
        export const add = fn(a: f32, b: f64): f64 { return @floatCast(f64, a) + b; };
    )"};
    const auto hard{emit_for(source, "arm-unknown-linux-gnueabihf", target::opt_level::O2, true)};
    CHECK(hard.contains("vadd.f64\td0"));
    CHECK(hard.contains("s0"));
    CHECK_FALSE(hard.contains("__aeabi_dadd"));
    CHECK_FALSE(hard.contains(".fpu\tneon"));

    // The soft-float ABI still passes them in core registers and calls the runtime
    const auto soft{emit_for(source, "arm-unknown-linux-gnueabi", target::opt_level::O2, true)};
    CHECK(soft.contains("__aeabi_dadd"));
}

TEST_CASE("A big-endian arch is its base arch with a big endian") {
    const auto [triple, arch]{GENERATE(std::pair{"armebv7-unknown-linux-gnueabihf", "arm"},
                                       std::pair{"thumbeb-none-eabi", "thumb"},
                                       std::pair{"aarch64_be-unknown-linux-gnu", "aarch64"})};
    const auto facts{target::target_facts::resolve(std::string_view{triple})};
    CHECK(facts.arch == arch);
    CHECK(facts.endian == "big");
}

TEST_CASE("A library can leave its panic_handler out") {
    constexpr std::string_view source{R"(
        extern("kernel32") const GetStdHandle: extern fn(n: u32): ^opaque;
        pub const panic_handler = fn(msg: []u8, loc: builtin.SourceLocation): noreturn {
            _ = GetStdHandle(0);
            @trap();
        };
        export const f = fn(a: i32): i32 { return a +% 1; };
    )"};
    constexpr std::string_view triple{"x86_64-w64-windows-gnu"};
    const auto                 kept{emit_for(source, triple, target::opt_level::O2, false)};
    CHECK(kept.contains("define weak fastcc void @panic_handler"));
    CHECK(kept.contains("GetStdHandle"));

    const auto dropped{emit_for(source, triple, target::opt_level::O2, false, false)};
    CHECK(dropped.contains("define i32 @f("));
    CHECK_FALSE(dropped.contains("panic_handler"));
    CHECK_FALSE(dropped.contains("GetStdHandle"));
}

TEST_CASE("A 64 KiB array viewed as a slice builds at O0 on x86-64 (#728)") {
    constexpr std::string_view source{R"(
        export const f = fn(): u8 {
            let mut buf: [65536uz]u8 = undefined;
            let s: []mut u8 = buf[..];
            s[0] = 1;
            return s[0];
        };
    )"};
    const auto                 triple{
        GENERATE(as<std::string_view>{}, "x86_64-unknown-linux-gnu", "x86_64-pc-windows-msvc")};
    CAPTURE(triple);

    // The array is only sliced, so nothing loads all of it
    const auto ir{emit_for(source, triple, target::opt_level::O0, false)};
    CHECK_FALSE(ir.contains("load [65536 x i8]"));
    CHECK_FALSE(emit_for(source, triple, target::opt_level::O0, true).empty());
}

} // namespace ghoti::tests
