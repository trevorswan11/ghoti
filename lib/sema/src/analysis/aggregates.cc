#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "attributes.hh"
#include "callables.hh"
#include "decls.hh"
#include "drops.hh"
#include "dyn.hh"
#include "gir/const_value.hh"
#include "gir/layout.hh"
#include "impls.hh"
#include "index.hh"
#include "init.hh"
#include "method_sets.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "module/sema/side_tables.hh"
#include "modules.hh"
#include "packed.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/comptime.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "stdx/assert.hh"
#include "support/arena.hh"
#include "support/big_int.hh"
#include "support/int128.hh"
#include "synthesized.hh"
#include "target/info.hh"
#include "types.hh"
#include "types/aggregates.hh"
#include "types/alignment.hh"
#include "types/conversions.hh"
#include "types/held.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/numbers.hh"
#include "types/ownership.hh"
#include "types/type.hh"
#include "types/valid_range.hh"

namespace ghoti::sema::analysis {

namespace {

// The declared name of each field or variant in `items`
template <typename Item>
[[nodiscard]] auto
declared_names(ghoti::arena& arena, const mod::module_t& owner, gsl::span<const Item> items)
    -> gsl::span<const std::string_view> {
    const auto names{arena.make_span<std::string_view>(items.size())};
    for (usize i{0}; i < items.size(); ++i) {
        names[i] = owner.ast.get_as<ast::identifier_expr>(items[i].name).name;
    }
    return names;
}

// Keeps nominal keys apart from the keys of types that carry a real symbol table index
constexpr u64   NOMINAL_MARKER{0x7569725f6e6f6d69};
constexpr usize NOMINAL_TABLE_BASE{usize{1} << (sizeof(usize) == 8 ? 48U : 30U)};
// Nested by-value aggregates each recurse on the native stack, so keep this well below it
constexpr usize MAX_FIELDS_DEPTH{64};

// The items with each `@cfg` group's selected arm spliced in where AstGen put them
template <typename Item, typename Group>
[[nodiscard]] auto spliced_items(const std::vector<Item>&           items,
                                 const std::vector<Group>&          groups,
                                 gsl::span<const stdx::option<u32>> arms) -> std::vector<Item> {
    std::vector<Item> out{items};
    usize             offset{0};
    for (usize g{0}; g < groups.size() && g < arms.size(); ++g) {
        if (!arms[g]) { continue; }
        const auto& arm{groups[g].arms[*arms[g]]};
        const auto  at{static_cast<idiff>(groups[g].position + offset)};
        out.insert(out.begin() + at, arm.items.begin(), arm.items.end());
        offset += arm.items.size();
    }

    return out;
}

[[nodiscard]] auto default_name(types::type_kind kind) -> std::string_view {
    switch (kind) {
    case types::type_kind::UNION:     return "union";
    case types::type_kind::ENUM:      return "enum";
    case types::type_kind::INTERFACE: return "interface";
    case types::type_kind::OPAQUE:    return "opaque";
    default:                          return "struct";
    }
}

// The record's capture list, skipped. Captures make a type depend on the body it is written in
[[nodiscard]] auto skip_captures(record_reader& rec) -> u32 {
    const auto count{rec.count()};
    for (u32 i{0}; i < count; ++i) { rec.skip_ref().skip_u32().skip_str(); }

    return count;
}

// The AST expression a type instruction was lowered from, which may be written as a type
template <typename Expr>
[[nodiscard]] auto ast_of(const unit& u, const source& src) -> const Expr& {
    return src.visit(
        [&](const auto& id) -> const Expr& { return u.source->ast.template get_as<Expr>(id); });
}

} // namespace

auto nominal_key_hash::operator()(const nominal_key& key) const noexcept -> u64 {
    stdx::hasher h{key.unit};
    h.combine(std::to_underlying(key.inst));
    for (const auto arg : key.args) { h.combine(std::to_underlying(arg)); }
    return h.finalize();
}

auto compilation::instance_display_name(const instance& call) -> std::string {
    std::vector<std::string> args;
    for (const auto& binding : call.bindings) {
        // A `comptime` pack's values are arguments of their own, as they were written
        for (const auto value : binding.pack_values) { args.emplace_back(display_value(value)); }
        if (!binding.value) { continue; }
        args.emplace_back(display_value(*binding.value));
    }

    const auto name{call.source_name.empty() ? std::string_view{call.symbol}
                                             : std::string_view{call.source_name}};
    return fmt::format("{}({})", name, fmt::join(args, ", "));
}

auto compilation::display_value(ip::index value) -> std::string {
    if (constants().is_type(value)) { return ctx_.type_display_name(constants().type_at(value)); }
    // An enum value reads as the variant it's written as, not its integer
    if (const auto variant{variant_name(value)}) { return fmt::format(".{}", *variant); }
    if (const auto fn{plain_function(value)}) {
        return fn->source_name.empty() ? fn->symbol : fn->source_name;
    }

    // A struct names the fields it sets apart from their defaults
    const auto& held{constants().value_at(value)};
    const auto  aggregate{held.data.as_opt<ip::aggregate_value>()};
    const auto  st{held.type ? held.type->get_data().as_opt<types::struct_t>() : stdx::none};
    if (!aggregate || !st) { return mangle_value(value); }

    read_field_defaults(*held.type);
    // Naming a field may read the defaults of its own type, which moves the entries of the map
    std::vector<stdx::option<ip::index>> defaults;
    if (const auto known{field_defaults_.find(held.type.get())}; known != field_defaults_.end()) {
        defaults = known->second;
    }
    std::vector<std::string> fields;
    for (usize i{0}; i < aggregate->elements.size(); ++i) {
        const auto element{aggregate->elements[i]};
        const bool defaulted{i < defaults.size() && defaults[i] == element};
        if (!element || defaulted) { continue; }
        if (i >= st->field_names.size()) { return mangle_value(value); }
        fields.emplace_back(fmt::format(".{} = {}", st->field_names[i], display_value(*element)));
    }
    if (fields.empty()) { return ".{}"; }
    return fmt::format(".{{ {} }}", fmt::join(fields, ", "));
}

auto compilation::read_field_defaults(types::type& type) -> void {
    const auto n{nominal_of(type)};
    if (!n || n->state != nominal_state::RESOLVED || !defaults_read_.insert(&type).second) {
        return;
    }
    analyzer     a{*this, *n->owner};
    initializers init{a};
    const auto   defaults{init.field_defaults(type)};
    for (usize i{0}; defaults && i < defaults->size(); ++i) {
        const auto& from{(*defaults)[i]};
        if (!from.known && from.body.empty()) { continue; }
        // One that is wrong is reported where it is used
        const auto before{speculate()};
        if (!init.field_default(type, i, from, n->owner->uir->src_of(n->inst))) {
            abandon(before);
        } else if (logs_.size() != before.logs) {
            // Its `@compileLog` prints where the default is used, which then runs it again
            while (memo_.values().size() > before.memo) {
                memo_.erase(memo_.values().back().first);
            }
            abandon(before);
        }
    }
}

auto compilation::call_identity(const comptime_frame& frame) -> std::vector<ip::index> {
    // A generic's instance binds some parameters before the call, so they are part of it too
    std::vector<ip::index> args;
    for (const auto& binding : frame.key->fn->bindings) {
        if (binding.value) { args.emplace_back(*binding.value); }
    }

    args.insert(args.end(), frame.key->args.begin(), frame.key->args.end());
    return args;
}

auto compilation::declare_nominal(const unit&            u,
                                  inst_id                inst,
                                  types::type_kind       kind,
                                  std::vector<ip::index> identity) -> nominal& {
    // Only a call begun inside the declaration being resolved owns what it declares
    const bool  in_call{calls_.size() > call_floor_};
    nominal_key key{
        .unit = u.index,
        .inst = inst,
        .args = in_call ? call_identity(calls_.back()) : std::vector<ip::index>{},
    };
    key.args.insert(key.args.end(), identity.begin(), identity.end());
    if (const auto found{nominal_ids_.find(key)}; found != nominal_ids_.end()) {
        return *nominals_[found->second];
    }

    const auto         id{static_cast<u32>(nominals_.size())};
    const types::key_t type_key{kind, types::mut::CONSTANT, NOMINAL_MARKER, ctx_.declared_types++};
    auto&              type{*ctx_.pool[type_key]};
    type.set_symbol_table_idx(static_cast<usize>(NOMINAL_TABLE_BASE + nominal_base_ + id));
    ++ctx_.nominals_declared;
    auto& n{*nominals_.emplace_back(arena_.make<nominal>(nominal{
        .owner       = units_[static_cast<usize>(u.index)],
        .inst        = inst,
        .type        = &type,
        .name        = std::string{default_name(kind)},
        .state       = nominal_state::DECLARED,
        .in_call     = in_call,
        .enum_values = {},
    }))};
    nominal_ids_.emplace(std::move(key), id);

    // A ctor instance's type is named for the call, and its members under the call's symbol
    if (in_call) {
        const auto& call{*calls_.back().key->fn};
        // Calls with other arguments make types of their own, whose members are named apart
        const auto made{call_type_counts_[fmt::format(
            "{}:{}:{}", call.symbol, u.index, std::to_underlying(inst))]++};
        n.symbol_prefix = made == 0 ? call.symbol : fmt::format("{}#{}", call.symbol, made);
        n.name          = instance_display_name(call);
        n.creator.emplace(call);
    }

    ctx_.user_type_names.insert_or_assign(type, lasting_name(n.name));
    return n;
}

auto compilation::bounds_within(stdx::option<const bound_scope&> outer,
                                std::vector<held_bound>          bounds)
    -> stdx::option<const bound_scope&> {
    if (bounds.empty()) { return outer; }
    return *arena_.make<bound_scope>(bound_scope{.bounds = std::move(bounds), .outer = outer});
}

auto compilation::lasting_name(std::string_view name) -> std::string_view {
    // The context outlives the compilation, so the names it keeps live in its arena
    const auto chars{make_uninit_span<char>(ctx_.arena, name.size())};
    std::ranges::copy(name, chars.begin());
    return {chars.data(), chars.size()};
}

auto compilation::lasting_markers(gsl::span<const gsl::not_null<types::type*>> markers)
    -> gsl::span<const gsl::not_null<types::type*>> {
    const auto span{make_uninit_span<gsl::not_null<types::type*>>(ctx_.arena, markers.size())};
    std::ranges::uninitialized_copy(markers, span);
    return span;
}

auto compilation::nominal_number(const types::type& t) -> usize {
    return t.get_symbol_table_idx() - NOMINAL_TABLE_BASE;
}

auto compilation::existing_nominal(const unit& u, inst_id inst) -> stdx::option<nominal&> {
    const nominal_key key{.unit = u.index, .inst = inst, .args = {}};
    if (const auto found{nominal_ids_.find(key)}; found != nominal_ids_.end()) {
        return *nominals_[found->second];
    }

    return stdx::none;
}

auto compilation::nominal_of(const types::type& t) -> stdx::option<nominal&> {
    // A nominal an earlier analysis of the context declared isn't one of this analysis's
    const auto table{t.get_symbol_table_idx_opt()};
    if (!table || *table < NOMINAL_TABLE_BASE + nominal_base_ ||
        *table - NOMINAL_TABLE_BASE - nominal_base_ >= nominals_.size()) {
        return stdx::none;
    }

    return *nominals_[static_cast<usize>(*table - NOMINAL_TABLE_BASE - nominal_base_)];
}

auto compilation::name_nominal(types::type& t, std::string_view name) -> void {
    const auto n{nominal_of(t)};
    if (!n || n->sealed || n->name != default_name(t.get_kind())) { return; }
    // Each instance has its own, so the instance tells them apart
    n->name = n->enclosing ? fmt::format("{}.{}", n->enclosing->name, name) : std::string{name};
    ctx_.user_type_names.insert_or_assign(*n->type, lasting_name(n->name));
}

auto compilation::is_anonymous(const types::type& t) -> bool {
    const auto n{nominal_of(t)};
    return n && n->name == default_name(t.get_kind());
}

auto compilation::holds_mutable_field(const unit& u, const source& use, types::type& t)
    -> result<bool> {
    types::type_set seen;
    const auto      holds{[&](this const auto& self, types::type& at) -> result<bool> {
        if (!seen.insert(&at).second) { return false; }
        const auto& data{at.get_data()};
        if (const auto arr{data.as_opt<types::array>()}) { return self(arr->underlying); }
        const auto st{data.as_opt<types::struct_t>()};
        const auto un{data.as_opt<types::union_t>()};
        if (!st && !un) { return false; }
        TRY(require_fields(u, use, at));
        if (st && st->has_mutable_field()) { return true; }
        for (const auto field : st ? st->fields : un->fields) {
            if (field && TRY(self(*field))) { return true; }
        }
        return false;
    }};
    return holds(t);
}

auto compilation::require_fields(const unit& u, const source& use, types::type& t) -> result<void> {
    const auto n{nominal_of(t)};
    if (!n) { return {}; }
    switch (n->state) {
    case nominal_state::RESOLVED:
    case nominal_state::LAYOUT_RESOLVING: return {};
    case nominal_state::FAILED:           return stdx::err{stop::POISON};
    case nominal_state::FIELDS_RESOLVING:
        return report(u,
                      use,
                      sema::error::CYCLIC_DEPENDENCY,
                      fmt::format("'{}' is used during its own resolution", n->name));
    case nominal_state::DECLARED: break;
    }

    // Self-nesting type ctors (e.g. `W(W(T))`) grow each level, evading the cycle check
    if (fields_depth_ >= MAX_FIELDS_DEPTH) {
        return report(u,
                      use,
                      sema::error::CYCLIC_DEPENDENCY,
                      fmt::format("'{}' nests more than {} types deep, each holding the next by "
                                  "value",
                                  n->name,
                                  MAX_FIELDS_DEPTH));
    }
    ++fields_depth_;
    n->state = nominal_state::FIELDS_RESOLVING;
    analyzer a{*this, *n->owner};
    a.enter(*n);
    const auto resolved{a.resolve_fields(*n)};
    --fields_depth_;
    n->state = resolved ? nominal_state::RESOLVED : nominal_state::FAILED;
    // Its error may be dropped, so a type found broken in a trial is resolved again by its next use
    const auto failed{[&] {
        n->state = nominal_state::FAILED;
        if (probing()) { probes_.back().failed_types.emplace_back(n.raw()); }
        if (speculating()) { failed_types_.emplace_back(n.raw()); }
    }};
    if (!resolved) { failed(); }
    if (fields_depth_ == 0) { resolve_pending_fields(); }
    if (!resolved) { return stdx::err{resolved.error()}; }
    if (const auto marked{comp::drops{*this}.mark(*n)}; !marked) {
        failed();
        return stdx::err{marked.error()};
    }

    // A qualified twin made before the fields resolved holds the payload from then
    for (const auto mut :
         {types::mut::MUTABLE, types::mut::VOLATILE, types::mut::CONSTANT_VOLATILE}) {
        auto key{n->type->get_key()};
        key.set_mut(mut);
        auto& twin{*ctx_.pool[key]};
        twin.resolve<types::type::data_t>(n->type->get_data());
        twin.copy_identity_from(*n->type);
        // An element of a mutable array is a twin, and as move-only as the type it is one of
        if (ctx_.move_only_types.contains(n->type)) { ctx_.move_only_types.insert(&twin); }
        if (ctx_.drop_types.contains(n->type)) { ctx_.drop_types.insert(&twin); }
        if (ctx_.drop_impl_types.contains(n->type)) { ctx_.drop_impl_types.insert(&twin); }
    }

    return {};
}

auto compilation::resolve_pending_fields() -> void {
    while (!pending_fields_.empty()) {
        const auto next{pending_fields_.back()};
        pending_fields_.pop_back();
        DISCARD(require_fields(*next.u, next.use, *next.type));
    }
}

auto analyzer::analyze_nominal_decl(inst_id inst, types::type_kind kind) -> result<operand> {
    // A type is distinct per captured value set, even when declared via a generic's `const`
    auto [captures, pack_captures]{TRY(captured_values(inst, kind))};
    auto identity{captures};

    // One declared by a ctor instance's member is one per instance, as it may read the instance's
    const auto enclosing{scope_ && (scope_->in_call || !scope_->symbol_prefix.empty())
                             ? scope_
                             : stdx::option<nominal&>{}};
    if (enclosing) { identity.emplace_back(interned_type(*enclosing->type)); }

    // As is one a parameterized impl's member declares, for each target the impl applies to
    const auto in_impl{impl_ && !impl_->params.empty() ? impl_ : stdx::option<impl_instance&>{}};
    if (in_impl) {
        identity.emplace_back(interned_type(*in_impl->target));
        identity.insert(identity.end(), in_impl->params.begin(), in_impl->params.end());
    }

    // A type that derives the interface whose default declares it is given that default as well
    if (fn_ && fn_->made_depth > comp_.limits().recursion) {
        return comp_.report(
            u_,
            src_of(inst),
            sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
            fmt::format("This type ends a chain of more than {} types, each declared in a method "
                        "made for the one before it; declare it outside the method",
                        comp_.limits().recursion));
    }

    auto& n{comp_.declare_nominal(u_, inst, kind, identity)};
    if (n.state == nominal_state::DECLARED && n.captures.empty()) {
        n.captures      = std::move(captures);
        n.pack_captures = std::move(pack_captures);
        // One type per set of captured values, so its members and its name are kept apart
        if (!n.in_call && !identity.empty() && n.symbol_prefix.empty()) {
            n.symbol_prefix = fmt::format("cap{}", n.type->get_symbol_table_idx());
        }
    }
    if (n.state == nominal_state::DECLARED && !n.sealed) {
        if (!n.bounds) { n.bounds = bounds_; }
        if (fn_) { n.made_depth = fn_->made_depth; }
    }
    if (enclosing && !n.enclosing) { n.enclosing.emplace(*enclosing); }
    if (in_impl && !n.enclosing_impl) { n.enclosing_impl.emplace(*in_impl); }

    // An opaque has no fields to resolve later
    if (kind == types::type_kind::OPAQUE && n.state == nominal_state::DECLARED) {
        n.type->resolve<types::type::data_t>(types::opaque_t{
            .enclosing = *u_.source,
            .node      = src_of(inst).as_opt<ast::node_id>().materialize(),
        });
        n.state = nominal_state::RESOLVED;
    }

    return interned_type(*n.type);
}

auto analyzer::captured_values(inst_id inst, types::type_kind kind) -> result<captured> {
    auto rec{record(inst)};
    if (kind != types::type_kind::INTERFACE) { rec.skip_u32(); }
    if (kind == types::type_kind::STRUCT || kind == types::type_kind::OPAQUE) { rec.skip_body(); }
    if (kind == types::type_kind::UNION) { rec.skip_u32().skip_body().skip_body(); }
    if (kind == types::type_kind::ENUM) { rec.skip_body(); }

    const auto& src{src_of(inst)};
    const auto  count{rec.count()};
    captured    out;
    auto&       values{out.values};
    for (u32 i{0}; i < count; ++i) {
        const auto value_ref{*rec.ref_field()};
        const bool unread{(rec.u32_field() & flags::CAPTURE_UNREAD) != 0};
        rec.skip_str();
        const auto value{TRY(resolve_value(value_ref, src))};

        // A pack is captured as an array of its values, so each set of them is a type of its own
        if (const auto pack{value.as_opt<pack_ref>()}) {
            values.emplace_back(TRY(pack_as_array(packs_[pack->index], src)));
            out.packs.emplace_back(i);
            continue;
        }
        const auto index{TRY(callables{*this}.known_capture(value))};

        // A value the type only names in `@TypeOf` is captured as its type, which AstGen passes
        if (index && unread && comp_.constants().is_type(*index)) {
            auto& type{comp_.constants().type_at(*index)};
            values.emplace_back(comp_.constants().intern(ip::undefined_value{}, type));
            continue;
        }
        if (!index) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_CAPTURES_RUNTIME_VALUE,
                                "A type can only use values known at compile time, and this one "
                                "is only known at runtime");
        }
        values.emplace_back(*index);
    }

    return out;
}

auto analyzer::pack_as_array(gsl::span<const operand> elements, const source& src)
    -> result<ip::index> {
    std::vector<stdx::option<ip::index>> known;
    stdx::option<types::type&>           element_type;
    for (const auto& element : elements) {
        const auto index{comptime_value(element)};
        if (!index) {
            return comp_.report(
                u_,
                src,
                sema::error::TYPE_CAPTURES_RUNTIME_VALUE,
                "A type can only use a pack whose values are known at compile time");
        }
        auto& type{type_of(element)};
        if (element_type && !types::is_same_unqualified(*element_type, type)) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_CAPTURES_RUNTIME_VALUE,
                                "A type can't capture a pack of values of different types");
        }
        element_type.emplace(type);
        known.emplace_back(*index);
    }
    auto& array{
        comp_.ctx().get_array(types::mut::CONSTANT,
                              false,
                              known.size(),
                              element_type ? *element_type : builtin(types::type_kind::TYPE))};
    return comp_.constants().intern(ip::aggregate_value{std::move(known)}, array);
}

auto analyzer::resolve_fields(nominal& n) -> result<void> {
    switch (n.type->get_kind()) {
    case types::type_kind::STRUCT: return resolve_struct(n);
    case types::type_kind::UNION:  return resolve_union(n);
    default:                       return resolve_enum(n);
    }
}

auto analyzer::field_type_of(gsl::span<const inst_id>               body,
                             stdx::option<gsl::span<const inst_id>> default_body,
                             std::string_view                       name,
                             const source& src) -> result<gsl::not_null<types::type*>> {
    auto& type{*TRY(eval_type(body, src))};
    if (type.get_kind() == types::type_kind::AUTO) {
        if (!default_body || default_body->empty()) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_AUTO_USAGE,
                                fmt::format("{} field '{}' cannot have type 'auto'",
                                            default_body ? "Struct" : "Union",
                                            name));
        }

        const auto value{TRY(eval_comptime(*default_body))};
        auto&      inferred{inferred_type(value)};
        TRY(reject_resolving_elements(inferred, src));
        return &inferred;
    }

    TRY(reject_resolving_elements(type, src));

    // A by-value field of a type still resolving its own fields can never be sized
    const bool aggregate{type.get_kind() == types::type_kind::STRUCT ||
                         type.get_kind() == types::type_kind::UNION};
    if (aggregate) {
        if (const auto inner{comp_.nominal_of(type)};
            inner && inner->state == nominal_state::FIELDS_RESOLVING) {
            return comp_.report(
                u_,
                src,
                sema::error::CYCLIC_DEPENDENCY,
                fmt::format("Field '{}' has an incomplete type; creates an infinite size cycle",
                            name));
        }
    }

    // What the field holds by value, an array's elements included, is sized with it
    types::type* held{&type};
    while (const auto arr{held->get_data().as_opt<types::array>()}) { held = &arr->underlying; }
    if (types::structural_of(*held)) {
        if (type_checks{*this}.holds_resolving(*held)) {
            return comp_.report(
                u_,
                src,
                sema::error::CYCLIC_DEPENDENCY,
                fmt::format("Field '{}' has an incomplete type; creates an infinite size cycle",
                            name));
        }
        TRY(type_checks{*this}.require_held_fields(*held, src));
        return &type;
    }
    if (const auto kind{held->get_kind()}; kind == types::type_kind::ENUM ||
                                           kind == types::type_kind::STRUCT ||
                                           kind == types::type_kind::UNION) {
        TRY(comp_.require_fields(u_, src, *held));
    }

    return &type;
}

auto analyzer::reject_resolving_elements(const types::type& type, const source& src)
    -> result<void> {
    // An array holds its elements by value, so an element type still being sized never fits
    const types::type* elem{&type};
    while (const auto arr{elem->get_data().as_opt<types::array>()}) { elem = &arr->underlying; }
    if (elem == &type) { return {}; }
    const auto inner{comp_.nominal_of(*elem)};
    if (!inner || inner->state != nominal_state::FIELDS_RESOLVING) { return {}; }
    return comp_.report(
        u_, src, sema::error::CYCLIC_DEPENDENCY, "Array elements cannot have an incomplete type");
}

auto analyzer::resolve_struct(nominal& n) -> result<void> {
    auto        rec{record(n.inst)};
    const auto& src{src_of(n.inst)};
    const auto  agg_flags{rec.u32_field()};
    const bool  is_extern{(agg_flags & flags::AGG_EXTERN) != 0};
    const bool  is_packed{(agg_flags & flags::AGG_PACKED) != 0};
    if ((agg_flags & flags::AGG_MOVE_ONLY) != 0) { comp_.ctx().move_only_types.insert(n.type); }
    const bool bit_packed{is_packed && !is_extern};
    const auto backing_body{rec.body_field()};
    DISCARD(skip_captures(rec));

    const auto& expr{ast_of<ast::struct_expr>(u_, src)};

    // The type's AST lists every gated field, not only the ones the configuration selects
    const gsl::span<const ast::struct_expr::field> fields{
        expr.cfg_groups.empty() ? gsl::span<const ast::struct_expr::field>{expr.fields}
                                : comp_.keep_items(spliced_items(
                                      expr.fields, expr.cfg_groups, mod().field_arms_of(n.inst)))};

    auto&      ctx{comp_.ctx()};
    const auto count{rec.count()};
    const auto field_types{ctx.pool.get_many_pending(count)};
    const auto alignments{ctx.arena.make_span<stdx::option<types::alignment>>(count)};
    const auto markers{ctx.arena.make_span<gsl::span<const gsl::not_null<types::type*>>>(count)};
    const auto valid{ctx.arena.make_span<stdx::option<types::valid_range>>(count)};
    const auto flattened{ctx.arena.make_span<bool>(count)};
    for (u32 i{0}; i < count; ++i) {
        const auto  name{rec.str_field()};
        const auto  field_bits{rec.u32_field()};
        const auto  type_body{rec.body_field()};
        const auto  default_body{rec.body_field()};
        const auto  attrs{rec.body_field()};
        const auto& field_src{type_body.empty() ? src : src_of(type_body.back())};
        // A bit-packed field is written by rewriting the whole integer, its neighbours included
        if (bit_packed && (field_bits & flags::FIELD_MUT) != 0) {
            return comp_.report(u_,
                                field_src,
                                sema::error::ILLEGAL_MUTABLE_FIELD,
                                fmt::format("A packed struct's field can't be `mut`: writing "
                                            "'{}' would rewrite the fields packed beside it",
                                            name));
        }
        const auto resolved{TRY(
            attributes{*this}.fold_attributes(attrs, {.target = ast::attribute_target::FIELD}))};
        alignments[i]  = resolved.alignment;
        markers[i]     = comp_.lasting_markers(resolved.markers);
        flattened[i]   = resolved.flatten;
        field_types[i] = *TRY(field_type_of(type_body, default_body, name, field_src));
        if (resolved.flatten) {
            TRY(check_flattened_field(*field_types[i], name, bit_packed, field_src));
        }
        TRY(type_checks{*this}.check_storable(*field_types[i], field_src));
        TRY(type_checks{*this}.check_inhabited(*field_types[i], field_src));
        // A type constructor's instance may hold a `mut?` view its call was given
        if (!n.in_call && n.captures.empty()) {
            TRY(type_checks{*this}.check_unpolymorphic(*field_types[i], field_src));
        }
        if (is_extern) {
            TRY(type_checks{*this}.check_extern_field(*field_types[i], "struct", name, field_src));
        }
        if (bit_packed) {
            TRY(packed{*this}.check_packed_field(*field_types[i], name, "struct", field_src));
            if (resolved.alignment) {
                TRY(packed{*this}.reject_packed_alignment(name, "struct", field_src));
            }
        }
        // Only an `extern packed` field sits below its type's alignment, so elsewhere it's refused
        if (resolved.alignment && !bit_packed && !(is_extern && is_packed)) {
            TRY(layout_ready(*field_types[i], field_src));
            const auto layout{ctx.target_info.layout};
            const auto natural{gir::align_of(*field_types[i], layout)};
            const auto asked{static_cast<usize>(types::to_bytes_or_zero(resolved.alignment))};
            if (asked < natural) {
                return comp_.report(
                    u_,
                    field_src,
                    sema::error::ILLEGAL_ATTRIBUTE,
                    fmt::format("Field '{}' can't be aligned to {}, below the {} its type '{}' "
                                "needs; only an 'extern packed struct' places a field below its "
                                "type's alignment",
                                name,
                                asked,
                                natural,
                                ctx.type_display_name(*field_types[i])));
            }
        }
        valid[i] = field_valid_range(
            resolved.excludes, *field_types[i], !is_extern && !is_packed, field_src);
    }

    stdx::option<types::type&> backing;
    if (bit_packed) {
        u64 total{0};
        for (const auto field : field_types) {
            total += types::packed_field_bits(*field, comp_.ptr_bits()).value_or(0);
        }

        TRY(packed{*this}.check_packed_width(total, "struct", src));
        backing = TRY(packed{*this}.declared_backing(backing_body, total, "struct", src));
    }

    n.type->resolve<types::struct_t>(field_types,
                                     fields,
                                     ctx.pool.get_many_pending(0),
                                     *u_.source,
                                     is_extern,
                                     is_packed,
                                     alignments,
                                     declared_names(ctx.arena, *u_.source, fields),
                                     gsl::span<const bool>{},
                                     markers,
                                     backing,
                                     src.as_opt<ast::node_id>().materialize(),
                                     false,
                                     false,
                                     valid,
                                     flattened,
                                     (agg_flags & flags::AGG_PINNED) != 0,
                                     (agg_flags & flags::AGG_DECLARED) != 0);
    TRY(check_promoted_names(*n.type, src));
    for (usize i{0}; i < fields.size() && i < count; ++i) {
        lsp_index{*this}.note_declared_name(ast::node_id{fields[i].name}, *field_types[i]);
    }
    return {};
}

auto analyzer::check_flattened_field(types::type&     field,
                                     std::string_view name,
                                     bool             in_bit_packed,
                                     const source&    src) -> result<void> {
    const auto refuse{[&](std::string_view why) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_ATTRIBUTE,
                            fmt::format("Field '{}' can't be '@[flatten]': {}", name, why));
    }};
    if (in_bit_packed) { return refuse("a bit-packed field has no fields of its own to reach"); }
    const auto st{field.get_data().as_opt<types::struct_t>()};
    const auto ut{field.get_data().as_opt<types::union_t>()};
    TRY(comp_.require_fields(u_, src, field));
    // A bit-packed struct's fields are read out of it wherever it lies, which a union's aren't
    if ((!st && !ut) || (st && st->is_tuple) || (ut && (ut->is_bit_packed() || !ut->is_untagged))) {
        return refuse(fmt::format("'{}' is not a struct or an untagged union with named fields",
                                  comp_.ctx().type_display_name(field)));
    }
    return {};
}

auto analyzer::promoted_names(types::type& type, std::vector<std::string_view>& out) -> void {
    const auto count{[&] -> usize {
        if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
            return st->field_names.size();
        }
        const auto ut{type.get_data().as_opt<types::union_t>()};
        return ut ? ut->field_names.size() : 0;
    }()};
    for (usize i{0}; i < count; ++i) {
        if (!types::is_flattened_field(type, i)) { continue; }
        auto& inner{packed{*this}.field_type_at(type, i)};
        if (const auto st{inner.get_data().as_opt<types::struct_t>()}) {
            out.insert(out.end(), st->field_names.begin(), st->field_names.end());
        } else if (const auto ut{inner.get_data().as_opt<types::union_t>()}) {
            out.insert(out.end(), ut->field_names.begin(), ut->field_names.end());
        }
        promoted_names(inner, out);
    }
}

auto analyzer::check_promoted_names(types::type& type, const source& src) -> result<void> {
    std::vector<std::string_view> promoted;
    promoted_names(type, promoted);
    if (promoted.empty()) { return {}; }
    ankerl::unordered_dense::set<std::string_view> seen;
    const auto                                     own{
        type.get_data().visit([](const types::struct_t& st) { return st.field_names; },
                              [](const types::union_t& ut) { return ut.field_names; },
                              [](const auto&) { return gsl::span<const std::string_view>{}; })};
    for (const auto name : own) { seen.emplace(name); }
    for (const auto name : promoted) {
        if (seen.emplace(name).second) { continue; }
        return comp_.report(u_,
                            src,
                            sema::error::DUPLICATE_FIELD,
                            fmt::format("'{}' is reached through a '@[flatten]' field and names "
                                        "another field of '{}' too",
                                        name,
                                        comp_.ctx().type_display_name(type)));
    }
    return {};
}

auto analyzer::promoted_hop(types::type& type, std::string_view name, const source& src)
    -> result<stdx::option<usize>> {
    const auto st{type.get_data().as_opt<types::struct_t>()};
    const auto ut{type.get_data().as_opt<types::union_t>()};
    if ((!st || st->field_flattened.empty()) && (!ut || ut->field_flattened.empty())) {
        return stdx::option<usize>{};
    }
    if (types::find_aggregate_field(type, name)) { return stdx::option<usize>{}; }
    const auto count{st ? st->field_names.size() : ut->field_names.size()};
    for (usize i{0}; i < count; ++i) {
        if (!types::is_flattened_field(type, i)) { continue; }
        auto& inner{packed{*this}.field_type_at(type, i)};
        TRY(comp_.require_fields(u_, src, inner));
        if (types::find_aggregate_field(inner, name) || TRY(promoted_hop(inner, name, src))) {
            return stdx::option<usize>{i};
        }
    }
    return stdx::option<usize>{};
}

auto analyzer::field_valid_range(const stdx::option<sema::excluded_values>& excludes,
                                 types::type&                               type,
                                 bool                                       plain_layout,
                                 const source& src) -> stdx::option<types::valid_range> {
    if (!excludes) { return stdx::none; }
    const auto  refuse{[&](std::string message) -> stdx::option<types::valid_range> {
        DISCARD(comp_.report(u_, src, sema::error::ILLEGAL_ATTRIBUTE, std::move(message)));
        return stdx::none;
    }};
    const auto& ctx{comp_.ctx()};
    if (!types::is_integer(type.get_kind())) {
        return refuse(fmt::format("Attribute 'excludes' needs an integer field; found '{}'",
                                  ctx.type_display_name(type)));
    }

    if (!plain_layout) {
        return refuse("Attribute 'excludes' is not supported in an 'extern' or 'packed' struct");
    }

    const auto domain{domain_of(type)};
    if (domain.bits == 0 || domain.bits > 128) {
        return refuse("Attribute 'excludes' needs an integer of 1 to 128 bits");
    }

    for (const auto& bound : {excludes->lo, excludes->hi}) {
        if (!bound.fits(domain.bits, domain.is_signed)) {
            return refuse(messages::value_out_of_range(ctx, bound, type));
        }
    }

    if (excludes->lo == big_int::min_of(domain.bits, domain.is_signed) &&
        excludes->hi == big_int::max_of(domain.bits, domain.is_signed)) {
        return refuse("Attribute 'excludes' leaves the field no value to hold");
    }

    // The field holds what lies past the excluded values, wrapping around its type
    const types::valid_range whole{.start = 0, .end = 0, .bits = domain.bits};
    const auto               pattern{[&](const big_int& value) {
        const auto wide{value.to_i128()};
        return (wide ? static_cast<u128>(*wide) : *value.to_u128()) & whole.mask();
    }};
    return types::valid_range{.start = (pattern(excludes->hi) + 1) & whole.mask(),
                              .end   = (pattern(excludes->lo) - 1) & whole.mask(),
                              .bits  = domain.bits};
}

auto analyzer::resolve_union(nominal& n) -> result<void> {
    auto        rec{record(n.inst)};
    const auto& src{src_of(n.inst)};
    const auto  agg_flags{rec.u32_field()};
    const auto  tag_kind{static_cast<union_tag>(rec.u32_field())};
    const auto  tag_body{rec.body_field()};
    const auto  backing_body{rec.body_field()};
    const bool  is_extern{(agg_flags & flags::AGG_EXTERN) != 0};
    const bool  is_packed{(agg_flags & flags::AGG_PACKED) != 0};
    const bool  bit_packed{is_packed && !is_extern};
    if ((agg_flags & flags::AGG_MOVE_ONLY) != 0) { comp_.ctx().move_only_types.insert(n.type); }
    DISCARD(skip_captures(rec));

    stdx::option<types::type&> tag_enum;
    bool                       void_tag{false};
    if (tag_kind == union_tag::EXPLICIT) {
        const auto& tag_src{tag_body.empty() ? src : src_of(tag_body.back())};
        auto&       tag{*TRY(eval_type(tag_body, tag_src))};
        if (tag.get_kind() == types::type_kind::VOID_) {
            void_tag = true;
        } else if (tag.get_kind() == types::type_kind::ENUM) {
            TRY(comp_.require_fields(u_, tag_src, tag));
            tag_enum = tag;
        } else {
            return comp_.report(
                u_,
                tag_src,
                sema::error::ILLEGAL_UNION_TAG,
                fmt::format("A union's tag must be an enum, or `void` for no tag; found '{}'",
                            comp_.ctx().type_display_name(tag)));
        }
    }

    const auto& expr{ast_of<ast::union_expr>(u_, src)};

    // The type's AST lists every gated field, not only the ones the configuration selects
    const gsl::span<const ast::union_expr::field> fields{
        expr.cfg_groups.empty() ? gsl::span<const ast::union_expr::field>{expr.fields}
                                : comp_.keep_items(spliced_items(
                                      expr.fields, expr.cfg_groups, mod().field_arms_of(n.inst)))};

    auto&      ctx{comp_.ctx()};
    const auto count{rec.count()};
    const auto field_types{ctx.pool.get_many_pending(count)};
    const auto markers{ctx.arena.make_span<gsl::span<const gsl::not_null<types::type*>>>(count)};
    const auto flattened{ctx.arena.make_span<bool>(count)};
    for (u32 i{0}; i < count; ++i) {
        const auto  name{rec.str_field()};
        const auto  type_body{rec.body_field()};
        const auto  attrs{rec.body_field()};
        const auto& field_src{type_body.empty() ? src : src_of(type_body.back())};
        const auto  resolved{TRY(
            attributes{*this}.fold_attributes(attrs, {.target = ast::attribute_target::FIELD}))};
        markers[i]     = comp_.lasting_markers(resolved.markers);
        flattened[i]   = resolved.flatten;
        field_types[i] = *TRY(field_type_of(type_body, stdx::none, name, field_src));
        if (resolved.flatten) {
            // Reaching through a tagged union's variant would hide the check of which is active
            if (!is_extern) {
                return comp_.report(u_,
                                    field_src,
                                    sema::error::ILLEGAL_ATTRIBUTE,
                                    fmt::format("Variant '{}' can't be '@[flatten]': only a field "
                                                "of a struct or of an 'extern union' is flattened",
                                                name));
            }
            TRY(check_flattened_field(*field_types[i], name, bit_packed, field_src));
        }
        TRY(type_checks{*this}.check_storable(*field_types[i], field_src));
        // A type constructor's instance may hold a `mut?` view its call was given
        if (!n.in_call && n.captures.empty()) {
            TRY(type_checks{*this}.check_unpolymorphic(*field_types[i], field_src));
        }
        if (is_extern) {
            TRY(type_checks{*this}.check_extern_field(*field_types[i], "union", name, field_src));
        }
        if (bit_packed) {
            TRY(packed{*this}.check_packed_field(*field_types[i], name, "union", field_src));
        }
        if (resolved.excludes) {
            DISCARD(comp_.report(u_,
                                 source{fields[i].name},
                                 sema::error::ILLEGAL_ATTRIBUTE,
                                 "Attribute 'excludes' is not supported on union fields"));
        }
        if (resolved.alignment) {
            DISCARD(comp_.report(u_,
                                 source{fields[i].name},
                                 sema::error::ILLEGAL_ATTRIBUTE,
                                 "Attribute 'align' is not supported on union fields"));
            if (bit_packed) {
                TRY(packed{*this}.reject_packed_alignment(name, "union", field_src));
            }
        }
    }

    stdx::option<types::type&> backing;
    if (bit_packed) {
        u64 widest{0};
        for (const auto field : field_types) {
            widest = std::max<u64>(widest,
                                   types::packed_field_bits(*field, comp_.ptr_bits()).value_or(0));
        }

        TRY(packed{*this}.check_packed_width(widest, "union", src));
        backing = TRY(packed{*this}.declared_backing(backing_body, widest, "union", src));
    }

    // Every field names a variant of the tag enum, and every variant has a field
    if (tag_enum) {
        const auto& en{tag_enum->get_data().as<types::enum_t>()};
        for (usize i{0}; i < count; ++i) {
            const auto name{u_.source->ast.get_as<ast::identifier_expr>(fields[i].name).name};
            if (!std::ranges::contains(en.variant_names, name)) {
                return comp_.report(
                    u_,
                    source{fields[i].name},
                    sema::error::ILLEGAL_UNION_TAG,
                    fmt::format("Union field '{}' is not a variant of its tag enum '{}'",
                                name,
                                ctx.type_display_name(*tag_enum)));
            }
        }

        for (const auto variant : en.variant_names) {
            const bool has_field{std::ranges::any_of(fields, [&](const auto& field) {
                return u_.source->ast.get_as<ast::identifier_expr>(field.name).name == variant;
            })};
            if (!has_field) {
                return comp_.report(
                    u_,
                    src,
                    sema::error::ILLEGAL_UNION_TAG,
                    fmt::format("Variant '{}' of the tag enum '{}' has no union field",
                                variant,
                                ctx.type_display_name(*tag_enum)));
            }
        }
    }

    n.type->resolve<types::union_t>(field_types,
                                    fields,
                                    ctx.pool.get_many_pending(0),
                                    *u_.source,
                                    is_extern || is_packed || void_tag,
                                    is_extern,
                                    is_packed,
                                    tag_enum,
                                    declared_names(ctx.arena, *u_.source, fields),
                                    markers,
                                    backing,
                                    src.as_opt<ast::node_id>().materialize(),
                                    flattened);
    TRY(check_promoted_names(*n.type, src));
    for (usize i{0}; i < fields.size() && i < count; ++i) {
        lsp_index{*this}.note_declared_name(ast::node_id{fields[i].name}, *field_types[i]);
    }
    return {};
}

auto analyzer::smallest_backing(gsl::span<const big_int> values) -> stdx::option<types::type&> {
    const bool is_signed{
        std::ranges::any_of(values, [](const big_int& value) { return value.is_negative(); })};
    for (const u16 bits : {u16{8}, u16{16}, u16{32}, u16{64}, u16{128}}) {
        if (std::ranges::all_of(
                values, [&](const big_int& value) { return value.fits(bits, is_signed); })) {
            return comp_.ctx().get_int(bits, is_signed);
        }
    }

    return stdx::none;
}

auto analyzer::resolve_enum(nominal& n) -> result<void> {
    auto        rec{record(n.inst)};
    const auto& src{src_of(n.inst)};
    const auto  enum_flags{rec.u32_field()};
    const auto  underlying_body{rec.body_field()};
    DISCARD(skip_captures(rec));

    auto& ctx{comp_.ctx()};
    // Unbacked exhaustive enums take the smallest fitting int once read
    const bool non_exhaustive{(enum_flags & flags::NON_EXHAUSTIVE) != 0};
    if ((enum_flags & flags::ENUM_MOVE_ONLY) != 0) { ctx.move_only_types.insert(n.type); }
    const bool inferred{underlying_body.empty() && !non_exhaustive};
    auto&      written{inferred ? builtin(types::type_kind::COMPTIME_INT)
                       : underlying_body.empty()
                           ? ctx.get_int(32, true) // Open enums keep `i32`
                           : *TRY(eval_type(underlying_body, src_of(underlying_body.back())))};
    if (!inferred && !types::is_integer(written.get_kind())) {
        return comp_.report(u_,
                            src_of(underlying_body.back()),
                            sema::error::TYPE_MISMATCH,
                            fmt::format("An enum's backing type must be an integer; found '{}'",
                                        ctx.type_display_name(written)));
    }

    const auto count{rec.count()};
    big_int    next{i128{0}};
    n.enum_values.clear();
    for (u32 i{0}; i < count; ++i) {
        rec.skip_str();
        const auto value_body{rec.body_field()};
        if (!value_body.empty()) {
            const auto& value_src{src_of(value_body.back())};
            const auto  value{TRY(eval_comptime(value_body))};
            const auto  typed{
                TRY(coerce_to(value, written, value_src, {.what = use_site::kind::STORE}))};
            next = TRY(require_comptime_int(typed, value_src));
        } else if (!inferred && !types::comptime_int_fits(next, written, comp_.ptr_bits())) {
            return comp_.report(u_,
                                src,
                                sema::error::LITERAL_OUT_OF_RANGE,
                                messages::value_out_of_range(ctx, next, written));
        }

        // Each variant names a value of its own
        if (std::ranges::contains(n.enum_values, next)) {
            return comp_.report(
                u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("Two enum variants share the value {}", next.to_string()));
        }

        n.enum_values.emplace_back(next);
        next = next + big_int{i128{1}};
    }

    const auto backing{inferred ? smallest_backing(n.enum_values)
                                : stdx::option<types::type&>{written}};
    if (!backing) {
        return comp_.report(u_,
                            src,
                            sema::error::LITERAL_OUT_OF_RANGE,
                            "An enum's values need a backing integer wider than 128 bits");
    }

    auto&       underlying{*backing};
    const auto& expr{ast_of<ast::enum_expr>(u_, src)};

    // The type's AST lists every gated field, not only the ones the configuration selects
    const gsl::span<const ast::enum_expr::enumeration> values{
        expr.cfg_groups.empty()
            ? gsl::span<const ast::enum_expr::enumeration>{expr.enumerations}
            : comp_.keep_items(
                  spliced_items(expr.enumerations, expr.cfg_groups, mod().field_arms_of(n.inst)))};
    n.type->resolve<types::enum_t>(
        values,
        non_exhaustive,
        underlying,
        ctx.pool.get_many_pending(0),
        *u_.source,
        gsl::span<const gsl::not_null<types::type*>>{},
        declared_names(ctx.arena, *u_.source, values),
        src.as_opt<ast::node_id>().materialize(),
        comp::synthesized{comp_}.enum_valid_range(n, underlying, non_exhaustive),
        comp::synthesized{comp_}.enum_variant_words(n, underlying));
    for (const auto& value : values) {
        lsp_index{*this}.note_declared_name(ast::node_id{value.name}, *n.type);
    }
    return {};
}

auto analyzer::enum_constant(types::type& enum_type, std::string_view name, const source& src)
    -> result<operand> {
    TRY(comp_.require_fields(u_, src, enum_type));
    const auto& en{enum_type.get_data().as<types::enum_t>()};
    const auto  n{comp_.nominal_of(enum_type)};
    for (usize i{0}; i < en.variant_names.size(); ++i) {
        if (en.variant_names[i] != name) { continue; }
        ASSERT(n, "Sema declares every nominal type it reaches");
        return intern_int(comp_.constants(), n->enum_values[i], enum_type);
    }

    return comp_.report(u_,
                        src,
                        sema::error::UNDECLARED_IDENTIFIER,
                        fmt::format("Type '{}' has no field named '{}'",
                                    comp_.ctx().type_display_name(enum_type),
                                    name));
}

auto analyzer::variant_name(ip::index value) -> stdx::option<std::string_view> {
    return comp_.variant_name(value);
}

auto compilation::variant_name(ip::index value) -> stdx::option<std::string_view> {
    if (constants().is_type(value)) { return stdx::none; }
    const auto& v{constants().value_at(value)};
    const auto  number{int_of(v)};
    const auto  n{v.type ? nominal_of(*v.type) : stdx::none};
    if (!n || !number || v.type->get_kind() != types::type_kind::ENUM) { return stdx::none; }
    const auto at{std::ranges::find(n->enum_values, *number)};
    if (at == n->enum_values.end()) { return stdx::none; }
    const auto& names{v.type->get_data().as<types::enum_t>().variant_names};
    return names[static_cast<usize>(at - n->enum_values.begin())];
}

auto analyzer::impl_target_member(impl_instance& applied, std::string_view name, const source& src)
    -> result<stdx::option<operand>> {
    auto&      target{*applied.target};
    const auto n{comp_.nominal_of(target)};
    const auto ns{n ? n->owner->uir->namespace_of(n->inst) : stdx::option<const namespace_info&>{}};
    if (!ns) { return stdx::option<operand>{}; }
    const auto& m{*n->owner->uir};
    if (std::ranges::none_of(
            ns->decls, [&](decl_id decl) { return m.string(m.decl_at(decl).name) == name; })) {
        return stdx::option<operand>{};
    }
    return stdx::option<operand>{TRY(member_of(target, name, src))};
}

auto analyzer::member_of(types::type& owner, std::string_view name, const source& src)
    -> result<operand> {
    if (owner.get_kind() == types::type_kind::ENUM) {
        TRY(comp_.require_fields(u_, src, owner));
        const auto& en{owner.get_data().as<types::enum_t>()};
        if (const auto at{std::ranges::find(en.variant_names, name)};
            at != en.variant_names.end()) {
            lsp_index{*this}.note_variant(src, owner, name);
            return enum_constant(owner, name, src);
        }
    }

    // `dyn I(A = T).A` is the type it binds, as `S.A` is for an `S` implementing `I`
    if (const auto dyn{owner.get_data().as_opt<types::dyn_t>()}) {
        const auto& names{dyn->interface.get_data().as<types::interface_t>().assoc_type_names};
        if (const auto at{std::ranges::find(names, name)};
            at != names.end() &&
            static_cast<usize>(at - names.begin()) < dyn->assoc_bindings.size()) {
            return operand{
                interned_type(*dyn->assoc_bindings[static_cast<usize>(at - names.begin())])};
        }
    }

    // A builtin type has only the members impls add to it
    const auto n{comp_.nominal_of(owner)};

    // `I.f` as a value is the `f` of whichever impl of `I` its receiver has
    if (owner.get_kind() == types::type_kind::INTERFACE && n) {
        const auto methods{comp::dyn{comp_}.interface_methods(*n)};
        const auto method{std::ranges::find(methods, name, &interface_method::name)};
        if (method != methods.end() && shape_of_signature(*n->owner->uir, method->func).has_self) {
            return operand{generic_ref{&comp::impls{comp_}.interface_dispatcher(*n, name)}};
        }
    }

    // A use from another module is located at what it reaches in that module
    const auto ns{n ? n->owner->uir->namespace_of(n->inst) : stdx::option<const namespace_info&>{}};
    if (ns) {
        // Impls redeclaring an existing member report an error even when the own member is read
        TRY(comp::impls{comp_}.scan_impls(owner));
        const auto& owner_mod{*n->owner->uir};
        for (const auto decl : ns->decls) {
            if (owner_mod.string(owner_mod.decl_at(decl).name) == name) {
                const bool here{n->owner.get() == &u_};
                // A member without `pub` is only reached from the module declaring its type
                const auto& member_decl{owner_mod.decl_at(decl)};
                if (!here && !comp_.ctx().modules.reaches(
                                 member_decl.access(), *n->owner->source, *u_.source)) {
                    const auto written{
                        member_decl.node
                            ? n->owner->source->ast.get_as_opt<ast::decl_stmt>(*member_decl.node)
                            : stdx::none};
                    auto hidden{comp::modules{comp_}.out_of_reach_of(
                        *u_.source,
                        *n->owner->source,
                        member_decl.access(),
                        written ? stdx::option<ast::node_id>{ast::node_id{written->name}}
                                : stdx::none,
                        name,
                        fmt::format("Member '{}' of {} '{}'",
                                    name,
                                    default_name(owner.get_kind()),
                                    comp_.ctx().type_display_name(owner)))};
                    return comp_.report(u_,
                                        src,
                                        sema::error::ILLEGAL_PRIVATE_ACCESS,
                                        std::move(hidden.message),
                                        stdx::none,
                                        std::move(hidden.fixes));
                }
                attributes{*this}.warn_deprecated_decl(*n->owner, decl, src);
                lsp_index{*this}.note_member_decl(src, *n->owner, decl);
                auto member{TRY(comp::decls{comp_}.analyze_member(
                    *n, decl, here ? src : source{*owner_mod.decl_at(decl).node}))};
                // A method hovers as its signature, which its declaration alone doesn't give
                if (member.is<function_ref>()) {
                    lsp_index{*this}.note_resolved_member(src, member);
                }
                return member;
            }
        }
    }

    // Impls of one interface constructor give a method each, which its use picks from
    if (auto set{TRY(method_sets{*this}.of(owner, name, src))}) { return operand{std::move(*set)}; }

    // A member an impl adds to the type, which two interfaces' impls make ambiguous
    stdx::option<operand>              found;
    stdx::option<const impl_instance&> found_in;
    auto impls{TRY(comp::impls{comp_}.impls_seen_from(u_, owner, name))};
    std::ranges::stable_partition(impls, [](const auto applied) { return !applied->interface; });
    for (const auto applied : impls) {
        const auto& impl_unit{*applied->entry->owner};
        const auto& use{&impl_unit == &u_ ? src : impl_unit.uir->src_of(applied->entry->inst)};
        const auto  member{TRY(comp::impls{comp_}.impl_member(*applied, name, use))};
        if (!member) { continue; }
        if (!found) {
            found.emplace(*member);
            found_in.emplace(*applied);
            // An inherent impl's member is the type's own, which no interface's makes ambiguous
            if (!applied->interface) { break; }
            continue;
        }
        const auto& ctx{comp_.ctx()};
        return comp_.report(u_,
                            src,
                            sema::error::AMBIGUOUS_METHOD,
                            fmt::format("`{}` gets a member `{}` from both `{}` and `{}`",
                                        ctx.type_display_name(owner),
                                        name,
                                        ctx.type_display_name(*found_in->interface),
                                        ctx.type_display_name(*applied->interface)));
    }
    if (found) {
        // A method an impl gives is defined where the impl writes it, and hovers as its signature
        if (const auto method{found->as_opt<function_ref>()}) {
            lsp_index{*this}.note_method(src, *method->fn);
            lsp_index{*this}.note_resolved_member(src, *found);
        }
        return *found;
    }

    // A field belongs to each value of the type, not to the type
    if (n) { TRY(comp_.require_fields(u_, src, owner)); }
    const bool sequence_field{(owner.get_kind() == types::type_kind::ARRAY ||
                               owner.get_kind() == types::type_kind::SLICE) &&
                              (name == "len" || name == "ptr")};
    const bool aggregate_field{[&] {
        if (const auto s{owner.get_data().as_opt<types::struct_t>()}) {
            return std::ranges::contains(s->field_names, name);
        }
        if (const auto un{owner.get_data().as_opt<types::union_t>()}) {
            return std::ranges::contains(un->field_names, name);
        }
        return false;
    }()};
    // A type with no namespace of its own has nothing to reach through it, unlike `type` itself
    const bool namespaceless{!n && owner.get_kind() != types::type_kind::TYPE};
    if (sequence_field || aggregate_field || namespaceless) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_USED_AS_VALUE,
                            namespaceless && !sequence_field
                                ? fmt::format("Type '{}' has no members, so '{}' names nothing",
                                              comp_.ctx().type_display_name(owner),
                                              name)
                                : fmt::format("'{}' is a field of each '{}' value, not of the type",
                                              name,
                                              comp_.ctx().type_display_name(owner)));
    }

    return comp_.report(u_,
                        src,
                        sema::error::UNDECLARED_IDENTIFIER,
                        fmt::format("Type '{}' has no field named '{}'",
                                    comp_.ctx().type_display_name(owner),
                                    name));
}

} // namespace ghoti::sema::analysis
