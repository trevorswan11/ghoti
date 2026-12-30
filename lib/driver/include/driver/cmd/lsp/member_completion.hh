#pragma once

#include <stdx/option.hh>

#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/relations.hh"
#include "module/module.hh"
#include "sema/context.hh"
#include "support/diagnostic.hh"
#include "types/names.hh"
#include "types/type.hh"

namespace ghoti::lsp {

// Members after `x.` for `where T: I` or `impl I` params: `I` + required items; null if not
[[nodiscard]] auto bound_member_completions(const mod::module_manager& manager,
                                            const mod::module_t&       module,
                                            source_location            target) -> json;

// Members after `x.` if typed: own type plus `applied` impls (including blanket)
[[nodiscard]] auto
receiver_member_completions(const mod::module_manager&                  manager,
                            const relation_index&                       relations,
                            const types::type_name_map&                 type_names,
                            const mod::module_t&                        module,
                            const completion_context&                   context,
                            stdx::option<const sema::applied_impl_map&> applied = stdx::none)
    -> json;

// After a `.` with no receiver: the variants and static members of the type expected there
[[nodiscard]] auto implicit_member_completions(const mod::module_manager&  manager,
                                               const relation_index&       relations,
                                               const types::type_name_map& type_names,
                                               const mod::module_t&        module,
                                               const completion_context&   context) -> json;

// Unlisted fields a struct pattern `.|` or `with .{ ... }` `.` can name, from the brace's type
[[nodiscard]] auto struct_field_completions(const mod::module_manager&  manager,
                                            const relation_index&       relations,
                                            const types::type_name_map& type_names,
                                            const mod::module_t&        module,
                                            const completion_context&   context) -> json;

// After the `.` opening an entry of `Type{ ... }`: the fields of `Type` no entry names yet
[[nodiscard]] auto field_name_completions(const mod::module_manager& manager,
                                          const mod::module_t&       module,
                                          const completion_context&  context) -> json;

// At the start of an arm of `match (name) {`: the variants of the type `name` has
[[nodiscard]] auto match_arm_completions(const mod::module_t&      module,
                                         source_location           target,
                                         const completion_context& context) -> json;

} // namespace ghoti::lsp
