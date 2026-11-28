#include <string>
#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

namespace {

// An atomic operation through `p` in a function's body
[[nodiscard]] auto on_pointer(std::string_view body) -> std::string {
    return fmt::format("const f = fn(p: ^mut i32): void {{ {} }};", body);
}

} // namespace

TEST_CASE("@atomicLoad rejects a non-compile-time order argument") {
    helpers::expect_diagnostics(
        "const f = fn(p: ^mut i32, ord: builtin.MemoryOrder): void { _ = @atomicLoad(i32, p, ord); "
        "};",
        sema::diagnostic{"'@atomicLoad' expects 'order' to be a compile-time constant",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 144UZ}});
}

TEST_CASE("@atomicLoad rejects an invalid memory order") {
    helpers::expect_diagnostics(
        on_pointer("_ = @atomicLoad(i32, p, builtin.MemoryOrder.release);"),
        sema::diagnostic{"'@atomicLoad' cannot use memory order 'release'; loads accept relaxed, "
                         "acquire, or seq_cst",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 99UZ}});
}

TEST_CASE("@atomicStore rejects an invalid memory order") {
    helpers::expect_diagnostics(
        on_pointer("@atomicStore(p, 1, builtin.MemoryOrder.acquire);"),
        sema::diagnostic{"'@atomicStore' cannot use memory order 'acquire'; stores accept "
                         "relaxed, release, or seq_cst",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 98UZ}});
}

TEST_CASE("@cmpxchgWeak rejects a release fail_order") {
    const auto src{
        on_pointer("let mut out: i32 = 0; _ = @cmpxchgWeak(i32, p, 0, 1, "
                   "builtin.MemoryOrder.seq_cst, builtin.MemoryOrder.release, &mut out);")};
    helpers::expect_diagnostics(
        src,
        sema::diagnostic{"'@cmpxchgWeak' cannot use failure memory order 'release'; 'fail_order' "
                         "may not be release or acq_rel",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 157UZ}});
}

TEST_CASE("@atomicLoad rejects a non-native-width operand type") {
    helpers::expect_diagnostics(
        "const f = fn(p: ^mut u3): void { _ = @atomicLoad(u3, p, builtin.MemoryOrder.seq_cst); };",
        sema::diagnostic{"'@atomicLoad' operand type 'u3' has no native atomic width on this "
                         "target; 8/16/32/64 bits are always supported, 128 only on "
                         "x86_64/aarch64",
                         sema::error::TYPE_MISMATCH,
                         std::pair{0UZ, 74UZ}});
}

} // namespace ghoti::tests
