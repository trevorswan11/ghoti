#pragma once

#include <concepts>
#include <ostream>
#include <string_view>
#include <type_traits>
#include <vector>

#include <fmt/ostream.h>
#include <stdx/option.hh>
#include <stdx/variant.hh>

#include "ast/ast.hh"
#include "ast/attributes.hh"
#include "ast/format.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/statement.hh"
#include "ast/traits.hh"
#include "ast/type.hh"
#include "support/indent.hh"

namespace ghoti::ast {

class dumper {
  public:
    explicit dumper(const AST& ast, std::ostream& out) : out_{out}, ast_{ast} {}

    auto dump() -> void {
        for (const auto& node : ast_) { dump(node); }
    }

    [[nodiscard]] static auto compare_source_asts(std::string_view s1, std::string_view s2) -> bool;

    // Same check against an already parsed `s1`, so only `s2` is parsed
    [[nodiscard]] static auto compare_source_asts(const AST& s1_ast, std::string_view s2) -> bool;

  private:
    template <IndexableNodeID ID> auto dump(ID id) -> void {
        dump_region_args(ast_.region_args_of(node_id{id}));
        ast_[id].visit([&](const auto& data) -> void { this->visit(node_id{id}, data); });
    }

    auto dump(explicit_type_id id) -> void {
        const auto region_of{[](const stdx::option<const region_name&>& region) {
            return region ? fmt::format(" '{}", region->name) : std::string{};
        }};
        dump_region_args(ast_.region_args_of(id));
        fmt::println(out_,
                     "ExplicitType (modifier: {}{}{})",
                     id.get_modifier(),
                     region_of(ast_.borrow_region_of(id)),
                     ast_.slice_region_of(id)
                         ? fmt::format(", slice{}", region_of(ast_.slice_region_of(id)))
                         : std::string{});
        const indent::guard g{indent_, true};
        ast_[id].visit([&](const auto& data) -> void { visit(id, data); });
    }

    auto visit(node_id, const array_expr&) -> void;
    auto visit(node_id, const asm_expr&) -> void;
    auto visit(stdx::option<node_id>, const call_expr&) -> void;
    auto visit(node_id, const do_while_loop_expr&) -> void;
    auto visit(stdx::option<node_id>, const enum_expr&) -> void;
    auto visit(node_id, const for_loop_expr&) -> void;
    auto visit(node_id, const function_expr&) -> void;
    auto visit(node_id, const identifier_expr&) -> void;
    auto visit(node_id, const if_expr&) -> void;
    auto visit(node_id, const index_expr&) -> void;
    auto visit(node_id, const infinite_loop_expr&) -> void;
    auto visit(node_id, const assignment_expr&) -> void;
    auto visit(node_id, const binary_expr&) -> void;
    auto visit(stdx::option<node_id>, const dot_expr&) -> void;
    auto visit(node_id, const range_expr&) -> void;
    auto visit(node_id, const initializer_expr&) -> void;
    auto visit(node_id, const label_expr&) -> void;
    auto visit(node_id, const match_expr&) -> void;
    auto visit(node_id, const reference_expr&) -> void;
    auto visit(node_id, const address_of_expr&) -> void;
    auto visit(node_id, const dereference_expr&) -> void;
    auto visit(node_id, const comptime_expr&) -> void;
    auto visit(node_id, const move_expr&) -> void;
    auto visit(node_id, const unary_expr&) -> void;
    auto visit(node_id, const unwrap_expr&) -> void;
    auto visit(node_id, const await_expr&) -> void;
    auto visit(node_id, const with_expr&) -> void;
    auto visit(node_id, const step_expr&) -> void;
    auto visit(node_id, const capture_pattern_expr&) -> void;
    auto visit(node_id, const bound_pattern_expr&) -> void;
    auto visit(node_id, const implicit_access_expr&) -> void;
    auto visit(node_id, const string_expr&) -> void;
    auto visit(node_id, const int_literal_expr&) -> void;
    auto visit(node_id, const float_literal_expr&) -> void;
    auto visit(node_id, const bool_expr&) -> void;
    auto visit(node_id, const void_expr&) -> void;
    auto visit(node_id, const undefined_expr&) -> void;
    auto visit(node_id, const nullptr_expr&) -> void;
    auto visit(node_id, const unreachable_expr&) -> void;
    auto visit(node_id, const error_expr&) -> void;
    auto visit(node_id, const type_expr&) -> void;
    auto visit(stdx::option<node_id>, const struct_expr&) -> void;
    auto visit(stdx::option<node_id>, const union_expr&) -> void;
    auto visit(stdx::option<node_id>, const interface_expr&) -> void;
    auto visit(node_id, const while_loop_expr&) -> void;
    auto visit(node_id, const cfg_value_expr&) -> void;
    auto visit(node_id, const block_stmt&) -> void;
    auto visit(node_id, const break_stmt&) -> void;
    auto visit(node_id, const cfg_stmt&) -> void;
    auto visit(node_id, const continue_stmt&) -> void;
    auto visit(node_id, const decl_stmt&) -> void;
    auto visit(node_id, const defer_stmt&) -> void;
    auto visit(node_id, const errdefer_stmt&) -> void;
    auto visit(node_id, const discard_stmt&) -> void;
    auto visit(node_id, const expr_stmt&) -> void;
    auto visit(node_id, const impl_stmt&) -> void;
    auto visit(node_id, const import_stmt&) -> void;
    auto visit(node_id, const return_stmt&) -> void;
    auto visit(node_id, const test_stmt&) -> void;
    auto visit(node_id, const yield_stmt&) -> void;
    auto visit(node_id, stdx::monostate) -> void { fmt::println(out_, "<discarded>"); }

    auto visit(explicit_type_id, const identifier_expr&) -> void;
    auto visit(explicit_type_id, const dot_expr&) -> void;
    auto visit(explicit_type_id, const call_expr&) -> void;
    auto visit(explicit_type_id, const explicit_function_type&) -> void;
    auto visit(explicit_type_id, const explicit_type_id&) -> void;
    auto visit(explicit_type_id, const struct_expr&) -> void;
    auto visit(explicit_type_id, const enum_expr&) -> void;
    auto visit(explicit_type_id, const union_expr&) -> void;
    auto visit(explicit_type_id, const interface_expr&) -> void;
    auto visit(explicit_type_id, const explicit_array_type&) -> void;
    auto visit(explicit_type_id, const explicit_dyn_type&) -> void;
    auto visit(explicit_type_id, const explicit_aligned_type&) -> void;
    auto visit(explicit_type_id, const explicit_expr_type&) -> void;

    template <typename T, typename Func>
    auto dump_container(const T& container, Func&& func) -> void {
        for (auto it{container.begin()}; it != container.end(); ++it) {
            const indent::guard g{indent_, std::next(it) == container.end()};
            func(*it);
        }
    }

    auto dump_capture(std::string_view label, const stdx::option<capture_t>& capture, bool last)
        -> void {
        if (!capture) { return; }
        const indent::guard g{indent_, last};
        fmt::print(out_, "{}{}: ", indent_.current_branch(), label);
        if (capture->payload.is<ast::discarded>()) {
            fmt::println(out_, "<discarded>");
        } else {
            fmt::println(out_,
                         "{} (modifier: {})",
                         ast_.get_as<identifier_expr>(*capture->payload),
                         capture->modifier);
        }
    }

    auto dump_region_args(gsl::span<const region_name> args) -> void {
        for (const auto& arg : args) { fmt::print(out_, "<'{}> ", arg.name); }
    }

    auto dump_region_params(const std::vector<region_param>& params) -> void {
        if (params.empty()) { return; }
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Regions:", indent_.current_branch());
        dump_container(params, [this](const region_param& param) -> void {
            fmt::print(out_, "{}'{}", indent_.current_branch(), param.region.name);
            for (const auto& bound : param.bounds) { fmt::print(out_, " : '{}", bound.name); }
            fmt::println(out_, "");
        });
    }

    auto dump_region_bounds(const std::vector<region_name>& regions) -> void {
        for (const auto& region : regions) {
            fmt::println(out_, "{}Outlives: '{}", indent_.current_branch(), region.name);
        }
    }

    auto dump_where(const std::vector<where_item>& items) -> void {
        if (items.empty()) { return; }
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Where:", indent_.current_branch());
        dump_container(items, [this](const where_item& item) -> void {
            if (item.condition) {
                fmt::print(out_, "{}Condition: ", indent_.current_branch());
                dump(*item.condition);
                return;
            }
            fmt::print(out_, "{}Requires: ", indent_.current_branch());
            if (item.region) {
                fmt::println(out_, "'{}", item.region->name);
            } else {
                dump(*item.subject);
            }
            const indent::guard g_ifaces{indent_, true};
            dump_region_bounds(item.regions);
            fmt::println(out_, "{}Interfaces:", indent_.current_branch());
            dump_container(item.interfaces, [this](const explicit_type_id& iface) -> void {
                fmt::print(out_, "{}Interface: ", indent_.current_branch());
                dump(iface);
            });
        });
    }

    auto dump_attributes(const stdx::option<attribute_list>& attributes) -> void {
        if (!attributes) { return; }
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Attributes:", indent_.current_branch());
        dump_container(attributes->items, [this](const attribute& item) -> void {
            fmt::println(out_,
                         "{}Attribute: {}",
                         indent_.current_branch(),
                         attribute_spec_of(item.kind).name);
            if (item.args.empty()) { return; }
            const indent::guard g_args{indent_, true};
            fmt::println(out_, "{}Args:", indent_.current_branch());
            dump_node_list(item.args);
        });
    }

    template <typename T> auto dump_node_list(const T& list) -> void {
        dump_container(list, [this](const auto& node_handle) -> void {
            fmt::print(out_, "{}", indent_.current_branch());
            dump(*node_handle);
        });
    }

    // The `@cfg` field groups, members, and `@cfg` member groups closing a struct or union
    template <typename Node> auto dump_aggregate_tail(const Node& node) -> void {
        const auto has_cfg{!node.cfg_groups.empty()};
        const auto has_members{!node.members.empty()};
        const auto has_member_cfg{!node.member_cfg_groups.empty()};
        if (has_cfg) {
            const indent::guard g{indent_, !has_members && !has_member_cfg};
            dump_cfg_groups(node.cfg_groups);
        }
        if (has_members) {
            const indent::guard g{indent_, !has_member_cfg};
            fmt::println(out_, "{}Members:", indent_.current_branch());
            dump_node_list(node.members);
        }
        if (has_member_cfg) {
            const indent::guard g{indent_, true};
            dump_cfg_groups(node.member_cfg_groups);
        }
        dump_aggregate_tests(node.tests);
    }

    // An aggregate's `test` blocks, when it has any
    auto dump_aggregate_tests(const std::vector<stmt_handle>& tests) -> void {
        if (tests.empty()) { return; }
        const indent::guard g{indent_, true};
        fmt::println(out_, "{}Tests:", indent_.current_branch());
        dump_node_list(tests);
    }

    // Compact dump of an aggregate's `@cfg` groups; Only enough for AST comparison.
    template <typename Group> auto dump_cfg_groups(const std::vector<Group>& groups) -> void {
        fmt::println(out_, "{}CfgGroups:", indent_.current_branch());
        dump_container(groups, [this](const Group& group) -> void {
            fmt::println(out_, "{}Group @ {}", indent_.current_branch(), group.position);
            dump_container(group.arms, [this](const Group::arm& arm) -> void {
                if (arm.predicate) {
                    fmt::print(out_, "{}Arm: ", indent_.current_branch());
                    dump(*arm.predicate);
                } else {
                    fmt::println(out_, "{}Else:", indent_.current_branch());
                }
                dump_container(arm.items, [this](const auto& item) -> void {
                    fmt::print(out_, "{}Item: ", indent_.current_branch());
                    if constexpr (std::same_as<std::decay_t<decltype(item)>, member_handle>) {
                        dump(*item);
                    } else if constexpr (std::same_as<std::decay_t<decltype(item)>,
                                                      identifier_handle>) {
                        dump(item);
                    } else {
                        dump(item.name);
                    }
                });
            });
        });
    }

    template <> auto dump_node_list<member_list>(const member_list& list) -> void {
        dump_container(list, [this](const member_handle& mem_handle) -> void {
            fmt::print(out_, "{}", indent_.current_branch());
            dump(*mem_handle);
        });
    }

  private:
    std::ostream& out_;
    const AST&    ast_;
    indent        indent_;
};

} // namespace ghoti::ast
