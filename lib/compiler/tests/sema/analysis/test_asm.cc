#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>

#include "compiler/module/sema/error.hh"
#include "helpers/gir.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// Resolves `body` inside a trivial function and returns the first sema diagnostic's code
[[nodiscard]] auto resolve_asm_error(std::string_view body) -> stdx::option<sema::error> {
    const auto src{fmt::format("pub const f = fn(n: i64, fd: i64): void {{ {} }};", body)};
    auto [codes, _]{helpers::resolve_diags(src)};
    if (codes.empty()) { return stdx::none; }
    return codes[0];
}

} // namespace

TEST_CASE("A no-output asm must be volatile") {
    CHECK(resolve_asm_error(R"(asm { template: "syscall", inputs: ("{rax}" = n) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
    CHECK_FALSE(resolve_asm_error(
        R"(asm { template: "syscall", inputs: ("{rax}" = n), options: (volatile) };)"));
}

TEST_CASE("A `_` result slot requires an explicit result type") {
    CHECK(resolve_asm_error(
              R"(asm { template: "rdtsc", outputs: ("={eax}" = _), options: (volatile) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
}

TEST_CASE("A result type without a `_` slot is rejected") {
    CHECK(resolve_asm_error(R"(asm u32 { template: "nop", options: (volatile) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
}

TEST_CASE("Intel and att options conflict") {
    CHECK(resolve_asm_error(R"(asm { template: "nop", options: (volatile, intel, att) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
}

TEST_CASE("Noreturn asm cannot bind an output") {
    CHECK(
        resolve_asm_error(
            R"(asm u32 { template: "rdtsc", outputs: ("={eax}" = _), options: (volatile, noreturn) };)") ==
        sema::error::ILLEGAL_INLINE_ASM);
}

TEST_CASE("Template placeholder must reference a real operand") {
    CHECK(
        resolve_asm_error(
            R"(asm { template: "mov %0, %2", inputs: ("r" = n, "r" = fd), options: (volatile) };)") ==
        sema::error::ILLEGAL_INLINE_ASM);
    CHECK_FALSE(resolve_asm_error(
        R"(asm { template: "mov %0, %1", inputs: ("r" = n, "r" = fd), options: (volatile) };)"));
}

TEST_CASE("An asm output operand must be an lvalue") {
    CHECK(resolve_asm_error(
              R"(asm { template: "nop", outputs: ("=r" = n + fd), options: (volatile) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
}

TEST_CASE("An asm operand of a type with no size is rejected (#722)") {
    // An output, an input, and the `_` result, each zero-sized or `void`
    CHECK(
        resolve_asm_error(
            R"(let mut r: u0 = 0; asm { template: "", outputs: ("={rax}" = r), options: (volatile) };)") ==
        sema::error::ILLEGAL_INLINE_ASM);
    CHECK(
        resolve_asm_error(
            R"(let mut r: void = {}; asm { template: "", outputs: ("={rax}" = r), options: (volatile) };)") ==
        sema::error::ILLEGAL_INLINE_ASM);
    CHECK(
        resolve_asm_error(
            R"(const r: u0 = 0; asm { template: "", inputs: ("{rax}" = r), options: (volatile) };)") ==
        sema::error::ILLEGAL_INLINE_ASM);
    CHECK(
        resolve_asm_error(
            R"(const E = struct {}; const e: E = .{}; asm { template: "", inputs: ("{rax}" = e), options: (volatile) };)") ==
        sema::error::ILLEGAL_INLINE_ASM);
    CHECK(resolve_asm_error(
              R"(_ = asm u0 { template: "", outputs: ("={eax}" = _), options: (volatile) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
    CHECK_FALSE(resolve_asm_error(
        R"(let mut r: u8 = 0; asm { template: "", outputs: ("={al}" = r), options: (volatile) };)"));
}

TEST_CASE("A COFF asm branch to a numeric address is rejected (#727)") {
    const auto first{
        [](std::string_view body, std::string_view triple) -> stdx::option<sema::error> {
            const auto src{fmt::format("pub const f = fn(): void {{ {} }};", body)};
            auto [codes, _]{helpers::resolve_diags_for_target(src, triple)};
            if (codes.empty()) { return stdx::none; }
            return codes[0];
        }};
    constexpr std::string_view windows{"x86_64-pc-windows-msvc"};

    CHECK(first(R"(asm { template: "jmp 0x10", options: (volatile) };)", windows) ==
          sema::error::ILLEGAL_INLINE_ASM);
    CHECK(first(R"(asm { template: "nop\ncall 16", options: (volatile) };)", windows) ==
          sema::error::ILLEGAL_INLINE_ASM);

    // Local labels, register targets and other formats are fine
    CHECK_FALSE(
        first(R"(asm { template: "1:\njb 1b\nja 2f\n2:", options: (volatile) };)", windows));
    CHECK_FALSE(first(R"(asm { template: "jmp *%rax", options: (volatile) };)", windows));
    CHECK_FALSE(
        first(R"(asm { template: "jmp 0x10", options: (volatile) };)", "x86_64-unknown-linux-gnu"));
}

TEST_CASE("Operand constraints must be single well-formed constraints of their direction") {
    CHECK(resolve_asm_error(
              R"(asm { template: "syscall", inputs: ("r11{rdx}" = n), options: (volatile) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
    CHECK(resolve_asm_error(
              R"(asm { template: "syscall", inputs: ("={rax}" = n), options: (volatile) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
    CHECK(resolve_asm_error(
              R"(asm { template: "nop", outputs: ("{rax}" = n), options: (volatile) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
    CHECK(resolve_asm_error(
              R"(asm { template: "syscall", inputs: ("" = n), options: (volatile) };)") ==
          sema::error::ILLEGAL_INLINE_ASM);
    CHECK_FALSE(resolve_asm_error(
        R"(asm { template: "syscall", inputs: ("{rax}" = n, "r" = fd), options: (volatile) };)"));
}

TEST_CASE("Inline asm lowers to an INLINE_ASM instruction") {
    auto       ctx{helpers::checked_program(R"(
        pub const sys_write = fn(n: i64, fd: i64, buf: ^u8, len: usize): void {
            asm {
                template: "syscall",
                inputs: ("{rax}" = n, "{rdi}" = fd, "{rsi}" = buf, "{rdx}" = len),
                clobbers: ("rcx", "r11", "memory"),
                options: (volatile),
            };
        };
    )")};
    const auto dump{helpers::dump_gir(helpers::program_gir(*ctx))};

    CHECK(dump.contains("inline_asm volatile \"syscall\""));
    CHECK(dump.contains("{rax},{rdi},{rsi},{rdx},~{rcx},~{r11},~{memory}"));
}

TEST_CASE("Inline asm result slot yields a typed temporary") {
    auto       ctx{helpers::checked_program(R"(
        pub const timestamp = fn(): u32 {
            let lo = asm u32 {
                template: "rdtsc",
                outputs: ("={eax}" = _),
                options: (volatile),
            };
            return lo;
        };
    )")};
    const auto dump{helpers::dump_gir(helpers::program_gir(*ctx))};

    CHECK(dump.contains("= inline_asm volatile \"rdtsc\" \"={eax}\""));
}

TEST_CASE("Noreturn inline asm is followed by unreachable") {
    auto       ctx{helpers::checked_program(R"(
        pub const halt = fn(code: i64): void {
            asm {
                template: "syscall",
                inputs: ("{rax}" = code),
                options: (volatile, noreturn),
            };
        };
    )")};
    const auto dump{helpers::dump_gir(helpers::program_gir(*ctx))};

    CHECK(dump.contains("inline_asm volatile noreturn \"syscall\""));
    CHECK(dump.contains("unreachable"));
}

} // namespace ghoti::tests
