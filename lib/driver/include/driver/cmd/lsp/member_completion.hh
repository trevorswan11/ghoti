#pragma once

#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/type.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/relations.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// After `x.` in a generic function whose parameter `x` has a type bounded by `where T: I` or
// written `impl I`: the methods and constants of `I` and of every interface it requires. Null when
// `target` isn't after such a receiver
[[nodiscard]] auto bound_member_completions(const mod::module_manager& manager,
                                            const mod::module_t&       module,
                                            source_location            target) -> json;

// After `x.` where analysis typed `x`: the members of its type, and of every impl `applied` says
// analysis gave it, a blanket impl's too. Null when it has none to list
[[nodiscard]] auto
receiver_member_completions(const mod::module_manager&                  manager,
                            const relation_index&                       relations,
                            const sema::type_name_map&                  type_names,
                            const mod::module_t&                        module,
                            const completion_context&                   context,
                            stdx::option<const sema::applied_impl_map&> applied = stdx::none)
    -> json;

// After a `.` with no receiver: the variants and static members of the type expected there
[[nodiscard]] auto implicit_member_completions(const mod::module_manager& manager,
                                               const relation_index&      relations,
                                               const sema::type_name_map& type_names,
                                               const mod::module_t&       module,
                                               const completion_context&  context) -> json;

// After the `.` opening an entry of `Type{ ... }`: the fields of `Type` no entry names yet
[[nodiscard]] auto field_name_completions(const mod::module_manager& manager,
                                          const mod::module_t&       module,
                                          const completion_context&  context) -> json;

// At the start of an arm of `match (name) {`: the variants of the type `name` has
[[nodiscard]] auto match_arm_completions(const mod::module_t&      module,
                                         source_location           target,
                                         const completion_context& context) -> json;

} // namespace ghoti::lsp
