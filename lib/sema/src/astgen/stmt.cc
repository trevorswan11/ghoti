#include <string_view>
#include <vector>

#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "module/sema/error.hh"
#include "sema/astgen/internal.hh"
#include "sema/uir/uir.hh"

namespace ghoti::sema::astgen {

auto generator::stmt(ast::stmt_handle h) -> bool {
    const step_scope scope{*this};
    const auto       id{ast::node_id{h}};
    // What the statement makes and names nothing by is gone as it ends
    const bool makes_values{
        id.any<ast::expr_stmt,
               ast::discard_stmt,
               ast::break_stmt,
               ast::return_stmt,
               ast::yield_stmt>() ||
        (id.is<ast::decl_stmt>() &&
         !ast_.get_as<ast::decl_stmt>(id).has_modifier(ast::decl_modifiers::COMPTIME))};
    const auto temps{makes_values ? open_temps(id) : stdx::none};
    const bool diverged{stmt_inner(h)};
    close_temps(temps);
    return diverged;
}

auto generator::close_step_frame() -> void {
    auto frame{std::move(step_frames_.back())};
    step_frames_.pop_back();
    for (const auto& [name, at] : frame.stepped) {
        if (frame.uses[name] <= 1) { continue; }
        report(at,
               sema::error::STEPPED_VARIABLE_REUSED,
               "'{}' is stepped here and also used elsewhere in the same expression, which has "
               "no order to rely on; split it into separate statements",
               name);
    }
}

auto generator::stmt_inner(ast::stmt_handle h) -> bool {
    const ast::node_id id{h};
    using ast::node_kind;
    switch (id.get_kind()) {
    case node_kind::DECL_STATEMENT: local_decl(id, ast_.get_as<ast::decl_stmt>(id)); return false;
    case node_kind::EXPRESSION_STATEMENT: {
        const auto expression{ast_.get_as<ast::expr_stmt>(id).expression};
        statement_expr(expression, id);
        return expression.is<ast::unreachable_expr>();
    }
    case node_kind::BLOCK_STATEMENT: {
        const auto& block{ast_.get_as<ast::block_stmt>(id)};
        const auto  body{scoped_block(ast::block_handle{id})};
        DISCARD(add_pl(block.is_comptime ? tag::block_comptime : tag::block,
                       writer().str_field({}).body_field(body),
                       id));
        return false;
    }
    case node_kind::BREAK_STATEMENT: break_stmt(id, ast_.get_as<ast::break_stmt>(id)); return true;
    case node_kind::CONTINUE_STATEMENT:
        continue_stmt(id, ast_.get_as<ast::continue_stmt>(id));
        return true;
    case node_kind::RETURN_STATEMENT:
        return_stmt(id, ast_.get_as<ast::return_stmt>(id));
        return true;
    case node_kind::YIELD_STATEMENT: yield_stmt(id, ast_.get_as<ast::yield_stmt>(id)); return false;
    case node_kind::DEFER_STATEMENT:
    case node_kind::ERRDEFER_STATEMENT: push_defer(id, id.is<ast::errdefer_stmt>()); return false;
    case node_kind::DISCARD_STATEMENT:
        DISCARD(add_un(tag::discard, expr(ast_.get_as<ast::discard_stmt>(id).discarded), 0, id));
        return false;
    case node_kind::IMPORT_STATEMENT: {
        const auto& import{ast_.get_as<ast::import_stmt>(id)};
        if (auto written{ast::access_prefix(ast::import_stmt::access(id))}; !written.empty()) {
            written.remove_suffix(1);
            report(location_of(id),
                   sema::error::ILLEGAL_LOCAL_DECL_MODIFIER,
                   "Modifier '{}' cannot be used on an import local to a function or a test",
                   written);
        }
        const auto index{add_import(id, import)};
        const auto value{add_un(tag::import, stdx::none, std::to_underlying(index), id)};
        if (const auto named{import.get_binding(ast_)}) {
            note_declared(ast::node_id{named->first});
            DISCARD(declare(named->second,
                            import_location(id, import),
                            {.kind      = binding_kind::VALUE,
                             .value     = value,
                             .name_node = ast::node_id{named->first}}));
        }
        return false;
    }
    case node_kind::TEST_STATEMENT:
        report(location_of(id),
               sema::error::ILLEGAL_TEST_LOCATION,
               "Tests must be at the top level of a file or in a struct, union or enum declared "
               "there");
        return false;
    case node_kind::IMPL_STATEMENT: {
        // An impl is a module-level item wherever it's written
        const decl_info d{.kind = decl_kind::IMPL, .node = id};
        const auto      index{out_.add_decl(d)};
        out_.root_namespace_mut().decls.emplace_back(index);
        lower_impl(index, ast_.get_as<ast::impl_stmt>(id));
        return false;
    }
    case node_kind::CFG_STATEMENT:
        return block_statements(selected_items(id, ast_.get_as<ast::cfg_stmt>(id)));
    default: UNREACHABLE("every statement kind has a lowering");
    }
}

auto generator::block_statements(const std::vector<ast::stmt_handle>& statements) -> bool {
    bool diverged{false};
    for (const auto statement : statements) { diverged = stmt(statement) || diverged; }
    return diverged;
}

auto generator::scoped_block(ast::block_handle h, scope_kind kind) -> std::vector<inst_id> {
    const scope_guard scoped{*this, kind};
    return block_in_current_scope(h);
}

auto generator::block_in_current_scope(ast::block_handle h) -> std::vector<inst_id> {
    const auto& block{ast_.get_as<ast::block_stmt>(h)};
    const auto  statements{spliced(block.statements)};
    announce_later(statements);

    const auto&          state{functions_.back()};
    const auto           height{state.defers.size()};
    std::vector<inst_id> body;
    {
        const body_guard guard{*this, body};
        if (!block_statements(statements)) { emit_defers(height, stdx::none); }
    }
    check_uncopied_errdefers(height);
    forget_defers(height);
    return body;
}

auto generator::local_decl(ast::node_id id, const ast::decl_stmt& decl) -> void {
    check_decl_modifiers(id, decl, in_function());
    using ast::decl_modifiers;
    const auto name{name_of(decl.name)};
    const auto type_ref{optional_type(decl.explicit_type)};
    const bool is_comptime{decl.has_modifier(decl_modifiers::COMPTIME)};
    const bool is_mut{decl.has_modifier(decl_modifiers::MUT)};

    binding    b{};
    const auto initializes_fn{decl.value ? ast_.get_as_opt<ast::function_expr>(*decl.value)
                                         : stdx::none};

    // A literal takes its function-only attributes, the local keeps the rest
    std::vector<inst_id> attrs;
    lower_attributes(
        decl.attributes, initializes_fn ? stdx::option<bool>{false} : stdx::none, attrs, true);
    if (!is_mut && initializes_fn) {
        // A local function can call itself, so its name is bound before its body
        const auto inst{reserve(id)};
        note_declared(decl.name);
        DISCARD(declare(name,
                        location_of(decl.name),
                        {.kind      = binding_kind::VALUE,
                         .value     = inst_ref(inst),
                         .name_node = ast::node_id{decl.name}}));
        const ast::node_id value_node{*decl.value};
        if (!is_comptime) {
            const auto init{lower_deriving_function(*decl.value, *initializes_fn, decl)};
            fill_pl(inst,
                    tag::let_value,
                    writer().str_field(name).ref_field(type_ref).ref_field(init).body_field(attrs));
            // A closure drops what it owns, which only one that captures anything can
            if (const auto made{as_inst(init)}; made && out_.tag_of(*made) == tag::closure) {
                push_drop(inst_ref(inst));
            }
            return;
        }
        std::vector<inst_id> value;
        {
            const body_guard guard{*this, value};
            pending_fn_marks_ = marks_of(decl);
            yields(lower_deriving_function(*decl.value, *initializes_fn, decl), value_node);
        }
        fill_pl(inst,
                tag::const_local,
                writer().str_field(name).ref_field(type_ref).body_field(value).body_field(attrs));
        return;
    }

    initializing_.emplace_back(name, location_of(decl.name));
    if (is_comptime && !is_mut) {
        std::vector<inst_id> value;
        if (decl.value) {
            const body_guard guard{*this, value};
            const auto       initializer{*decl.value};
            ref              result{};
            if (const auto fn{ast_.get_as_opt<ast::function_expr>(initializer)}) {
                pending_fn_marks_ = marks_of(decl);
                result            = lower_deriving_function(initializer, *fn, decl);
            } else {
                if (initializer.any<ast::struct_expr,
                                    ast::union_expr,
                                    ast::enum_expr,
                                    ast::interface_expr>()) {
                    pending_type_name_ = name;
                    pending_own_type_.emplace(binding{.name        = name,
                                                      .at          = location_of(decl.name),
                                                      .name_node   = ast::node_id{decl.name},
                                                      .is_own_type = true});
                }
                // A type declared in a body takes its attributes as a module's does
                pending_pinned_   = pins_struct(decl);
                pending_marks_    = marks_of(decl);
                pending_declared_ = keeps_declared_layout(decl);
                pending_derives_  = nested_derives(decl);
                result            = expr(initializer);
                pending_derives_.clear();
                pending_type_name_ = {};
                pending_own_type_.reset();
                pending_pinned_   = false;
                pending_marks_    = {};
                pending_declared_ = false;
            }
            yields(result, initializer);
        }
        b = {.kind  = binding_kind::VALUE,
             .value = add_pl(
                 tag::const_local,
                 writer().str_field(name).ref_field(type_ref).body_field(value).body_field(attrs),
                 id)};
    } else if (is_mut) {
        DISCARD(derives_apply(decl));
        const auto slot{add_pl(is_comptime ? tag::alloc_comptime : tag::alloc_mut,
                               writer().str_field(name).ref_field(type_ref).body_field(attrs),
                               id)};
        if (decl.value) { DISCARD(add_bin(tag::store, slot, expr(*decl.value), id)); }
        b = {.kind = binding_kind::PLACE, .value = slot};
    } else {
        DISCARD(derives_apply(decl));
        const auto init{decl.value ? expr(*decl.value) : to_ref(well_known::undefined)};
        b = {.kind  = binding_kind::VALUE,
             .value = add_pl(
                 tag::let_value,
                 writer().str_field(name).ref_field(type_ref).ref_field(init).body_field(attrs),
                 id)};
    }
    initializing_.pop_back();
    b.name_node = ast::node_id{decl.name};
    b.drops     = !never_drops(decl);
    note_declared(decl.name);
    DISCARD(declare(name, location_of(decl.name), b));
}

auto generator::find_target(ast::node_id                                id,
                            const stdx::option<ast::identifier_handle>& label,
                            bool                                        loops_only,
                            std::string_view stmt_name) -> stdx::option<jump_target> {
    // A label a jump names is a use of the block or loop that declares it
    if (label) {
        const auto found{lookup(name_of(*label))};
        const auto hit{found.as_opt<lookup_hit>()};
        if (hit && hit->found.kind == binding_kind::LABEL) {
            note_name(ast::node_id{*label}, hit->found);
        }
    }

    const auto& state{functions_.back()};
    const auto  report_unknown{[&] {
        // A defer body runs at an exit, where no loop of its own is open
        if (state.in_defer && !label) {
            report(location_of(id),
                   sema::error::DEFER_BODY_JUMP,
                   "cannot '{}' from inside a 'defer' body",
                   stmt_name);
            return;
        }

        if (label) {
            report(location_of(*label),
                   sema::error::ILLEGAL_CONTROL_FLOW,
                   "Labeled {} statements must be used with a known label",
                   stmt_name);
        } else if (loops_only) {
            report(location_of(id),
                   sema::error::ILLEGAL_CONTROL_FLOW,
                   "Cannot continue outside of a loop");
        } else {
            report(location_of(id),
                   sema::error::ILLEGAL_CONTROL_FLOW,
                   "Cannot break outside of a loop; a block is left with a labeled `break :label`");
        }
    }};

    for (usize i{state.targets.size()}; i-- > 0;) {
        if (label && state.targets[i].label.value_or(std::string_view{}) != name_of(*label)) {
            continue;
        }
        // An unlabeled `break` or `continue` leaves the innermost loop, never a block, as in Zig
        if (!label && !state.targets[i].is_loop) { continue; }
        if (loops_only && !state.targets[i].is_loop) {
            if (!label) { continue; }
            // `continue :blk` on a plain block continues the loop around the block
            while (i > 0 && !state.targets[i].is_loop) { --i; }
            if (!state.targets[i].is_loop) { break; }
        }
        const auto& target{state.targets[i]};
        if (i < state.target_floor) {
            report(location_of(id),
                   sema::error::DEFER_BODY_JUMP,
                   "cannot '{}' from inside a 'defer' body",
                   stmt_name);
            return stdx::none;
        }
        return target;
    }
    report_unknown();
    return stdx::none;
}

auto generator::break_stmt(ast::node_id id, const ast::break_stmt& node) -> void {
    const auto target{find_target(id, node.label, false, "break")};
    const auto value{node.expression ? expr(*node.expression) : to_ref(well_known::void_value)};
    if (!target) { return; }
    emit_defers(target->defer_height, stdx::none, value);
    DISCARD(add_bin(tag::break_to, inst_ref(target->inst), value, id));
}

auto generator::continue_stmt(ast::node_id id, const ast::continue_stmt& node) -> void {
    const auto target{find_target(id, node.label, true, "continue")};
    if (!target) { return; }
    if (target->unwrapped_none) {
        report(location_of(id),
               sema::error::ILLEGAL_CONTROL_FLOW,
               "The `else` of a loop runs once its condition unwrapped nothing, so there is no "
               "turn to `continue`; put the loop in another one to start it again");
        return;
    }
    emit_defers(target->repeat_height.value_or(target->defer_height), stdx::none);
    DISCARD(add_un(tag::repeat, inst_ref(target->inst), 0, id));
}

auto generator::yield_stmt(ast::node_id id, const ast::yield_stmt& node) -> void {
    const auto value{expr(node.value)};
    if (!in_function() || !functions_.back().generator) {
        report(location_of(id),
               sema::error::ILLEGAL_CONTROL_FLOW,
               "`yield` belongs in the body of a `gen fn` or `async gen fn`");
        return;
    }
    if (functions_.back().in_defer) {
        report(location_of(id),
               sema::error::DEFER_BODY_JUMP,
               "cannot 'yield' from inside a 'defer' body");
        return;
    }

    // Dropping it here runs the pending defers, and an async one's errdefers with `.none`
    std::vector<inst_id> cancel;
    {
        const body_guard guard{*this, cancel};
        const bool       cancels{functions_.back().async_fn && has_errdefers(0)};
        emit_defers(0, cancels ? stdx::option<ref>{add(tag::cancel_residual, {}, id)} : stdx::none);
    }
    DISCARD(add_pl(tag::gen_yield, writer().ref_field(value).body_field(cancel), id));
}

auto generator::await_expr(ast::node_id id, const ast::await_expr& node) -> ref {
    // A future in a place is polled there; any other is stored in the frame first
    const auto future{place(node.operand, use::MUTATE)};
    if (!awaits_in_async(id)) { return add(tag::poison, {}, id); }
    return await_value(id, future);
}

auto generator::awaits_in_async(ast::node_id id) -> bool {
    if (!in_function() || !functions_.back().async_fn) {
        if (in_function() && functions_.back().generator) {
            report(location_of(id),
                   sema::error::ILLEGAL_CONTROL_FLOW,
                   "A `gen fn` can't wait for a future, so it can't `.await` one");
        } else {
            report(location_of(id),
                   sema::error::ILLEGAL_CONTROL_FLOW,
                   "`.await` belongs in an `async fn`; outside one, run the future with "
                   "`std.async.block_on`");
        }
        return false;
    }
    return true;
}

auto generator::await_value(ast::node_id id, place_result future) -> ref {
    // Cancelling here runs the pending defers and errdefers, except inside a `defer`, which isn't
    std::vector<inst_id> cancel;
    const bool           cleanup{functions_.back().in_defer};
    if (!cleanup) {
        const body_guard guard{*this, cancel};
        const auto cancelled{has_errdefers(0) ? stdx::option<ref>{add(tag::cancel_residual, {}, id)}
                                              : stdx::none};
        emit_defers(0, cancelled);
    }
    return add_pl(tag::await_future,
                  writer()
                      .ref_field(future.value)
                      .u32_field((future.is_place ? flags::PLACE : 0U) |
                                 (cleanup ? flags::AWAIT_CLEANUP : 0U))
                      .body_field(cancel),
                  id);
}

auto generator::return_stmt(ast::node_id id, const ast::return_stmt& node) -> void {
    // A `@[move_only]` or `@[must_release]` function marks the aggregate it returns
    const bool returns_aggregate{
        node.expression &&
        node.expression->any<ast::struct_expr, ast::union_expr, ast::enum_expr>()};
    if (returns_aggregate) {
        pending_marks_ = returned_marks_;
        marked_result_ = true;
    }
    if (returns_aggregate && !returned_derives_.empty()) {
        pending_derives_  = returned_derives_;
        derives_returned_ = true;
    }
    const auto value{node.expression ? expr(*node.expression) : to_ref(well_known::void_value)};
    pending_marks_ = {};
    pending_derives_.clear();
    if (!in_function()) {
        report(location_of(id),
               sema::error::ILLEGAL_CONTROL_FLOW,
               "Cannot return outside of a function");
        return;
    }
    if (functions_.back().in_defer) {
        report(location_of(id),
               sema::error::DEFER_BODY_JUMP,
               "cannot 'return' from inside a 'defer' body");
        return;
    }
    if (functions_.back().generator && node.expression) {
        report(location_of(id),
               sema::error::RETURN_TYPE_MISMATCH,
               "A `gen fn` returns nothing: `yield` the value, then `return;` to finish");
        return;
    }
    emit_return(id, value);
}

namespace {

[[nodiscard]] auto is_statement_form(const ast::AST& tree, ast::expr_handle expr) -> bool {
    if (const auto cx{tree.get_as_opt<ast::comptime_expr>(expr)}) {
        return is_statement_form(tree, cx->rhs);
    }

    switch (expr.get_kind()) {
    case ast::node_kind::ASSIGNMENT_EXPRESSION:
    case ast::node_kind::STEP_EXPRESSION:
    case ast::node_kind::IF_EXPRESSION:
    case ast::node_kind::MATCH_EXPRESSION:
    case ast::node_kind::WHILE_LOOP_EXPRESSION:
    case ast::node_kind::DO_WHILE_LOOP_EXPRESSION:
    case ast::node_kind::FOR_LOOP_EXPRESSION:
    case ast::node_kind::INFINITE_LOOP_EXPRESSION:
    case ast::node_kind::LABEL_EXPRESSION:
    case ast::node_kind::FUNCTION_EXPRESSION:
    case ast::node_kind::STRUCT_EXPRESSION:
    case ast::node_kind::UNION_EXPRESSION:
    case ast::node_kind::ENUM_EXPRESSION:
    case ast::node_kind::INTERFACE_EXPRESSION:     return true;
    default:                                       return false;
    }
}

} // namespace

auto generator::statement_expr(ast::expr_handle expression, ast::node_id at) -> void {
    const ast::node_id id{expression};
    statement_arms_ = id.any<ast::if_expr, ast::match_expr>();
    const auto value{expr(expression)};
    statement_arms_ = false;
    if (is_statement_form(ast_, expression)) { return; }

    // A builtin's result is its own to check, and a call's may be discardable
    ast::node_id called{id};
    if (const auto cx{ast_.get_as_opt<ast::comptime_expr>(called)}) { called = *cx->rhs; }
    const auto call{ast_.get_as_opt<ast::call_expr>(called)};
    if (call && call->function.get_builtin()) { return; }
    DISCARD(add_un(tag::unused, value, call ? 1U : 0U, at));
}

} // namespace ghoti::sema::astgen
