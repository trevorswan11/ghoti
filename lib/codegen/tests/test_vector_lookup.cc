#include <string>
#include <string_view>

#include <catch2/catch_message.hpp>
#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "codegen/backend.hh"
#include "helpers/codegen.hh"
#include "helpers/sema.hh"
#include "support/test.hh"
#include "target/options.hh"

namespace ghoti::tests {

namespace {

// The assembly of a library holding `lookup(table, indices)` over `lanes` bytes
[[nodiscard]] auto lookup_asm(u32 lanes, std::string_view triple, std::string_view features)
    -> std::string {
    const auto                       source{fmt::format(
        "export const lookup = fn(t: @Vector({0}, u8), i: @Vector({0}, u8)): @Vector({0}, u8) {{ "
        "return @vectorLookup(t, i); }};",
        lanes)};
    auto                             ctx{helpers::program(source, {}, triple)};
    const target::target_options     target_opts{.triple_str = std::string{triple},
                                                 .features   = std::string{features},
                                                 .level      = target::opt_level::O2};
    const codegen::optimizer_options opt_opts{.level = target::opt_level::O2};
    return UNWRAP(helpers::emit_library_text(*ctx, target_opts, opt_opts, true));
}

} // namespace

TEST_CASE("@vectorLookup selects the target's byte-table instruction") {
    {
        const auto text{lookup_asm(16, "x86_64-unknown-linux-gnu", "+ssse3")};
        INFO(text);
        CHECK(text.contains("pshufb"));
    }
    {
        const auto text{lookup_asm(32, "x86_64-unknown-linux-gnu", "+avx2")};
        INFO(text);
        CHECK(text.contains("vpshufb"));
    }
    for (const u32 lanes : {8U, 16U, 32U, 64U}) {
        const auto text{lookup_asm(lanes, "aarch64-unknown-linux-gnu", "+neon")};
        INFO(lanes << " lanes: " << text);
        CHECK(text.contains("tbl"));
        // Never through memory, which is what a lane-by-lane lookup becomes there
        CHECK_FALSE(text.contains("ldrb"));
    }
}

} // namespace ghoti::tests
