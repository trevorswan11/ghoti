#pragma once

#include <functional>
#include <string_view>

#include <stdx/option.hh>

#include "gir/builder.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/module.hh"
#include "types/type.hh"

namespace ghoti::gir {

// The `[]builtin.Test` that `@testFunctions()` loads
inline constexpr std::string_view TEST_TABLE{"__ghoti_tests"};
// Set by a failed `@expect` or `@require`, which the running test's result folds in
inline constexpr std::string_view TEST_FAILED{"__ghoti_test_failed"};
// Set by `@skip`, until the runner takes it
inline constexpr std::string_view TEST_SKIPPED{"__ghoti_test_skipped"};
// Set by a `@require` or `@skip` in a `@[testing]` function until its test returns
inline constexpr std::string_view TEST_ABORTED{"__ghoti_test_aborted"};
// The `extern fn(): bool` a runner reads and clears `TEST_SKIPPED` through
inline constexpr std::string_view TEST_TAKE_SKIPPED{"__ghoti_test_take_skipped"};

struct test_types {
    types::type& bool_type;
    // The type of `TEST_TABLE`, when the program asks for it
    stdx::option<types::type&> table{};
};

// Stores `held` in one of the flags above
auto store_flag(builder& b, std::string_view flag, value held) -> void;

// Makes `fn` leave, through what `leave` emits, once a `@[testing]` call gave up on its test
auto add_abort_checks(function&                                    fn,
                      types::type&                                 bool_type,
                      const std::function<bool(std::string_view)>& is_testing,
                      const std::function<void(builder&)>&         leave) -> void;

// Adds what a program's tests share: their table and flags, and the checks that end one early
auto add_test_support(module_t& mod, const test_types& types) -> void;

} // namespace ghoti::gir
