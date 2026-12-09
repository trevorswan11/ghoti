#pragma once

#include <functional>

#include <gsl/pointers>
#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/context.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/relations.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// What a hover reads beside the module it's asked in
struct hover_context {
    gsl::not_null<const mod::module_manager*> manager;
    gsl::not_null<const sema::context*>       ctx;
    // The interfaces a type implements are listed when this is given, built only for a type
    std::function<const relation_index&()> relations{};
    // Plain text when the client can't show markdown
    bool markdown{true};
};

// The `Hover` result for `target` in `module`: a fenced declaration line, its docs, and where it's
// declared, with the range of what it describes. None when nothing there has anything to show
[[nodiscard]] auto hover_at(const hover_context& context,
                            const mod::module_t& module,
                            source_location      target) -> stdx::option<json>;

} // namespace ghoti::lsp
