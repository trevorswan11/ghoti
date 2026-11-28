#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <stdx/option.hh>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

using helpers::run_cfg;

TEST_CASE("cfg: a bad predicate inside an aggregate @cfg is reported") {
    constexpr std::string_view src{R"(
        const S = struct {
            a: i32,
            @cfg(os == .linx) { b: i32 }
        };
    )"};
    CHECK(run_cfg(src).has_code(sema::error::CFG_UNKNOWN_ENUM_MEMBER));
}

} // namespace ghoti::tests
