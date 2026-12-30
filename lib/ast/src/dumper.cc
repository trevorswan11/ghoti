#include "ast/dumper.hh"

#include <iterator>
#include <ranges>
#include <sstream>
#include <string>
#include <string_view>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/span>
#include <magic_enum/magic_enum.hpp>
#include <magic_enum/magic_enum_flags.hpp>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/parser.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "ast/type.hh"
#include "support/arena.hh"
#include "support/indent.hh"
#include "syntax/keywords.hh"
#include "syntax/token_type.hh"

namespace ghoti::ast {

namespace {

[[nodiscard]] auto access_name(access_level level) noexcept -> std::string_view {
    switch (level) {
    case access_level::FILE:       return "false";
    case access_level::MODULE:     return "mod";
    case access_level::PACKAGE:    return "package";
    case access_level::EVERYWHERE: return "true";
    }
    return {};
}

} // namespace

auto dumper::compare_source_asts(std::string_view s1, std::string_view s2) -> bool {
    ast::parser  p1{s1};
    ghoti::arena arena;
    ast::AST     s1_ast;
    if (!p1.consume(s1_ast, arena).empty()) { return false; }
    return compare_source_asts(s1_ast, s2);
}

auto dumper::compare_source_asts(const AST& s1_ast, std::string_view s2) -> bool {
    ast::parser  p2{s2};
    ghoti::arena arena;
    ast::AST     s2_ast;
    if (!p2.consume(s2_ast, arena).empty()) { return false; }

    std::ostringstream s1_oss, s2_oss;
    ast::dumper        dumper1{s1_ast, s1_oss}, dumper2{s2_ast, s2_oss};
    dumper1.dump();
    dumper2.dump();
    return s1_oss.view() == s2_oss.view();
}

auto dumper::visit(node_id, const array_expr& array) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "ArrayExpression{}", array.is_type_expr ? " (type)" : "");
    {
        const indent::guard g{indent_, false};
        if (array.size) {
            fmt::print(out_, "{}Size: ", indent_.current_branch());
            dump(*array.size);
        } else {
            fmt::println(out_, "{}Size: (inferred)", indent_.current_branch());
        }
    }

    {
        const indent::guard g_inner{indent_, false};
        fmt::println(
            out_, "{}Null terminated: {}", indent_.current_branch(), array.null_terminated);
    }

    {
        const indent::guard g{indent_, array.is_type_expr};
        fmt::print(out_, "{}Type: ", indent_.current_branch());
        dump(array.item_explicit_type);
    }
    if (array.is_type_expr) { return; }

    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Items:", indent_.current_branch());
    if (array.items.empty()) {
        fmt::println(out_, " <empty>");
    } else {
        fmt::println(out_, "");
        dump_node_list(array.items);
    }
}

auto dumper::visit(node_id, const asm_expr& asm_node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "AsmExpression");

    const auto dump_operands = [this](std::string_view                   label,
                                      gsl::span<const asm_expr::operand> operands,
                                      bool                               last) -> void {
        const indent::guard g{indent_, last};
        if (operands.empty()) {
            fmt::println(out_, "{}{}: <empty>", indent_.current_branch(), label);
            return;
        }
        fmt::println(out_, "{}{}:", indent_.current_branch(), label);
        dump_container(operands, [this](const asm_expr::operand& op) -> void {
            fmt::print(out_, "{}", indent_.current_branch());
            dump(op.constraint);
            const indent::guard g_inner{indent_, true};
            fmt::print(out_, "{}Value: ", indent_.current_branch());
            if (op.value) {
                dump(*op.value);
            } else {
                fmt::println(out_, "_ (result slot)");
            }
        });
    };

    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Template: ", indent_.current_branch());
        dump(asm_node.tmpl);
    }

    {
        const indent::guard g{indent_, false};
        if (asm_node.result_type) {
            fmt::print(out_, "{}ResultType: ", indent_.current_branch());
            dump(*asm_node.result_type);
        } else {
            fmt::println(out_, "{}ResultType: (none)", indent_.current_branch());
        }
    }

    dump_operands("Outputs", asm_node.outputs, false);
    dump_operands("Inputs", asm_node.inputs, false);

    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Clobbers:", indent_.current_branch());
        if (asm_node.clobbers.empty()) {
            fmt::println(out_, " <empty>");
        } else {
            fmt::println(out_, "");
            dump_container(asm_node.clobbers, [this](auto clobber) -> void {
                fmt::print(out_, "{}", indent_.current_branch());
                dump(clobber);
            });
        }
    }

    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Options:", indent_.current_branch());
        if (asm_node.options.empty()) {
            fmt::println(out_, " <none>");
        } else {
            for (const auto opt : asm_node.options) {
                fmt::print(out_, " {}", magic_enum::enum_name(opt));
            }
            fmt::println(out_, "");
        }
    }
}

// Safe to call with invalid ID in type dispatch
auto dumper::visit(stdx::option<node_id>, const call_expr& call) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "CallExpression");
    const auto has_args{!call.arguments.empty()};
    if (call.modifier) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Modifier: ", indent_.current_branch());
        dump(*call.modifier);
    }
    {
        const indent::guard g{indent_, !has_args};
        fmt::print(out_, "{}Callee: ", indent_.current_branch());
        dump(call.function);
    }

    if (has_args) {
        const indent::guard g{indent_, true};
        fmt::println(out_, "{}Arguments:", indent_.current_branch());
        usize idx{0};
        dump_container(call.arguments, [this, &call, &idx](const call_expr::argument& arg) -> void {
            const bool is_expansion{idx < call.pack_expansions.size() && call.pack_expansions[idx]};
            ++idx;
            fmt::print(out_, "{}{}", indent_.current_branch(), is_expansion ? "...: " : "");
            arg.visit([this](auto arg_id) -> void { dump(arg_id); });
        });
    }
}

auto dumper::visit(node_id, const do_while_loop_expr& do_while) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "DoWhileLoopExpression{}", do_while.is_unrolled ? " (unrolled)" : "");
    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Body: ", indent_.current_branch());
        dump(do_while.block);
    }

    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Condition: ", indent_.current_branch());
        dump(do_while.condition);
    }
}

// Safe to call with invalid ID in type dispatch
auto dumper::visit(stdx::option<node_id>, const enum_expr& enum_expr) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "EnumExpression");

    if (enum_expr.underlying) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Underlying: ", indent_.current_branch());
        dump(*enum_expr.underlying);
    }

    if (!enum_expr.enumerations.empty()) {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Enumerations:", indent_.current_branch());
        dump_container(enum_expr.enumerations,
                       [this](const enum_expr::enumeration& enumeration) -> void {
                           {
                               fmt::print(out_, "{}Name: ", indent_.current_branch());
                               const indent::guard g_name{indent_, !enumeration.value};
                               dump(enumeration.name);
                           }

                           if (enumeration.value) {
                               const indent::guard g_val{indent_, true};
                               fmt::print(out_, "{}Default: ", indent_.current_branch());
                               dump(*enumeration.value);
                           }
                       });
    }

    if (!enum_expr.cfg_groups.empty()) {
        const indent::guard g{indent_, false};
        dump_cfg_groups(enum_expr.cfg_groups);
    }

    const auto has_members{!enum_expr.members.empty()};
    const auto has_member_cfg{!enum_expr.member_cfg_groups.empty()};
    {
        const indent::guard g{indent_, !has_members && !has_member_cfg};
        fmt::println(
            out_, "{}Non-Exhaustive: {}", indent_.current_branch(), enum_expr.non_exhaustive);
    }

    if (has_members) {
        const indent::guard g{indent_, !has_member_cfg};
        fmt::println(out_, "{}Members:", indent_.current_branch());
        dump_node_list(enum_expr.members);
    }

    if (has_member_cfg) {
        const indent::guard g{indent_, true};
        dump_cfg_groups(enum_expr.member_cfg_groups);
    }
    dump_aggregate_tests(enum_expr.tests);
}

auto dumper::visit(node_id, const for_loop_expr& for_loop) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_,
                 "ForLoopExpression{}{}",
                 for_loop.is_unrolled ? " (unrolled)" : "",
                 for_loop.is_await ? " (await)" : "");
    {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Iterables:", indent_.current_branch());
        dump_node_list(for_loop.iterables);
    }

    {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Captures:", indent_.current_branch());
        dump_container(for_loop.captures, [this](const for_loop_expr::capture_t& capture) -> void {
            fmt::print(out_, "{}", indent_.current_branch());
            if (capture.payload.is<ast::discarded>()) {
                fmt::println(out_, "<discarded>");
            } else {
                const auto& ident{ast_.get_as<identifier_expr>(*capture.payload)};
                fmt::println(out_, "{} (modifier: {})", ident, capture.modifier);
            }
        });
    }

    const auto has_non_break{for_loop.non_break.has_value()};
    {
        const indent::guard g{indent_, !has_non_break};
        fmt::print(out_, "{}Body: ", indent_.current_branch());
        dump(for_loop.block);
    }

    if (has_non_break) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Non-Break: ", indent_.current_branch());
        dump(*for_loop.non_break);
    }
}

// Safe to call with invalid ID in type dispatch
auto dumper::visit(node_id, const function_expr& function) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "FunctionExpression");
    dump_attributes(function.attributes);
    dump_region_params(function.region_params);
    dump_where(function.where_clause);
    if (function.self) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}", indent_.current_branch());
        const auto& ident{ast_.get_as<identifier_expr>(*function.self->name)};
        fmt::println(out_,
                     "Self: {} (modifier: {}{})",
                     ident,
                     function.self->modifier,
                     function.self->region ? fmt::format(" '{}", function.self->region->name)
                                           : std::string{});
    }

    if (!function.parameters.empty()) {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Parameters:", indent_.current_branch());
        dump_container(
            function.parameters, [this](const function_expr::parameter& parameter) -> void {
                std::string marks;
                for (const auto& item : parameter.attributes ? parameter.attributes->items
                                                             : std::vector<ast::attribute>{}) {
                    marks += fmt::format(" ({})", attribute_spec_of(item.kind).name);
                }
                fmt::println(out_,
                             "{}Param{}{}{}:",
                             indent_.current_branch(),
                             parameter.is_comptime_written ? " (comptime)" : "",
                             parameter.is_pack ? " (pack)" : "",
                             marks);
                {
                    const bool          no_type{!parameter.explicit_type};
                    const indent::guard g_name{indent_, no_type};
                    fmt::print(out_, "{}Name: ", indent_.current_branch());
                    dump(*parameter.name);
                }

                // An untyped pack (`rest...`) has no type to dump.
                if (parameter.explicit_type) {
                    const indent::guard g_type{indent_, !parameter.default_value};
                    fmt::print(out_, "{}Type: ", indent_.current_branch());
                    dump(*parameter.explicit_type);
                }
                if (parameter.default_value) {
                    const indent::guard g_default{indent_, true};
                    fmt::print(out_, "{}Default: ", indent_.current_branch());
                    dump(**parameter.default_value);
                }
            });
    }

    {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Variadic: {}", indent_.current_branch(), function.variadic);
    }

    if (function.kind != function_kind::PLAIN) {
        const indent::guard g{indent_, false};
        fmt::println(
            out_, "{}Kind: {}", indent_.current_branch(), magic_enum::enum_name(function.kind));
    }

    if (function.is_extern) {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Extern: true", indent_.current_branch());
    }

    {
        const indent::guard g{indent_, false};
        fmt::println(out_,
                     "{}CallConv: {}",
                     indent_.current_branch(),
                     calling_convention_name(function.conv));
    }

    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Returns: ", indent_.current_branch());
        dump(function.explicit_return_type);
    }

    if (!function.impl_bounds.empty()) {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}ImplBounds:", indent_.current_branch());
        dump_container(function.impl_bounds, [this](const function_expr::impl_bound& b) -> void {
            fmt::println(out_, "{}Param {}:", indent_.current_branch(), b.param_index);
            dump_region_bounds(b.regions);
            dump_container(b.interfaces, [this](explicit_type_id iface) -> void {
                fmt::print(out_, "{}", indent_.current_branch());
                dump(iface);
            });
        });
    }

    if (!function.return_bound.empty() || !function.return_regions.empty()) {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}ReturnBound:", indent_.current_branch());
        dump_region_bounds(function.return_regions);
        dump_container(function.return_bound, [this](explicit_type_id iface) -> void {
            fmt::print(out_, "{}", indent_.current_branch());
            dump(iface);
        });
    }

    if (!function.captures.empty()) {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Captures:", indent_.current_branch());
        dump_container(function.captures, [this](const closure_capture& capture) -> void {
            fmt::println(out_,
                         "{}Capture ({}): {}",
                         indent_.current_branch(),
                         magic_enum::enum_name(capture.how),
                         ast_.get_as<identifier_expr>(capture.name).name);
            if (capture.init) {
                const indent::guard g_init{indent_, true};
                fmt::print(out_, "{}Init: ", indent_.current_branch());
                dump(**capture.init);
            }
        });
    }

    if (!function.is_type_expr) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Body: ", indent_.current_branch());
        dump(*function.body);
    }
}

auto dumper::visit(node_id id, const identifier_expr& ident) -> void {
    PROFILE_FUNCTION();
    fmt::print(out_, "IdentifierExpression: {}", syntax::ascii_spelling(ident.name));
    if (id.get_token_type() == syntax::token_type_t::BUILTIN) {
        fmt::print(out_, " (builtin)");
    } else if (syntax::token_type::is_primitive(id.get_token_type())) {
        fmt::print(out_, " (primitive)");
    }
    fmt::println(out_, "");
}

auto dumper::visit(node_id, const if_expr& if_expr) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "IfExpression");
    {
        const indent::guard g{indent_, false};
        fmt::println(out_,
                     "{}Comptime: {}{}",
                     indent_.current_branch(),
                     if_expr.comptime_condition,
                     if_expr.runs_at_runtime ? " (negated)" : "");
    }

    if (if_expr.condition) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Condition: ", indent_.current_branch());
        dump(*if_expr.condition);
    }
    dump_capture("Payload Capture", if_expr.payload_capture, false);
    dump_capture("Else Capture", if_expr.else_capture, false);

    const auto has_alternate{if_expr.alternate.has_value()};
    {
        const indent::guard g{indent_, !has_alternate};
        fmt::print(out_, "{}Consequence: ", indent_.current_branch());
        dump(if_expr.consequence);
    }

    if (has_alternate) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Alternate: ", indent_.current_branch());
        dump(*if_expr.alternate);
    }
}

auto dumper::visit(node_id, const index_expr& index) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "IndexExpression");
    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Object: ", indent_.current_branch());
        dump(index.array);
    }
    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Index: ", indent_.current_branch());
        dump(index.index);
    }
}

auto dumper::visit(node_id, const infinite_loop_expr& loop) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "InfiniteLoopExpression{}", loop.is_unrolled ? " (unrolled)" : "");
    const auto& block{ast_.get_as<block_stmt>(*loop.block)};
    dump_node_list(block);
}

auto dumper::visit(node_id, const cfg_value_expr& cfg_value) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "CfgValueExpression");
    if (cfg_value.predicate) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Predicate: ", indent_.current_branch());
        dump(*cfg_value.predicate);
        return;
    }

    for (const auto& guard : cfg_value.guards) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Guard: ", indent_.current_branch());
        dump(guard.predicates.front());
        for (auto& pred : guard.predicates | std::views::drop(1)) {
            const indent::guard g2{indent_, false};
            fmt::print(out_, "{}| ", indent_.current_branch());
            dump(pred);
        }
        {
            const indent::guard g2{indent_, true};
            fmt::print(out_, "{}=> ", indent_.current_branch());
            dump(guard.value);
        }
    }

    if (cfg_value.fallback) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}_ => ", indent_.current_branch());
        dump(*cfg_value.fallback);
    }
}

#define MAKE_INFIX_DUMP(NodeType, Name, LeftLabel, RightLabel)                         \
    auto dumper::visit(node_id id, const NodeType& node) -> void {                     \
        PROFILE_FUNCTION();                                                            \
        fmt::println(out_, #Name " ({})", magic_enum::enum_name(id.get_token_type())); \
        {                                                                              \
            const indent::guard g{indent_, false};                                     \
            fmt::print(out_, "{}" #LeftLabel ": ", indent_.current_branch());          \
            dump(node.lhs);                                                            \
        }                                                                              \
        {                                                                              \
            const indent::guard g{indent_, true};                                      \
            fmt::print(out_, "{}" #RightLabel ": ", indent_.current_branch());         \
            dump(node.rhs);                                                            \
        }                                                                              \
    }

MAKE_INFIX_DUMP(assignment_expr, AssignmentExpression, Assignee, Value)
MAKE_INFIX_DUMP(binary_expr, BinaryExpression, LHS, RHS)

auto dumper::visit(stdx::option<node_id> id, const dot_expr& node) -> void {
    PROFILE_FUNCTION();
    const auto token_type{id ? id->get_token_type() : syntax::token_type_t::DOT};
    fmt::println(out_, "DotExpression ({})", magic_enum::enum_name(token_type));
    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Object: ", indent_.current_branch());
        dump(node.object);
    }
    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Member: ", indent_.current_branch());
        dump(node.member);
    }
}

auto dumper::visit(node_id id, const range_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "RangeExpression ({})", magic_enum::enum_name(id.get_token_type()));
    const auto side{[&](std::string_view label, const stdx::option<expr_handle>& side, bool last) {
        const indent::guard g{indent_, last};
        fmt::print(out_, "{}{}: ", indent_.current_branch(), label);
        if (side) {
            dump(*side);
        } else {
            fmt::println(out_, "(open)");
        }
    }};
    side("Lower", node.lhs, false);
    side("Upper", node.rhs, true);
}

auto dumper::visit(node_id, const initializer_expr& init) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "Initializer Expression:");
    const auto has_initializers{!init.initializers.empty()};
    {
        const indent::guard g{indent_, !has_initializers};
        fmt::print(out_, "{}Object Type: ", indent_.current_branch());
        if (init.object_type) {
            dump(*init.object_type);
        } else {
            fmt::println(out_, "<inferred>");
        }
    }

    if (has_initializers) {
        const indent::guard g{indent_, true};
        fmt::println(out_, "{}Initializers:", indent_.current_branch());
        dump_container(init.initializers,
                       [this](const initializer_expr::initializer& initializer) -> void {
                           fmt::println(out_, "{}Initializer:", indent_.current_branch());
                           if (initializer.member) {
                               const indent::guard g_inner{indent_, false};
                               fmt::print(out_, "{}Member: ", indent_.current_branch());
                               dump(*initializer.member);
                           }

                           if (initializer.spread) {
                               const indent::guard g_inner{indent_, false};
                               fmt::println(out_, "{}Spread: true", indent_.current_branch());
                           }

                           {
                               const indent::guard g_inner{indent_, true};
                               fmt::print(out_, "{}Value: ", indent_.current_branch());
                               dump(initializer.value);
                           }
                       });
    }
}

auto dumper::visit(node_id, const label_expr& label) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "Label Expression:");
    if (label.name) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Label: ", indent_.current_branch());
        dump(*label.name);
    }

    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Body: ", indent_.current_branch());
        dump(label.body);
    }
}

auto dumper::visit(node_id, const capture_pattern_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "CapturePatternExpression{}", node.is_bare_discard ? " (bare)" : "");
    dump_capture("Capture", node.capture, true);
}

auto dumper::visit(node_id, const bound_pattern_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "BoundPatternExpression");
    dump_capture("Capture", node.capture, false);
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Pattern: ", indent_.current_branch());
    dump(node.pattern);
}

auto dumper::visit(node_id, const match_expr& match) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "MatchExpression{}", match.is_comptime ? " (comptime)" : "");
    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Matcher: ", indent_.current_branch());
        dump(match.matcher);
    }

    {
        const indent::guard g{indent_, true};
        usize               idx{0};

        fmt::println(out_, "{}Arms:", indent_.current_branch());
        dump_container(match.arms, [&](const match_expr::arm& arm) -> void {
            if (match.catch_all_idx && idx == *match.catch_all_idx) {
                fmt::println(out_, "{}Catch-All Arm:", indent_.current_branch());
            } else {
                fmt::println(out_, "{}Arm:", indent_.current_branch());
            }
            idx += 1;

            {
                const indent::guard g_inner{indent_, false};
                for (const auto& pattern : arm.patterns) {
                    fmt::print(out_, "{}Pattern: ", indent_.current_branch());
                    dump(pattern);
                }
            }

            if (arm.guard) {
                const indent::guard g_inner{indent_, false};
                fmt::print(out_, "{}Guard: ", indent_.current_branch());
                dump(*arm.guard);
            }

            {
                const indent::guard g_inner{indent_, true};
                fmt::print(out_, "{}Dispatch: ", indent_.current_branch());
                dump(arm.dispatch);
            }
        });
    }
}

#define MAKE_PREFIX_DUMP(NodeType, Name)                                               \
    auto dumper::visit(node_id id, const NodeType& node) -> void {                     \
        PROFILE_FUNCTION();                                                            \
        fmt::println(out_, #Name " ({})", magic_enum::enum_name(id.get_token_type())); \
        const indent::guard g{indent_, true};                                          \
        fmt::print(out_, "{}Operand: ", indent_.current_branch());                     \
        dump(node.rhs);                                                                \
    }

MAKE_PREFIX_DUMP(reference_expr, ReferenceExpression)
MAKE_PREFIX_DUMP(address_of_expr, AddressOfExpression)
MAKE_PREFIX_DUMP(comptime_expr, ComptimeExpression)
MAKE_PREFIX_DUMP(move_expr, MoveExpression)
MAKE_PREFIX_DUMP(dereference_expr, DereferenceExpression)
MAKE_PREFIX_DUMP(unary_expr, UnaryExpression)

auto dumper::visit(node_id id, const unwrap_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "UnwrapExpression ({})", magic_enum::enum_name(id.get_token_type()));
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Operand: ", indent_.current_branch());
    dump(node.operand);
}

auto dumper::visit(node_id, const await_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "AwaitExpression");
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Operand: ", indent_.current_branch());
    dump(node.operand);
}

auto dumper::visit(node_id, const with_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "WithExpression");
    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Base: ", indent_.current_branch());
        dump(node.base);
    }
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Overrides: ", indent_.current_branch());
    dump(node.overrides);
}

auto dumper::visit(node_id id, const step_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_,
                 "StepExpression ({}, {})",
                 magic_enum::enum_name(id.get_token_type()),
                 node.is_prefix ? "prefix" : "postfix");
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Operand: ", indent_.current_branch());
    dump(node.operand);
}

auto dumper::visit(node_id, const implicit_access_expr& implicit_access) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "ImplicitAccessExpression");
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Member: ", indent_.current_branch());
    dump(implicit_access.member);
}

#define MAKE_LEAF_DUMP(NodeType, Name)                          \
    auto dumper::visit(node_id, const NodeType& node) -> void { \
        PROFILE_FUNCTION();                                     \
        fmt::println(out_, #Name ": {}", node);                 \
    }

MAKE_LEAF_DUMP(string_expr, StringExpression)

auto dumper::visit(node_id, const int_literal_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "IntLiteralExpression: {}", node.spelling);
}

auto dumper::visit(node_id, const float_literal_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "FloatLiteralExpression: {}", node.spelling);
}

auto dumper::visit(node_id id, const bool_expr&) -> void {
    PROFILE_FUNCTION();
    fmt::println(
        out_, "BoolExpression: {}", id.get_token_type() == syntax::token_type_t::BOOLEAN_TRUE);
}

auto dumper::visit(node_id, const void_expr&) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "VoidExpression");
}

auto dumper::visit(node_id, const undefined_expr&) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "UndefinedExpression");
}

auto dumper::visit(node_id, const nullptr_expr&) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "NullptrExpression");
}

auto dumper::visit(node_id, const unreachable_expr&) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "UnreachableExpression");
}

auto dumper::visit(node_id, const error_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "ErrorExpression");
    if (!node.partial) { return; }
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Partial: ", indent_.current_branch());
    dump(*node.partial);
}

auto dumper::visit(node_id, const type_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "TypeExpression");
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Type: ", indent_.current_branch());
    dump(node.type);
}

// Safe to call with invalid ID in type dispatch
auto dumper::visit(stdx::option<node_id>, const struct_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "StructExpression");
    dump_region_params(node.region_params);

    const auto has_fields{!node.fields.empty()};
    const auto has_cfg{!node.cfg_groups.empty()};
    const auto has_members{!node.members.empty()};

    {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Extern: {}", indent_.current_branch(), node.is_extern);
    }
    if (node.is_tuple()) {
        {
            const indent::guard g{indent_, false};
            fmt::println(out_, "{}Packed: {}", indent_.current_branch(), node.is_packed);
        }
        {
            const indent::guard g{indent_, false};
            fmt::println(out_, "{}Spreads pack: {}", indent_.current_branch(), node.spreads_pack);
        }
        const indent::guard g{indent_, true};
        fmt::println(out_, "{}Elements:", indent_.current_branch());
        dump_container(node.elements, [this](const explicit_type_id& element) -> void {
            fmt::print(out_, "{}Type: ", indent_.current_branch());
            dump(element);
        });
        return;
    }
    {
        const indent::guard g{indent_,
                              !node.backing_type && !has_fields && !has_cfg && !has_members};
        fmt::println(out_, "{}Packed: {}", indent_.current_branch(), node.is_packed);
    }
    if (node.backing_type) {
        const indent::guard g{indent_, !has_fields && !has_cfg && !has_members};
        fmt::print(out_, "{}Backing: ", indent_.current_branch());
        dump(*node.backing_type);
    }

    if (has_fields) {
        const indent::guard g{indent_, !has_cfg && !has_members};
        fmt::println(out_, "{}Fields:", indent_.current_branch());
        dump_container(node.fields, [this](const struct_expr::field& field) -> void {
            {
                fmt::print(out_, "{}Name: ", indent_.current_branch());
                dump(field.name);
            }

            {
                const indent::guard g_ident{indent_, false};
                fmt::println(
                    out_, "{}Public: {}", indent_.current_branch(), access_name(field.access()));
            }
            if (field.is_mutable) {
                const indent::guard g_ident{indent_, false};
                fmt::println(out_, "{}Mutable: true", indent_.current_branch());
            }

            const auto has_default{field.default_value.has_value()};
            const auto alignment{field.explicit_alignment()};
            const auto has_alignment{alignment.has_value()};
            {
                const indent::guard g_type{indent_, !has_default && !has_alignment};
                fmt::print(out_, "{}Type: ", indent_.current_branch());
                dump(field.explicit_type);
            }

            if (has_default) {
                const indent::guard g_val{indent_, !has_alignment};
                fmt::print(out_, "{}Default: ", indent_.current_branch());
                dump(*field.default_value);
            }

            if (has_alignment) {
                const indent::guard g_align{indent_, true};
                fmt::print(out_, "{}Alignment: ", indent_.current_branch());
                dump(*alignment);
            }
        });
    }

    dump_aggregate_tail(node);
}

// Safe to call with invalid ID in type dispatch
auto dumper::visit(stdx::option<node_id>, const union_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "UnionExpression");
    dump_region_params(node.region_params);

    const auto has_cfg{!node.cfg_groups.empty()};
    const auto has_members{!node.members.empty()};
    {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Extern: {}", indent_.current_branch(), node.is_extern);
    }
    {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Packed: {}", indent_.current_branch(), node.is_packed);
    }
    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Tag: ", indent_.current_branch());
        if (node.tag_type) {
            dump(*node.tag_type);
        } else if (node.backing_type) {
            fmt::print(out_, "none, backed by ");
            dump(*node.backing_type);
        } else {
            fmt::println(out_, "{}", node.tag == union_expr::tag_kind::INFERRED ? "enum" : "none");
        }
    }
    {
        const indent::guard g{indent_, !has_cfg && !has_members};
        fmt::println(out_, "{}Fields:", indent_.current_branch());
        dump_container(node.fields, [this](const union_expr::field& field) -> void {
            fmt::println(out_, "{}Field:", indent_.current_branch());
            {
                const indent::guard g_tag{indent_, false};
                fmt::print(out_, "{}Tag: ", indent_.current_branch());
                dump(field.name);
            }

            const auto alignment{field.explicit_alignment()};
            const auto has_alignment{alignment.has_value()};
            {
                const indent::guard g_result{indent_, !has_alignment};
                fmt::print(out_, "{}Type: ", indent_.current_branch());
                dump(field.explicit_type);
            }

            if (has_alignment) {
                const indent::guard g_align{indent_, true};
                fmt::print(out_, "{}Alignment: ", indent_.current_branch());
                dump(*alignment);
            }
        });
    }

    dump_aggregate_tail(node);
}

auto dumper::visit(stdx::option<node_id>, const interface_expr& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "InterfaceExpression");

    const auto has_assoc_types{!node.assoc_types.empty()};
    const auto has_assoc_consts{!node.assoc_consts.empty()};
    const auto has_methods{!node.methods.empty()};

    if (!node.requirements.empty()) {
        const indent::guard g{indent_, !has_assoc_types && !has_assoc_consts && !has_methods};
        fmt::println(out_, "{}Requires:", indent_.current_branch());
        dump_container(node.requirements, [this](const explicit_type_id& required) -> void {
            fmt::print(out_, "{}Interface: ", indent_.current_branch());
            dump(required);
        });
    }

    if (has_assoc_types) {
        const indent::guard g{indent_, !has_assoc_consts && !has_methods};
        fmt::println(out_, "{}AssociatedTypes:", indent_.current_branch());
        dump_container(node.assoc_types, [this](const interface_expr::assoc_type& at) -> void {
            fmt::println(out_, "{}AssociatedType:", indent_.current_branch());
            {
                const indent::guard g_name{indent_, false};
                fmt::print(out_, "{}Name: ", indent_.current_branch());
                dump(at.name);
            }
            {
                const indent::guard g_ann{indent_, !at.default_type.has_value()};
                fmt::print(out_, "{}Annotation: ", indent_.current_branch());
                dump(at.annotation);
            }
            if (at.default_type) {
                const indent::guard g_def{indent_, true};
                fmt::print(out_, "{}Default: ", indent_.current_branch());
                dump(*at.default_type);
            }
        });
    }

    if (has_assoc_consts) {
        const indent::guard g{indent_, !has_methods};
        fmt::println(out_, "{}AssociatedConsts:", indent_.current_branch());
        dump_container(node.assoc_consts, [this](const interface_expr::assoc_const& ac) -> void {
            fmt::println(out_, "{}AssociatedConst:", indent_.current_branch());
            {
                const indent::guard g_name{indent_, false};
                fmt::print(out_, "{}Name: ", indent_.current_branch());
                dump(ac.name);
            }
            {
                const indent::guard g_type{indent_, !ac.default_value.has_value()};
                fmt::print(out_, "{}Type: ", indent_.current_branch());
                dump(ac.explicit_type);
            }
            if (ac.default_value) {
                const indent::guard g_def{indent_, true};
                fmt::print(out_, "{}Default: ", indent_.current_branch());
                dump(*ac.default_value);
            }
        });
    }

    if (has_methods) {
        const indent::guard g{indent_, node.cfg_groups.empty()};
        fmt::println(out_, "{}Methods:", indent_.current_branch());
        dump_container(node.methods, [this](const interface_expr::method& m) -> void {
            const auto& fn{ast_.get_as<function_expr>(*m.signature)};
            fmt::println(out_,
                         "{}Method (kind: {}, visibility: {})",
                         indent_.current_branch(),
                         fn.is_type_expr ? "required" : "default",
                         m.access() == access_level::FILE         ? "sealed"
                         : m.access() == access_level::EVERYWHERE ? "pub"
                                                                  : access_name(m.access()));
            dump_attributes(m.attributes);
            {
                const indent::guard g_name{indent_, false};
                fmt::print(out_, "{}Name: ", indent_.current_branch());
                dump(m.name);
            }
            {
                const indent::guard g_sig{indent_, true};
                fmt::print(out_, "{}Signature: ", indent_.current_branch());
                dump(*m.signature);
            }
        });
    }

    if (!node.cfg_groups.empty()) {
        const indent::guard g{indent_, true};
        dump_cfg_groups(node.cfg_groups);
    }
}

auto dumper::visit(node_id, const while_loop_expr& while_expr) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "WhileLoopExpression{}", while_expr.is_unrolled ? " (unrolled)" : "");
    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Condition: ", indent_.current_branch());
        dump(while_expr.condition);
    }

    dump_capture("Payload Capture", while_expr.payload_capture, false);
    dump_capture("Else Capture", while_expr.else_capture, false);
    if (while_expr.continuation) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Continuation: ", indent_.current_branch());
        dump(*while_expr.continuation);
    }

    const auto has_non_break{while_expr.non_break.has_value()};
    {
        const indent::guard g{indent_, !has_non_break};
        fmt::print(out_, "{}Body: ", indent_.current_branch());
        dump(while_expr.block);
    }

    if (has_non_break) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Non-Break Clause: ", indent_.current_branch());
        dump(*while_expr.non_break);
    }
}

auto dumper::visit(node_id, const block_stmt& block) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "BlockStatement{}", block.is_comptime ? " (comptime)" : "");
    if (block.empty()) {
        const indent::guard g{indent_, true};
        fmt::println(out_, "{}<empty>", indent_.current_branch());
    } else {
        dump_node_list(block);
    }
}

auto dumper::visit(node_id, const break_stmt& break_stmt) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "BreakStatement");
    const auto has_expression{break_stmt.expression.has_value()};
    if (break_stmt.label) {
        const indent::guard g{indent_, !has_expression};
        fmt::print(out_, "{}Label: ", indent_.current_branch());
        dump(*break_stmt.label);
    }

    if (has_expression) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Value: ", indent_.current_branch());
        dump(*break_stmt.expression);
    }
}

auto dumper::visit(node_id, const cfg_stmt& cfg) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "{}", cfg.whole_file ? "CfgStatement (whole file)" : "CfgStatement");
    for (auto it{cfg.arms.begin()}; it != cfg.arms.end(); ++it) {
        const indent::guard g{indent_, std::next(it) == cfg.arms.end()};
        if (it->predicate) {
            fmt::print(out_, "{}Arm: ", indent_.current_branch());
            dump(*it->predicate);
        } else {
            fmt::println(out_, "{}Else:", indent_.current_branch());
        }

        for (auto item{it->items.begin()}; item != it->items.end(); ++item) {
            const indent::guard g2{indent_, std::next(item) == it->items.end()};
            fmt::print(out_, "{}", indent_.current_branch());
            dump(*item);
        }
    }
}

auto dumper::visit(node_id, const continue_stmt& continue_stmt) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "ContinueStatement");
    if (continue_stmt.label) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Label: ", indent_.current_branch());
        dump(*continue_stmt.label);
    }
}

auto dumper::visit(node_id, const decl_stmt& decl) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "DeclStatement");

    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Name: ", indent_.current_branch());
        dump(decl.name);
    }

    {
        const indent::guard g{indent_, false};
        fmt::println(out_,
                     "{}Modifiers: {}",
                     indent_.current_branch(),
                     magic_enum::enum_flags_name(decl.modifiers));
    }

    if (decl.extern_target) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Extern Target: ", indent_.current_branch());
        dump(*decl.extern_target);
    }

    if (decl.link_name) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Link Name: ", indent_.current_branch());
        dump(*decl.link_name);
    }

    dump_attributes(decl.attributes);

    const auto has_value{decl.value.has_value()};
    {
        const indent::guard g{indent_, !has_value};
        fmt::print(out_, "{}Type: ", indent_.current_branch());
        if (decl.explicit_type) {
            dump(*decl.explicit_type);
        } else {
            fmt::println(out_, "(inferred)");
        }
    }

    if (has_value) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Value: ", indent_.current_branch());
        dump(*decl.value);
    }
}

#define MAKE_BASIC_STMT_DUMP(NodeType, Name, FieldName, field)                \
    auto dumper::visit(node_id, const NodeType& node) -> void {               \
        PROFILE_FUNCTION();                                                   \
        fmt::println(out_, #Name);                                            \
        {                                                                     \
            const indent::guard g{indent_, true};                             \
            fmt::print(out_, "{}" #FieldName ": ", indent_.current_branch()); \
            dump(node.field);                                                 \
        }                                                                     \
    }

MAKE_BASIC_STMT_DUMP(defer_stmt, DeferStatement, Deferred, deferred)

auto dumper::visit(node_id, const errdefer_stmt& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "ErrdeferStatement");
    dump_capture("Capture", node.capture, false);
    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Deferred: ", indent_.current_branch());
        dump(node.deferred);
    }
}

MAKE_BASIC_STMT_DUMP(discard_stmt, DiscardStatement, Discarded, discarded)
MAKE_BASIC_STMT_DUMP(expr_stmt, ExpressionStatement, Expr, expression)

auto dumper::visit(node_id, const impl_stmt& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "ImplStatement");

    const auto has_params{!node.impl_params.empty()};
    const auto has_members{!node.members.empty()};

    {
        const indent::guard g{indent_, false};
        fmt::println(out_,
                     "{}Kind: {}",
                     indent_.current_branch(),
                     node.negative         ? "negative trait"
                     : node.interface_type ? "trait"
                                           : "inherent");
    }

    if (has_params) {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Parameters:", indent_.current_branch());
        dump_container(node.impl_params, [this](const function_expr::parameter& parameter) -> void {
            fmt::println(out_,
                         "{}Param{}:",
                         indent_.current_branch(),
                         parameter.is_comptime_written ? " (comptime)" : "");
            {
                const indent::guard g_name{indent_, false};
                fmt::print(out_, "{}Name: ", indent_.current_branch());
                dump(*parameter.name);
            }
            {
                const indent::guard g_type{indent_, true};
                fmt::print(out_, "{}Type: ", indent_.current_branch());
                dump(*parameter.explicit_type);
            }
        });
    }

    if (node.interface_type) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Interface: ", indent_.current_branch());
        dump(*node.interface_type);
    }

    dump_region_params(node.region_params);
    dump_where(node.where_clause);
    const auto has_cfg{!node.member_cfg_groups.empty()};
    {
        const indent::guard g{indent_, !has_members && !has_cfg};
        fmt::print(out_, "{}Target: ", indent_.current_branch());
        dump(node.target_type);
    }

    if (has_members) {
        const indent::guard g{indent_, !has_cfg};
        fmt::println(out_, "{}Members:", indent_.current_branch());
        dump_node_list(node.members);
    }
    if (has_cfg) {
        const indent::guard g{indent_, true};
        dump_cfg_groups(node.member_cfg_groups);
    }
}

auto dumper::visit(node_id id, const import_stmt& import_stmt) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "ImportStatement");
    {
        const indent::guard g{indent_, false};
        fmt::println(
            out_, "{}Public: {}", indent_.current_branch(), access_name(import_stmt::access(id)));
        if (import_stmt.is_c_header) {
            fmt::println(out_, "{}C header: true", indent_.current_branch());
        }
        if (const auto library{import_stmt.library(ast_)}; !library.empty()) {
            fmt::println(out_, "{}Linked from: {}", indent_.current_branch(), library);
        }
    }

    const auto has_alias{import_stmt.alias.has_value() || import_stmt.taken.has_value()};
    {
        const indent::guard g{indent_, !has_alias};
        if (import_stmt.payload.is<identifier_expr>()) {
            fmt::print(out_, "{}Library: ", indent_.current_branch());
        } else {
            fmt::print(out_, "{}File: ", indent_.current_branch());
        }
        dump(import_stmt.payload);
    }

    if (has_alias) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}{}: ", indent_.current_branch(), import_stmt.taken ? "Names" : "Alias");
        if (import_stmt.taken) {
            dump(**import_stmt.taken);
        } else {
            dump(*import_stmt.alias);
        }
    }
}

auto dumper::visit(node_id, const return_stmt& return_stmt) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "ReturnStatement");
    if (return_stmt.expression) {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Value: ", indent_.current_branch());
        dump(*return_stmt.expression);
    }
}

auto dumper::visit(node_id, const yield_stmt& node) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "YieldStatement");
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Value: ", indent_.current_branch());
    dump(node.value);
}

auto dumper::visit(node_id, const test_stmt& test) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "TestStatement");
    if (test.subject) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Subject: ", indent_.current_branch());
        dump(*test.subject);
    }
    if (test.description) {
        const indent::guard g{indent_, false};
        const auto&         string{ast_.get_as<string_expr>(**test.description)};
        fmt::println(out_, "{}Description: {}", indent_.current_branch(), string);
    }

    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Block: ", indent_.current_branch());
        dump(*test.block);
    }
}

#define MAKE_EXPLICIT_TYPE_DUMP(TypeData)                                \
    auto dumper::visit(explicit_type_id, const TypeData& type) -> void { \
        PROFILE_FUNCTION();                                              \
        fmt::print(out_, "{}", indent_.current_branch());                \
        visit(stdx::none, type);                                         \
    }

auto dumper::visit(explicit_type_id id, const identifier_expr& ident) -> void {
    PROFILE_FUNCTION();
    fmt::print(out_, "{}", indent_.current_branch());
    fmt::print(out_, "IdentifierExpression: {}", syntax::ascii_spelling(ident.name));
    if (id.get_token_type() == syntax::token_type_t::BUILTIN) {
        fmt::print(out_, " (builtin)");
    } else if (syntax::token_type::is_primitive(id.get_token_type())) {
        fmt::print(out_, " (primitive)");
    }
    fmt::println(out_, "");
}

MAKE_EXPLICIT_TYPE_DUMP(dot_expr)
MAKE_EXPLICIT_TYPE_DUMP(call_expr)

auto dumper::visit(explicit_type_id, const explicit_function_type& function) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_,
                 "{}{}FunctionExpression",
                 indent_.current_branch(),
                 function.is_dyn_fn    ? "DynFn "
                 : function.is_impl_fn ? "ImplFn "
                 : function.is_extern  ? "Extern "
                                       : "");
    dump_region_params(function.region_params);
    if (!function.parameter_types.empty()) {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Parameters:", indent_.current_branch());
        usize param_idx{0};
        dump_container(function.parameter_types, [&](explicit_type_id type) -> void {
            const auto name{
                param_idx < function.parameter_names.size()
                    ? ast_.get_as<identifier_expr>(function.parameter_names[param_idx]).name
                    : std::string_view{}};
            ++param_idx;
            fmt::println(out_,
                         "{}Param{}:",
                         indent_.current_branch(),
                         name.empty() ? std::string{} : fmt::format(" ({})", name));
            {
                const indent::guard g_type{indent_, true};
                fmt::print(out_, "{}Type: ", indent_.current_branch());
                dump(type);
            }
        });
    }

    {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Variadic: {}", indent_.current_branch(), function.variadic);
    }

    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Returns: ", indent_.current_branch());
        dump(function.explicit_return_type);
    }
}

auto dumper::visit(explicit_type_id, const explicit_type_id& recursive) -> void {
    PROFILE_FUNCTION();
    fmt::print(out_, "{}", indent_.current_branch());
    dump(recursive);
}

MAKE_EXPLICIT_TYPE_DUMP(struct_expr)
MAKE_EXPLICIT_TYPE_DUMP(enum_expr)
MAKE_EXPLICIT_TYPE_DUMP(union_expr)
MAKE_EXPLICIT_TYPE_DUMP(interface_expr)

auto dumper::visit(explicit_type_id, const explicit_array_type& array) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "{}ArrayType", indent_.current_branch());
    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Dimensions: ", indent_.current_branch());
        if (array.dimension) {
            dump(*array.dimension);
        } else {
            fmt::println(out_, "(slice)");
        }
    }

    {
        const indent::guard g{indent_, false};
        fmt::println(
            out_, "{}Null terminated: {}", indent_.current_branch(), array.null_terminated);
    }
    if (array.alignment) {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Alignment: ", indent_.current_branch());
        dump(*array.alignment);
    }

    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}", indent_.current_branch());
        dump(array.inner_explicit_type);
    }
}

auto dumper::visit(explicit_type_id id, const explicit_aligned_type& type) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "{}AlignedPointerType ({})", indent_.current_branch(), id.get_modifier());
    {
        const indent::guard g{indent_, false};
        fmt::print(out_, "{}Alignment: ", indent_.current_branch());
        dump(type.alignment);
    }
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}", indent_.current_branch());
    dump(type.pointee);
}

auto dumper::visit(explicit_type_id, const explicit_expr_type& type) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_, "{}ExprType", indent_.current_branch());
    const indent::guard g{indent_, true};
    fmt::print(out_, "{}Expr: ", indent_.current_branch());
    dump(type.expr);
}

auto dumper::visit(explicit_type_id, const explicit_dyn_type& dyn) -> void {
    PROFILE_FUNCTION();
    fmt::println(out_,
                 "{}{}",
                 indent_.current_branch(),
                 dyn.negated ? "NegatedBound"
                 : dyn.bare  ? "BoundType"
                             : "DynType");
    if (!dyn.assoc_bindings.empty()) {
        const indent::guard g{indent_, false};
        fmt::println(out_, "{}Bindings:", indent_.current_branch());
        dump_container(dyn.assoc_bindings,
                       [this](const explicit_dyn_type::assoc_binding& b) -> void {
                           fmt::println(out_, "{}Binding:", indent_.current_branch());
                           {
                               const indent::guard g_name{indent_, false};
                               fmt::print(out_, "{}Name: ", indent_.current_branch());
                               dump(b.name);
                           }
                           {
                               const indent::guard g_type{indent_, true};
                               fmt::print(out_, "{}Type: ", indent_.current_branch());
                               dump(b.type);
                           }
                       });
    }
    {
        const indent::guard g{indent_, true};
        fmt::print(out_, "{}Interface: ", indent_.current_branch());
        dump(dyn.interface_type);
    }
}

} // namespace ghoti::ast
