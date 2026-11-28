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

// The GIR UIR Sema builds for all of `ctx`'s program, analyzed as a test build
[[nodiscard]] auto program_gir(helpers::sema_test_context& ctx) -> gir::module_t&;

// The dump of the function named `name` in `program_gir(ctx)`
[[nodiscard]] auto dump_named_fn(helpers::sema_test_context& ctx, std::string_view name)
    -> std::string;

} // namespace ghoti::tests::helpers
