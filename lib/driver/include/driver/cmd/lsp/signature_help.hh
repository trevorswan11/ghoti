#pragma once

#include <string_view>

#include <nlohmann/json.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/type.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// The call the cursor is inside: where its callee is written and which argument it's on
struct call_context {
    // `f`, `std.mem.eql` or `p.dist`, as written before the `(`
    std::string_view callee;
    // Where the callee's last name starts
    source_location callee_at;
    usize           active_parameter{0};
};

// The innermost unclosed call around `target`, none outside any call
[[nodiscard]] auto call_context_at(std::string_view source, source_location target)
    -> stdx::option<call_context>;

// The `SignatureHelp` for the call the cursor is inside, null outside one or when its callee
// can't be found
[[nodiscard]] auto signature_help(const mod::module_manager&  manager,
                                  const sema::type_name_map& type_names,
                                  const mod::module_t&       module,
                                  source_location            target) -> nlohmann::json;

} // namespace ghoti::lsp
