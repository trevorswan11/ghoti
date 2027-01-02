#include <algorithm>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/util>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/statement.hh"
#include "module/sema/error.hh"
#include "sema/astgen/internal.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema::astgen {

namespace {

constexpr std::string_view PRELUDE_MODULE{"builtin"};

[[nodiscard]] auto orders_bindings(scope_kind kind) noexcept -> bool {
    return kind == scope_kind::BLOCK || kind == scope_kind::FUNCTION || kind == scope_kind::TEST;
}

} // namespace

auto generator::push_scope(scope_kind kind) -> scope& {
    auto& added{*scopes_.emplace_back(stdx::make_box<scope>())};
    added.kind        = kind;
    added.is_boundary = kind == scope_kind::FUNCTION;
    return added;
}

auto generator::pop_scope() noexcept -> void { scopes_.pop_back(); }

auto generator::visible(const binding& b) const noexcept -> bool {
    if (b.seq == 0) { return true; }
    return std::ranges::none_of(
        hidden_, [&b](const auto& range) { return b.seq > range.first && b.seq <= range.second; });
}

auto generator::shadowed(std::string_view name, bool by_receiver) const
    -> stdx::option<source_location> {
    bool in_own_type{false};
    for (const auto& s : scopes_ | std::views::reverse | std::views::drop(1)) {
        in_own_type = in_own_type || s->is_aggregate || s->is_impl;
        const auto found{s->index.find(name)};
        if (found == s->index.end()) { continue; }

        // A field or a method is reached through an instance, so a bare name seldom means one
        const auto& b{s->bindings[found->second]};
        if (b.kind == binding_kind::FIELD || b.takes_self) { continue; }
        // The methods of a type declared in a method have receivers of their own
        if (by_receiver && b.is_receiver && in_own_type) { continue; }

        // A defer copy can't see what was declared after its defer, so that can't be shadowed
        if (visible(b)) { return b.at; }
    }
    return stdx::none;
}

namespace {

// Whether what `t` makes is a binding of its own, which its scope drops
[[nodiscard]] constexpr auto owns_storage(tag t) noexcept -> bool {
    return t == tag::let_value || t == tag::alloc_mut || t == tag::param || t == tag::bind;
}

} // namespace

auto generator::declare(std::string_view name, source_location at, binding b, bool may_shadow)
    -> bool {
    auto& current{*scopes_.back()};
    if (const auto found{current.index.find(name)}; found != current.index.end()) {
        report_redeclared(at,
                          sema::error::IDENTIFIER_REDECLARATION,
                          fmt::format("Redeclaration of symbol '{}'", name),
                          name,
                          current.bindings[found->second].at);
        return false;
    }
    // A shadowing name is still bound, so its uses don't each report a second error
    bool ok{true};
    if (const auto previous{may_shadow ? stdx::none : shadowed(name, b.is_receiver)}) {
        report_redeclared(at,
                          sema::error::SHADOWING_DECLARATION,
                          fmt::format("Attempt to shadow identifier '{}'", name),
                          name,
                          *previous);
        ok = false;
    } else if (!may_shadow && name == PRELUDE_MODULE) {
        report(at,
               sema::error::SHADOWING_DECLARATION,
               "Attempt to shadow identifier '{}', which the prelude declares",
               name);
        ok = false;
    }

    b.name = name;
    b.at   = at;
    b.seq  = next_seq();
    current.later.erase(name);
    current.index.emplace(name, static_cast<u32>(current.bindings.size()));
    current.bindings.emplace_back(b);
    if (const auto made{b.kind == binding_kind::VALUE || b.kind == binding_kind::PLACE
                            ? as_inst(b.value)
                            : stdx::none};
        made && b.drops && owns_storage(out_.tag_of(*made))) {
        push_drop(b.value);
    }
    return ok;
}

auto generator::declare_member(std::string_view name, source_location at, binding b) -> bool {
    auto& current{*scopes_.back()};
    if (const auto found{current.index.find(name)}; found != current.index.end()) {
        report_redeclared(at,
                          sema::error::IDENTIFIER_REDECLARATION,
                          fmt::format("Redeclaration of symbol '{}'", name),
                          name,
                          current.bindings[found->second].at);
        return false;
    }
    // A member may share an outer name, but not its own type's: `S.S` would be ambiguous
    if (current.is_aggregate && !current.type_name.empty() && name == current.type_name) {
        if (const auto previous{shadowed(name)}) {
            report_redeclared(at,
                              sema::error::SHADOWING_DECLARATION,
                              fmt::format("Attempt to shadow identifier '{}'", name),
                              name,
                              *previous);
            return false;
        }
    }

    b.name = name;
    b.at   = at;
    b.seq  = 0;
    current.index.emplace(name, static_cast<u32>(current.bindings.size()));
    current.bindings.emplace_back(b);
    return true;
}

auto generator::announce_later(const std::vector<ast::stmt_handle>& statements) -> void {
    auto& current{*scopes_.back()};
    for (const auto stmt : statements) {
        if (const auto decl{ast_.get_as_opt<ast::decl_stmt>(stmt)}) {
            const bool is_type{decl->value && decl->value->any<ast::struct_expr,
                                                               ast::union_expr,
                                                               ast::enum_expr,
                                                               ast::interface_expr>()};
            current.later.try_emplace(name_of(decl->name),
                                      later_declaration{location_of(decl->name), is_type});
        } else if (const auto import{ast_.get_as_opt<ast::import_stmt>(stmt)}) {
            if (const auto named{import->get_binding(ast_)}) {
                current.later.try_emplace(named->second,
                                          later_declaration{import_location(stmt, *import)});
            }
        }
    }
}

auto generator::lookup(std::string_view name) -> lookup_result {
    std::vector<gsl::not_null<scope*>> crossed;
    for (auto& s : scopes_ | std::views::reverse) {
        if (const auto found{s->index.find(name)}; found != s->index.end()) {
            const auto& b{s->bindings[found->second]};
            if (visible(b)) { return lookup_hit{b, std::move(crossed)}; }
            return used_before_declaration{b.at};
        }
        if (s->own_type && s->own_type->name == name) {
            return lookup_hit{*s->own_type, std::move(crossed)};
        }
        if (orders_bindings(s->kind)) {
            if (const auto later{s->later.find(name)}; later != s->later.end()) {
                used_before_declaration early{later->second.at};
                for (const auto& boundary : crossed) {
                    if (later->second.is_type && boundary->is_aggregate) {
                        early.from_type.emplace(boundary->type_name);
                    }
                }
                return early;
            }
        }
        if (s->is_boundary) { crossed.emplace_back(s.get()); }
    }
    return stdx::monostate{};
}

auto generator::capture_slot_of(scope& boundary, std::string_view name, capture_mode how) -> u32 {
    const auto merge{[&](capture_slot& slot) {
        slot.by_ref        = slot.by_ref || how.by_ref;
        slot.shared        = slot.shared || how.shared;
        slot.owned         = slot.owned || how.owned;
        slot.explicit_copy = slot.explicit_copy || how.explicit_copy;
        slot.moved         = slot.moved || how.moved;
        if (how.by_ref && !how.receiver) { slot.receiver_only = false; }
    }};
    if (const auto found{boundary.capture_index.find(name)};
        found != boundary.capture_index.end()) {
        merge(boundary.captures[found->second]);
        return found->second;
    }
    const auto   index{static_cast<u32>(boundary.captures.size())};
    capture_slot slot{.name = name};
    merge(slot);
    boundary.captures.emplace_back(slot);
    boundary.capture_index.emplace(name, index);
    return index;
}

auto generator::capture_ref(const lookup_hit& hit, use u, const source& src) -> ref {
    const auto name{hit.found.name};

    enum class need : u8 {
        NONE,
        SHARED,
        MUT,
    };
    std::vector<capture_mode> modes(hit.crossed.size());
    need                      demand{need::NONE};
    for (usize i{0}; i < hit.crossed.size(); ++i) {
        const auto& boundary{*hit.crossed[i]};
        auto&       mode{modes[i]};
        if (boundary.is_aggregate) {
            demand = need::NONE;
            continue;
        }
        if (const auto listed{boundary.listed.find(name)}; listed != boundary.listed.end()) {
            switch (listed->second.how) {
            case ast::closure_capture::mode::COPY:
                mode.explicit_copy = true;
                demand             = need::NONE;
                break;
            case ast::closure_capture::mode::MOVE:
                mode.explicit_copy = true;
                mode.moved         = true;
                demand             = need::NONE;
                break;
            case ast::closure_capture::mode::MOVE_OWNED:
                mode.owned = true;
                mode.moved = true;
                demand     = need::NONE;
                break;
            case ast::closure_capture::mode::OWNED:
                mode.owned = true;
                demand     = need::NONE;
                break;
            case ast::closure_capture::mode::SHARED:
                mode.shared = true;
                demand      = need::SHARED;
                break;
            case ast::closure_capture::mode::SHARED_MUT:
                mode.by_ref = true;
                demand      = need::MUT;
                break;
            }
            continue;
        }
        if (boundary.mutated.contains(name) || demand == need::MUT) {
            mode.by_ref = true;
            demand      = need::MUT;
        } else if (boundary.receivers.contains(name)) {
            mode.by_ref   = true;
            mode.receiver = true;
            demand        = need::NONE;
        } else if (demand == need::SHARED) {
            mode.shared = true;
        }
    }

    // Only a variable, or a boundary's own copy it may change, can be written through
    bool placeable{hit.found.kind == binding_kind::PLACE};
    for (usize i{hit.crossed.size()}; i-- > 0;) {
        const auto& boundary{*hit.crossed[i]};
        auto&       mode{modes[i]};
        if (mode.by_ref && !placeable) {
            if (const auto listed{boundary.listed.find(name)};
                listed != boundary.listed.end() &&
                reported_listings_.emplace(listed->second.at.line, listed->second.at.column)
                    .second) {
                const auto inst{as_inst(hit.found.value)};
                const bool param{inst && out_.tag_of(*inst) == tag::param};
                if (param) {
                    report(listed->second.at,
                           sema::error::ASSIGNMENT_TO_CONST,
                           "Cannot capture '{}' by '&mut': a closure can't write a parameter; copy "
                           "it into a 'let mut' first",
                           name);
                } else {
                    report(listed->second.at,
                           sema::error::ASSIGNMENT_TO_CONST,
                           "Cannot capture '{}' by '&mut': it isn't a 'let mut', or an enclosing "
                           "closure holds a copy of it that it can't change",
                           name);
                }
            }
            mode.by_ref   = false;
            mode.receiver = false;
        }
        placeable = !boundary.is_aggregate && (mode.by_ref || mode.owned);
    }

    u32  innermost{0};
    bool innermost_by_ref{false};
    for (usize i{hit.crossed.size()}; i-- > 0;) {
        const auto boundary{hit.crossed[i]};
        innermost        = capture_slot_of(*boundary, name, modes[i]);
        innermost_by_ref = boundary->captures[innermost].by_ref;
        if (only_typed(*boundary)) { continue; }

        // A type's capture read for a slice's `.len` still needs the slice
        auto& slot{boundary->captures[innermost]};
        slot.reads_len   = slot.reads_len || reading_len_;
        slot.reads_value = slot.reads_value || !reading_len_ || boundary->is_aggregate;
    }

    const auto captured{add_un(tag::capture, {}, innermost, src)};
    if (innermost_by_ref && u == use::VALUE) { return add_un(tag::load, captured, 0, src); }
    return captured;
}

auto generator::bound_value(const binding& b, source src) -> ref {
    if (!b.is_own_type) { return b.value; }
    return add_un(tag::own_type, {}, std::to_underlying(*as_inst(b.value)), std::move(src));
}

auto generator::only_typed(const scope& boundary) const -> bool {
    if (!typing_depth_) { return false; }
    const auto at{
        std::ranges::find_if(scopes_, [&](const auto& s) { return s.get() == &boundary; })};
    return std::cmp_less(at - scopes_.begin(), *typing_depth_);
}

auto generator::outer_captures(const scope& boundary, source src) -> std::vector<ref> {
    std::vector<ref> refs;
    refs.reserve(boundary.captures.size());
    for (const auto& slot : boundary.captures) {
        if (slot.init) {
            refs.emplace_back(*slot.init);
            continue;
        }
        const auto found{lookup(slot.name)};
        const auto hit{found.as_opt<lookup_hit>()};
        if (!hit) {
            refs.emplace_back(to_ref(well_known::undefined));
            continue;
        }

        const auto value{[&] -> ref {
            const bool borrows{slot.by_ref || slot.shared};
            const auto wanted{borrows ? use::PLACE : use::VALUE};
            if (!hit->crossed.empty()) { return capture_ref(*hit, wanted, src); }
            const auto& b{hit->found};
            // A `move x` capture takes the binding's value, which leaves it undefined out here
            if (slot.moved && !borrows) { return add_un(tag::move, b.value, 0, src); }
            const bool load{b.kind == binding_kind::PLACE && !borrows};
            return load ? add_un(tag::load, b.value, 0, src) : bound_value(b, src);
        }};

        if (slot.reads_value || slot.moved) {
            refs.emplace_back(value());
            continue;
        }

        // What the boundary only measures or types, the boundaries it passes through do too
        const auto outer_len{std::exchange(reading_len_, slot.reads_len)};
        const auto outer_depth{typing_depth_};
        if (!slot.reads_len) { typing_depth_.emplace(scopes_.size()); }
        const auto restore{gsl::finally([&] {
            reading_len_  = outer_len;
            typing_depth_ = outer_depth;
        })};
        if (!boundary.is_aggregate) {
            refs.emplace_back(value());
            continue;
        }

        // A type that only names a value's type captures the type, known even for a runtime value
        std::vector<inst_id> operand;
        {
            const body_guard guard{*this, operand};
            yields(value(), src);
        }
        refs.emplace_back(add_pl(tag::type_of, writer().count(1).body_field(operand), src));
    }
    return refs;
}

auto generator::in_function() const noexcept -> bool {
    return !functions_.empty() && functions_.back().allows_return;
}

auto generator::in_test() const noexcept -> bool {
    return std::ranges::any_of(scopes_, [](const auto& s) { return s->kind == scope_kind::TEST; });
}

} // namespace ghoti::sema::astgen
