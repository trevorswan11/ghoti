#pragma once

#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "driver/cmd/lsp/json.hh"

namespace ghoti::tests {

// What `value` holds as a `T`, failing the test when it holds anything else
template <lsp::json_detail::json_readable T> [[nodiscard]] auto read(lsp::json_view value) -> T {
    auto out = value.get_as_opt<T>();
    REQUIRE(out);
    return std::move(*out);
}

} // namespace ghoti::tests
