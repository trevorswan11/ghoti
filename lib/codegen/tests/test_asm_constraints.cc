#include <array>
#include <random>
#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <llvm/IR/InlineAsm.h>
#include <stdx/option.hh>

#include "target/asm.hh"

namespace ghoti::tests {

namespace {

// What LLVM makes of `text` as one constraint, in ghoti's terms
[[nodiscard]] auto llvm_kind(std::string_view text) -> stdx::option<target::asm_constraint_kind> {
    const auto parsed{llvm::InlineAsm::ParseConstraints(text)};
    if (parsed.size() != 1) { return stdx::none; }
    switch (parsed.front().Type) {
    case llvm::InlineAsm::isInput:   return target::asm_constraint_kind::INPUT;
    case llvm::InlineAsm::isOutput:  return target::asm_constraint_kind::OUTPUT;
    case llvm::InlineAsm::isClobber: return target::asm_constraint_kind::CLOBBER;
    case llvm::InlineAsm::isLabel:   return target::asm_constraint_kind::LABEL;
    }
    return stdx::none;
}

auto check_same(std::string_view text) -> void {
    INFO('"' << std::string{text} << '"');
    CHECK(target::parse_asm_constraint(text) == llvm_kind(text));
}

} // namespace

TEST_CASE("Asm constraints parse as LLVM parses them") {
    for (const std::string_view text :
         {"r",      "=r",   "+r",    "=&r",    "&r",         "=&&r", "%r",  "=%r",   "~{memory}",
          "~{rax}", "~r",   "~",     "=",      "*m",         "=*m",  "!i",  "{rax}", "={eax}",
          "{rax",   "0",    "=0",    "r,r",    "r,",         ",r",   "",    "r|m",   "=r|m",
          "^Ab",    "=^Uc", "@3abc", "=@3abc", "#r",         "=#r",  "**m", "%%r",   "=&%r",
          "imr",    "=rm",  "Q",     "{xmm0}", "~{dirflag}", "=*rm", "&",   "%",     "=&"}) {
        check_same(text);
    }

    // LLVM doesn't bounds-check `^` and `@`, so the random strings leave both out
    std::mt19937                    rng{1'358};
    constexpr std::string_view      alphabet{"=~!*&%#{}|,0123456789rmigxQ"};
    std::uniform_int_distribution<> pick{0, static_cast<int>(alphabet.size()) - 1};
    std::uniform_int_distribution<> length{1, 6};
    for (int i{0}; i < 20'000; ++i) {
        std::string text;
        for (int n{length(rng)}; n > 0; --n) { text += alphabet[static_cast<usize>(pick(rng))]; }
        check_same(text);
    }
}

} // namespace ghoti::tests
