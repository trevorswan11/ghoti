#pragma once

#include <sstream>
#include <string>
#include <string_view>

#include "compiler/gir/dumper.hh"
#include "compiler/gir/module.hh"
#include "helpers/sema.hh"

namespace ghoti::tests::helpers {

template <typename Dumpable> [[nodiscard]] auto dump_gir(const Dumpable& dumpable) -> std::string {
    std::ostringstream ss;
    gir::dumper        dumper{ss};
    dumper.dump(dumpable);
    return ss.str();
}

// The GIR Sema builds for all of `ctx`'s program, analyzed as a test build
[[nodiscard]] auto program_gir(helpers::sema_test_context& ctx) -> gir::module_t&;

// The dump of the function named `name` in `program_gir(ctx)`
[[nodiscard]] auto dump_named_fn(helpers::sema_test_context& ctx, std::string_view name)
    -> std::string;

[[nodiscard]] auto function_named(gir::module_t& mod, std::string_view name) -> gir::function&;

// The first instruction of `kind` in `fn`
[[nodiscard]] auto first_of(gir::function& fn, gir::instruction_kind kind) -> gir::instruction&;

// The first call in `fn` writes into the fresh slot Sema stores its result in, as placement would
auto place_call_by_hand(gir::function& fn) -> void;

// `fn`'s `ret (load %literal)` builds the literal in a result slot instead, as placement would
auto place_result_by_hand(gir::function& fn) -> void;

} // namespace ghoti::tests::helpers
