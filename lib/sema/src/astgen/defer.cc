#include <algorithm>
#include <ranges>
#include <utility>
#include <vector>

#include <gsl/util>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "module/sema/error.hh"
#include "sema/astgen/internal.hh"
#include "sema/uir/uir.hh"
#include "syntax/token_type.hh"

namespace ghoti::sema::astgen {

auto generator::push_defer(ast::node_id id, bool is_errdefer) -> void {
    auto& state{functions_.back()};
    if (!state.allows_defer) {
        report(location_of(id),
               sema::error::ILLEGAL_TOP_LEVEL_STATEMENT,
               "Cannot have {} outside of a function's scope",
               is_errdefer ? "errdefer" : "defer");
        return;
    }
    state.has_errdefer = state.has_errdefer || is_errdefer;
    if (is_errdefer) {
        const auto& errdefer{ast_.get_as<ast::errdefer_stmt>(id)};
        const auto  how{errdefer.capture ? errdefer.capture->modifier : ast::type_modifier{}};
        if (how.is_mutable_ref() || how.is_mutable_ptr() || how.is_volatile() || how.is_poly()) {
            report(location_of(id),
                   sema::error::ERRDEFER_MUTABLE_CAPTURE,
                   "errdefer capture cannot have a mutable modifier");
        }
    }
    state.defers.emplace_back<defer_entry>({
        .stmt        = id,
        .is_errdefer = is_errdefer,
        .visible_seq = seq_,
    });
}

auto generator::has_errdefers(usize height) const -> bool {
    const auto& defers{functions_.back().defers};
    return std::ranges::any_of(defers.begin() + static_cast<idiff>(height),
                               defers.end(),
                               [](const defer_entry& entry) { return entry.is_errdefer; });
}

auto generator::has_defers(usize height) const -> bool {
    const auto& defers{functions_.back().defers};
    return std::ranges::any_of(defers.begin() + static_cast<idiff>(height),
                               defers.end(),
                               [](const defer_entry& entry) { return !entry.local; });
}

auto generator::never_drops(ast::explicit_type_id type) -> bool {
    const auto how{type.get_modifier()};
    return (!how.is_value() && !how.is_volatile()) ||
           syntax::token_type::is_primitive(type.get_token_type());
}

auto generator::never_drops(const ast::decl_stmt& decl) -> bool {
    using enum ast::node_kind;
    if (decl.explicit_type) { return never_drops(*decl.explicit_type); }
    if (!decl.value) { return false; }
    switch (ast::node_id{*decl.value}.get_kind()) {
    case INT_LITERAL_EXPRESSION:
    case FLOAT_LITERAL_EXPRESSION:
    case BOOL_EXPRESSION:
    case STRING_EXPRESSION:
    case BINARY_EXPRESSION:
    case REFERENCE_EXPRESSION:
    case ADDRESS_OF_EXPRESSION:    return true;
    default:                       return false;
    }
}

auto generator::push_drop(ref local) -> void {
    if (functions_.empty()) { return; }
    auto& state{functions_.back()};
    if (!state.allows_defer) { return; }
    // Its own node is what a drop of it is found at
    const auto& src{out_.src_of(*as_inst(local))};
    const auto  node{src.as_opt<ast::node_id>()};
    if (!node) { return; }
    state.defers.emplace_back<defer_entry>({.stmt = *node, .visible_seq = seq_, .local = local});
}

auto generator::emit_drops(std::vector<ref>&          locals,
                           stdx::option<ref>          carried,
                           stdx::option<ast::node_id> at) -> void {
    if (locals.empty() || !at) { return; }
    DISCARD(add_pl(tag::drops, writer().ref_field(carried).refs_field(locals), *at));
    locals.clear();
}

auto generator::forget_defers(usize height) -> void {
    auto& defers{functions_.back().defers};
    defers.erase(defers.begin() + static_cast<idiff>(height), defers.end());
}

auto generator::end_arm(std::vector<inst_id>& body, usize height) -> void {
    if (functions_.empty()) { return; }
    if (functions_.back().defers.size() == height) { return; }
    // The arm's value leaves with it, so the captures drop once that is read
    const bool yielded{!body.empty() && out_.tag_of(body.back()) == tag::yield};
    const auto last{yielded ? stdx::option<inst_id>{body.back()} : stdx::none};
    if (last) { body.pop_back(); }
    {
        const body_guard guard{*this, body};
        const auto carried{last ? stdx::option<ref>{out_.data_of(*last).un.operand} : stdx::none};
        const auto leaves{carried && as_inst(*carried) ? carried : stdx::none};
        emit_defers(height, stdx::none, leaves);
    }
    if (last) { body.emplace_back(*last); }
    forget_defers(height);
}

auto generator::emit_defers(usize height, stdx::option<ref> residual, stdx::option<ref> carried)
    -> void {
    // Copied first, since a defer body's own defers push onto the same stack
    const auto&                    defers{functions_.back().defers};
    const std::vector<defer_entry> pending(defers.begin() + static_cast<idiff>(height),
                                           defers.end());
    std::vector<ref>               locals;
    stdx::option<ast::node_id>     dropped_at;
    for (const auto& entry : pending | std::views::reverse) {
        if (entry.local) {
            if (locals.empty()) { dropped_at.emplace(entry.stmt); }
            locals.emplace_back(*entry.local);
            continue;
        }
        if (entry.is_errdefer && !residual) { continue; }
        emit_drops(locals, carried, dropped_at);
        emit_defer(entry, residual);
    }
    emit_drops(locals, carried, dropped_at);
}

auto generator::emit_defer(const defer_entry& entry, stdx::option<ref> residual) -> void {
    // The copy sees what was declared when the defer was written, not what came after it
    hidden_.emplace_back(entry.visible_seq, seq_);
    auto&         state{functions_.back()};
    const auto    height{state.defers.size()};
    const auto    floor{std::exchange(state.target_floor, state.targets.size())};
    const auto    was_in_defer{std::exchange(state.in_defer, true)};
    const inst_id first{out_.instruction_count()};
    const auto    restore{gsl::finally([&, this] {
        hidden_.pop_back();
        functions_.back().target_floor = floor;
        functions_.back().in_defer     = was_in_defer;
        // What an errdefer captured is the caller's, so nothing here drops it
        forget_defers(height);
        out_.add_defer_copy(first, entry.stmt);
    })};

    if (entry.cursors) {
        const auto end{
            prelude_call(entry.stmt, "for_end", {borrow_slot(*entry.cursors, entry.stmt)})};
        DISCARD(await_value(entry.stmt, {end, false}));
        return;
    }
    if (!entry.is_errdefer) {
        DISCARD(stmt(ast_.get_as<ast::defer_stmt>(entry.stmt).deferred));
        return;
    }

    // Only a failure path copies an errdefer, and every failure path has a residual
    state.copied_errdefers.emplace_back(entry.stmt.get_index());
    const auto&       errdefer{ast_.get_as<ast::errdefer_stmt>(entry.stmt)};
    const scope_guard scoped{*this, scope_kind::BLOCK};
    const auto        name{errdefer.capture
                               ? ast_.get_as_opt<ast::identifier_expr>(errdefer.capture->payload)
                               : stdx::none};
    if (name) {
        // `|&e|` and `|^e|` borrow the residual instead of copying it
        auto       value{captured_residual(*residual, entry.stmt)};
        const auto how{errdefer.capture->modifier};
        if (how.is_ref() || how.is_ptr()) {
            const u32 bits{how.is_mutable_ref() || how.is_mutable_ptr() ? flags::MUT : 0U};
            value = add_pl(how.is_ref() ? tag::ref_of : tag::address_of,
                           writer().ref_field(value).u32_field(bits),
                           *errdefer.capture->payload);
        }

        // A pattern's hidden name is matched by the body, which takes it apart
        if (errdefer.capture->is_mut) {
            mutable_copy(name->name, value, ast::node_id{errdefer.capture->payload}, false);
        } else {
            DISCARD(declare(name->name,
                            location_of(*errdefer.capture->payload),
                            {.kind = binding_kind::VALUE, .value = value}));
        }
    }

    // Which exits skip it is settled once the body's moves are known
    if (!errdefer.deferred.any<ast::expr_stmt, ast::discard_stmt>()) {
        DISCARD(stmt(errdefer.deferred));
        return;
    }
    std::vector<inst_id> body;
    {
        const body_guard guard{*this, body};
        DISCARD(stmt(errdefer.deferred));
    }
    // One that can't take a value is never skipped, so it stays as it is
    const bool may_release{std::ranges::any_of(body, [&](inst_id inst) {
        const auto t{out_.tag_of(inst)};
        return t == tag::move || t == tag::field_call || t == tag::await_future;
    })};
    if (!may_release) {
        body_->insert(body_->end(), body.begin(), body.end());
        return;
    }
    DISCARD(add_pl(tag::release, writer().body_field(body), entry.stmt));
}

auto generator::captured_residual(ref residual, ast::node_id at) -> ref {
    // An `async fn`'s errdefer captures an `Option`, `.none` when it was cancelled
    if (!functions_.back().async_fn) { return residual; }
    const auto inst{as_inst(residual)};
    if (inst && out_.tag_of(*inst) == tag::cancel_residual) { return residual; }
    return add_un(tag::some_residual, residual, 0, at);
}

auto generator::check_uncopied_errdefers(usize height) -> void {
    const std::vector<defer_entry> pending(functions_.back().defers.begin() +
                                               static_cast<idiff>(height),
                                           functions_.back().defers.end());
    for (const auto& entry : pending) {
        if (!entry.is_errdefer || entry.local ||
            std::ranges::contains(functions_.back().copied_errdefers, entry.stmt.get_index())) {
            continue;
        }

        // The copy is never reached, so only what lowering it reports remains
        std::vector<inst_id> unused;
        const body_guard     guard{*this, unused};
        emit_defer(entry, to_ref(well_known::undefined));
    }
}

auto generator::emit_return(ast::node_id id, ref value) -> void {
    // The value is built before the defers run
    if (has_defers(0) && as_well_known(value) != well_known::void_value) {
        value = add_un(tag::ret_value, value, 0, id);
    }
    // A generator fails only through `?`, so ending it never runs its errdefers
    if (!has_errdefers(0) || functions_.back().generator) {
        emit_defers(0, stdx::none, value);
        DISCARD(add_un(tag::ret, value, 0, id));
        return;
    }

    // Whether the value fails is the return type's to say, so both paths are lowered
    const auto           failure{add_un(tag::ret_failure, value, 0, id)};
    const auto           failed{add_un(tag::failure_is_set, failure, 0, id)};
    std::vector<inst_id> on_failure;
    {
        const body_guard guard{*this, on_failure};
        const auto       residual{add_un(tag::failure_residual, failure, 0, id)};
        emit_defers(0, residual, value);
        DISCARD(add_un(tag::ret, value, 0, id));
    }
    std::vector<inst_id> on_success;
    {
        const body_guard guard{*this, on_success};
        emit_defers(0, stdx::none, value);
        DISCARD(add_un(tag::ret, value, 0, id));
    }
    DISCARD(add_pl(
        tag::condbr, writer().ref_field(failed).body_field(on_failure).body_field(on_success), id));
}

} // namespace ghoti::sema::astgen
