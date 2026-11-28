#include <string_view>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "compiler/sema/error.hh"
#include "helpers/sema.hh"

namespace ghoti::tests {

TEST_CASE("Reference-typed fields are allowed in plain structs and unions") {
    helpers::expect_accepted("const S = struct { r: &i32, m: &mut i32 };");
    helpers::expect_accepted("const U = union(enum) { r: &i32, n: i32 };");
}

TEST_CASE("A reference-typed field is rejected in an extern struct") {
    helpers::expect_diagnostics(
        "const S = extern struct { r: &i32 };",
        sema::diagnostic{"extern struct field 'r' cannot have a reference type; an 'extern' "
                         "aggregate has no ABI representation for references, so use a pointer",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 29UZ}});
}

TEST_CASE("A reference-typed field is rejected in an extern union") {
    helpers::expect_diagnostics(
        "const U = extern union { r: &mut i32 };",
        sema::diagnostic{"extern union field 'r' cannot have a reference type; an 'extern' "
                         "aggregate has no ABI representation for references, so use a pointer",
                         sema::error::ILLEGAL_REFERENCE_FIELD,
                         std::pair{0UZ, 28UZ}});
}

} // namespace ghoti::tests
