#include "attributes.hh"

#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "module/sema/error.hh"
#include "module/sema/side_tables.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/std_names.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "target/cpu.hh"
#include "target/info.hh"
#include "types/alignment.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

using ast::attribute_kind;
using ast::attribute_target;

[[nodiscard]] auto attribute_name(attribute_kind kind) -> std::string_view {
    return ast::attribute_spec_of(kind).name;
}

} // namespace

auto declares_literal(const module_t& m, const decl& d, inst_id func) -> bool {
    const auto value{m.body(d.value_body)};
    return !value.empty() && m.tag_of(value.back()) == tag::yield &&
           m.data_of(value.back()).un.operand == inst_ref(func);
}

auto attributes::attribute_arg_src(ref arg, const source& fallback) const -> const source& {
    if (const auto inst{as_inst(arg)}) { return a_.src_of(*inst); }
    // Every caller's fallback outlives the call
    // NOLINTNEXTLINE(bugprone-return-const-ref-from-parameter)
    return fallback;
}

auto attributes::attribute_value(ref arg, stdx::option<types::type&> expect, const source& src)
    -> stdx::option<ip::index> {
    auto value{a_.resolve_value(arg, src)};
    if (value && expect) {
        value = a_.coerce_to(*value, *expect, src, {.what = use_site::kind::STORE});
    }

    if (!value) { return stdx::none; }
    return a_.comptime_value(*value);
}

auto attributes::attribute_bool(const attribute_item& item) -> bool {
    if (item.args.empty()) { return true; }
    const auto& src{attribute_arg_src(item.args.front(), item.src)};
    const auto  index{attribute_value(item.args.front(), a_.builtin(types::type_kind::BOOL), src)};
    const auto  folded{index ? known_as<bool>(a_.comp_.constants(), *index) : stdx::none};
    if (folded) { return *folded; }
    DISCARD(a_.comp_.report(a_.u_,
                            src,
                            sema::error::ILLEGAL_ATTRIBUTE,
                            fmt::format("Attribute '{}' requires a compile-time 'bool' argument",
                                        attribute_name(item.kind))));
    return false;
}

auto attributes::attribute_variant(const attribute_item& item, ref arg, std::string_view enum_name)
    -> stdx::option<std::string> {
    const auto& src{attribute_arg_src(arg, item.src)};
    const auto  enum_type{a_.comp_.prelude_type(enum_name, a_.u_, src)};
    if (enum_type) {
        const auto index{attribute_value(arg, **enum_type, src)};
        if (const auto variant{index ? a_.variant_name(*index) : stdx::none}) {
            return std::string{*variant};
        }
    }

    DISCARD(a_.comp_.report(a_.u_,
                            src,
                            sema::error::ILLEGAL_ATTRIBUTE,
                            fmt::format("Attribute '{}' requires a compile-time 'builtin.{}' value",
                                        attribute_name(item.kind),
                                        enum_name)));
    return stdx::none;
}

auto attributes::attribute_alignment(const attribute_item& item) -> stdx::option<types::alignment> {
    const auto& src{attribute_arg_src(item.args.front(), item.src)};
    const auto  index{attribute_value(item.args.front(), stdx::none, src)};
    const auto  exact{index ? int_of(a_.comp_.constants(), *index) : stdx::none};
    const auto  small{exact ? exact->to_i128() : stdx::none};
    if (small && *small > 0 && (*small & (*small - 1)) == 0 &&
        *small <= std::numeric_limits<u32>::max()) {
        return types::make_alignment(static_cast<u64>(*small));
    }

    DISCARD(a_.comp_.report(a_.u_,
                            src,
                            sema::error::ILLEGAL_ATTRIBUTE,
                            "Attribute 'align' requires a compile-time power-of-two integer"));
    return stdx::none;
}

auto attributes::attribute_excludes(const attribute_item& item)
    -> stdx::option<sema::excluded_values> {
    const auto  arg{item.args.front()};
    const auto& src{attribute_arg_src(arg, item.src)};
    const auto  bound{[&](ref at) -> stdx::option<big_int> {
        const auto index{attribute_value(at, stdx::none, attribute_arg_src(at, src))};
        return index ? int_of(a_.comp_.constants(), *index) : stdx::none;
    }};
    const auto  values{[&] -> stdx::option<sema::excluded_values> {
        // A range is read by its bounds, never built as the array of its values
        const auto inst{as_inst(arg)};
        if (!inst || a_.mod().tag_of(*inst) != tag::range) {
            return bound(arg).transform(
                [](const big_int& one) { return sema::excluded_values{.lo = one, .hi = one}; });
        }

        const auto range{range_bounds_of(a_.mod(), *inst)};
        if (!range.lo || !range.hi || !range.inclusive) { return stdx::none; }
        const auto lo{bound(*range.lo)};
        const auto hi{bound(*range.hi)};
        if (!lo || !hi || *hi < *lo) { return stdx::none; }
        return sema::excluded_values{.lo = *lo, .hi = *hi};
    }()};
    if (!values) {
        DISCARD(a_.comp_.report(a_.u_,
                                src,
                                sema::error::ILLEGAL_ATTRIBUTE,
                                "Attribute 'excludes' requires a compile-time integer or an "
                                "ascending range `lo..=hi` of them"));
    }

    return values;
}

auto attributes::attribute_visibility(const attribute_item& item)
    -> stdx::option<ast::symbol_visibility> {
    const auto variant{attribute_variant(item, item.args.front(), "Visibility")};
    const auto visibility{variant ? ast::symbol_visibility_from_name(*variant) : stdx::none};
    if (visibility != ast::symbol_visibility::PROTECTED) { return visibility; }

    const auto& target{a_.comp_.ctx().target_info};
    if (target.format == target::object_format::ELF) { return visibility; }
    DISCARD(a_.comp_.report(a_.u_,
                            attribute_arg_src(item.args.front(), item.src),
                            sema::error::ILLEGAL_ATTRIBUTE,
                            fmt::format("Visibility '.protected' needs an ELF target; '{}' has no "
                                        "protected symbols",
                                        target.triple)));
    return stdx::none;
}

auto attributes::attribute_features(const attribute_item& item) -> std::vector<std::string> {
    const auto family{a_.comp_.ctx().target_info.cpu_family};

    std::vector<std::string> features;
    for (const auto arg : item.args) {
        const auto& src{attribute_arg_src(arg, item.src)};
        const auto  feature_type{a_.comp_.prelude_type("CpuFeature", a_.u_, src)};
        const auto  reported{a_.comp_.report_count()};
        const auto  index{feature_type ? attribute_value(arg, **feature_type, src) : stdx::none};
        const auto  variant{index ? a_.variant_name(*index) : stdx::none};
        const auto  at{variant && family ? std::ranges::find(family->ghoti_names, *variant)
                                         : std::vector<std::string>::const_iterator{}};
        // Another architecture's feature already said it names no variant here
        const auto named{as_inst(arg)};
        if (!index && a_.comp_.report_count() != reported && named &&
            a_.mod().tag_of(*named) == tag::implicit_access) {
            continue;
        }
        if (!variant || !family || at == family->ghoti_names.end()) {
            DISCARD(a_.comp_.report(
                a_.u_,
                src,
                sema::error::ILLEGAL_ATTRIBUTE,
                fmt::format("Attribute 'target_features' requires compile-time '{}' values",
                            sema::builtin_display_name(*a_.u_.source, "CpuFeature"))));
            continue;
        }

        const auto position{static_cast<usize>(at - family->ghoti_names.begin())};
        features.emplace_back(fmt::format("+{}", family->llvm_names[position]));
    }

    return features;
}

auto attributes::attribute_items(gsl::span<const inst_id> body)
    -> result<std::vector<attribute_item>> {
    const auto                  scope{a_.comptime_scope()};
    std::vector<attribute_item> items;
    for (const auto inst : body) {
        if (a_.mod().tag_of(inst) == tag::str) { continue; }
        if (a_.mod().tag_of(inst) != tag::attribute) {
            const auto ready{a_.prepare(inst)};
            if (!ready && ready.error() == stop::RUNTIME) {
                return a_.comp_.report_runtime_need(
                    a_.u_,
                    a_.src_of(inst),
                    sema::error::ILLEGAL_ATTRIBUTE,
                    "An attribute's argument must be known at compile time");
            }
            TRY(ready);
            continue;
        }

        auto       rec{a_.record(inst)};
        const auto kind{static_cast<attribute_kind>(rec.u32_field())};
        const auto args{rec.refs_field()};
        items.emplace_back(attribute_item{.kind = kind,
                                          .args = {args.begin(), args.end()},
                                          .src  = a_.src_of(inst),
                                          .inst = inst});
    }

    return items;
}

auto attributes::check_deprecation_message(const attribute_item& item) -> void {
    if (item.args.empty()) { return; }
    const auto inst{as_inst(item.args.front())};
    if (inst && a_.mod().tag_of(*inst) == tag::str) { return; }
    DISCARD(a_.comp_.report(a_.u_,
                            attribute_arg_src(item.args.front(), item.src),
                            sema::error::ILLEGAL_ATTRIBUTE,
                            "Attribute 'deprecated' takes a string literal message"));
}

auto attributes::check_bodyless_attributes(gsl::span<const inst_id> attrs) -> void {
    if (attrs.empty()) { return; }
    const auto items{attribute_items(attrs)};
    if (!items) { return; }

    // A member with no body has no literal for an attribute only a literal takes
    for (const auto& item : *items) {
        const auto targets{ast::attribute_spec_of(item.kind).targets};
        if (static_cast<bool>(targets & attribute_target::FN) &&
            !static_cast<bool>(targets & attribute_target::FN_DECL)) {
            report_misplaced(item, {.target = attribute_target::DECL});
        }
    }
}

auto attributes::fold_attributes(gsl::span<const inst_id> body, const attribute_site& site)
    -> result<sema::resolved_attributes> {
    sema::resolved_attributes resolved;
    if (body.empty()) { return resolved; }
    const auto items{TRY(attribute_items(body))};

    // A declaration's function-only attributes reach its literal, so a kind may come twice
    std::vector<attribute_item> applied;
    for (const auto& item : items) {
        const auto seen{!ast::attribute_spec_of(item.kind).repeatable &&
                        std::ranges::any_of(applied, [&](const attribute_item& earlier) {
                            return earlier.kind == item.kind;
                        })};
        if (seen) {
            DISCARD(a_.comp_.report(a_.u_,
                                    item.src,
                                    sema::error::ILLEGAL_ATTRIBUTE,
                                    fmt::format("Attribute '{}' is applied to both the declaration "
                                                "and its function literal",
                                                attribute_name(item.kind))));
            continue;
        }

        applied.emplace_back(item);
    }

    check_visibility_linkage(applied, site);
    for (const auto& item : applied) {
        const auto& spec{ast::attribute_spec_of(item.kind)};
        if (!static_cast<bool>(spec.targets & site.target)) {
            report_misplaced(item, site);
            continue;
        }

        switch (item.kind) {
        case attribute_kind::DISCARDABLE:
            if (site.returns_void) {
                DISCARD(a_.comp_.report(
                    a_.u_,
                    item.src,
                    sema::error::ILLEGAL_ATTRIBUTE,
                    "Attribute 'discardable' has no effect on a function that returns 'void'"));
            }
            resolved.discardable = attribute_bool(item);
            break;
        case attribute_kind::INLINE:
            if (const auto variant{attribute_variant(item, item.args.front(), "Inline")}) {
                const auto mode{ast::inline_mode_from_name(*variant)};
                if (mode != ast::inline_mode::DEFAULT) { resolved.inlining = mode; }
            }
            break;
        case attribute_kind::RELEASES:     resolved.releases = true; break;
        case attribute_kind::NAKED:        resolved.naked = attribute_bool(item); break;
        case attribute_kind::ALIGN:        resolved.alignment = attribute_alignment(item); break;
        case attribute_kind::DEPRECATED:   check_deprecation_message(item); break;
        case attribute_kind::VISIBILITY:   resolved.visibility = attribute_visibility(item); break;
        case attribute_kind::TESTING:      resolved.testing = true; break;
        case attribute_kind::TRACK_CALLER: resolved.track_caller = true; break;
        // A parameter takes it, which AstGen records on the parameter
        case attribute_kind::INVALIDATES:  break;
        // Only the borrow check reads it, where the function is called
        case attribute_kind::DISJOINT:
        case attribute_kind::ALLOCATOR:    break;
        case attribute_kind::NO_BUILTINS:  resolved.no_builtins = attribute_bool(item); break;
        case attribute_kind::TARGET_FEATURES:
            resolved.target_features = attribute_features(item);
            break;
        // AstGen expands a derive into impls and marks a pinned struct, so they never reach here
        case attribute_kind::DERIVE:
        case attribute_kind::PINNED:
        case attribute_kind::MOVE_ONLY:
        case attribute_kind::MUST_RELEASE: break;
        // AstGen keeps a `.declared` struct's order; the other layouts have their own syntax
        case attribute_kind::LAYOUT:
            if (const auto variant{attribute_variant(item, item.args.front(), "StructLayout")};
                variant && *variant != "auto" && *variant != "declared") {
                DISCARD(a_.comp_.report(
                    a_.u_,
                    item.src,
                    sema::error::ILLEGAL_ATTRIBUTE,
                    fmt::format("Attribute 'layout' takes '.auto' or "
                                "'.declared'; declare a '{} struct' instead",
                                *variant == "extern_packed" ? "extern packed" : *variant)));
            }
            break;
        case attribute_kind::MARK:
            resolved.markers.emplace_back(TRY(a_.resolve_type(item.args.front(), item.src)));
            break;
        case attribute_kind::EXCLUDES: resolved.excludes = attribute_excludes(item); break;
        case attribute_kind::FLATTEN:  resolved.flatten = true; break;
        // Only an import takes it, which the parser reads it on
        case attribute_kind::LINK:     break;
        // Read before analysis, where it decides whether there is a declaration at all
        case attribute_kind::CFG:      break;
        }
    }

    if (resolved.naked && resolved.inlining == ast::inline_mode::ALWAYS) {
        const auto inline_item{
            std::ranges::find(applied, attribute_kind::INLINE, &attribute_item::kind)};
        DISCARD(a_.comp_.report(a_.u_,
                                inline_item->src,
                                sema::error::ILLEGAL_ATTRIBUTE,
                                "A 'naked' function cannot be 'inline(.always)'"));
    }

    if (resolved.naked && !resolved.inlining) { resolved.inlining = ast::inline_mode::NEVER; }
    return resolved;
}

auto attributes::decl_attributes(const decl& d, const operand& value)
    -> result<sema::resolved_attributes> {
    const auto body{a_.mod().body(d.attrs_body)};
    if (body.empty()) { return sema::resolved_attributes{}; }

    // A declaration that names a function is checked as one, its literal's own list aside
    const auto fn{value.as_opt<function_ref>()};
    const bool callable{fn || value.is<generic_ref>()};
    auto       resolved{TRY(fold_attributes(
        body,
        {.target       = callable ? attribute_target::FN_DECL : attribute_target::DECL,
         .returns_void = fn && fn->fn->return_type->get_kind() == types::type_kind::VOID_,
         .declared_by  = d}))};

    // Without storage there is nothing to align
    const auto align{std::ranges::find_if(body, [&](inst_id inst) {
        return a_.mod().tag_of(inst) == tag::attribute &&
               static_cast<attribute_kind>(a_.record(inst).u32_field()) == attribute_kind::ALIGN;
    })};
    if (align != body.end() && !callable && d.has(decl_flags::COMPTIME)) {
        DISCARD(a_.comp_.report(a_.u_,
                                a_.src_of(*align),
                                sema::error::ILLEGAL_ATTRIBUTE,
                                "Attribute 'align' needs storage; a 'const' declaration has none"));
    }

    return resolved;
}

auto attributes::check_visibility_linkage(gsl::span<const attribute_item> items,
                                          const attribute_site&           site) -> void {
    const auto item{std::ranges::find(items, attribute_kind::VISIBILITY, &attribute_item::kind)};
    if (item == items.end()) { return; }
    const auto linked{decl_flags::PUBLIC | decl_flags::PUBLIC_MODULE | decl_flags::PUBLIC_PACKAGE |
                      decl_flags::EXPORT | decl_flags::EXTERN | decl_flags::WEAK};
    if (site.declared_by && (site.declared_by->flags & linked) != decl_flags::NONE) { return; }
    DISCARD(a_.comp_.report(a_.u_,
                            item->src,
                            sema::error::ILLEGAL_ATTRIBUTE,
                            "Attribute 'visibility' needs a symbol other objects can link to: a "
                            "'pub', 'export', 'extern', or 'weak' declaration"));
}

auto attributes::report_misplaced(const attribute_item& item, const attribute_site& site) -> void {
    const auto name{attribute_name(item.kind)};
    if (site.target == attribute_target::FIELD) {
        DISCARD(a_.comp_.report(a_.u_,
                                item.src,
                                sema::error::ILLEGAL_ATTRIBUTE,
                                fmt::format("Attribute '{}' cannot be applied to a field", name)));
        return;
    }

    const auto* what{ast::routes_to_fn_literal(item.kind)
                         ? "a declaration whose initializer is not a function literal"
                         : "a non-function declaration"};
    DISCARD(a_.comp_.report(a_.u_,
                            item.src,
                            sema::error::ILLEGAL_ATTRIBUTE,
                            fmt::format("Attribute '{}' cannot be applied to {}", name, what)));
}

auto attributes::quiet_deprecation() const -> bool {
    if (a_.fn_) {
        return a_.fn_->owner->uir->decl_at(a_.fn_->decl).has(decl_flags::QUIET_DEPRECATION);
    }
    const auto decl{a_.declaring_ ? a_.declaring_ : a_.statement_};
    return decl && a_.mod().decl_at(*decl).has(decl_flags::QUIET_DEPRECATION);
}

auto attributes::warn_deprecated(const mod::module_t&                     owner,
                                 const stdx::option<ast::attribute_list>& attributes,
                                 std::string_view                         name,
                                 const source&                            src) -> void {
    const auto deprecation{attributes ? attributes->find(attribute_kind::DEPRECATED)
                                      : stdx::option<const ast::attribute&>{}};
    if (!deprecation || quiet_deprecation()) { return; }

    // A message that isn't a string literal was already reported at the attribute itself
    std::string message{fmt::format("'{}' is deprecated", name)};
    if (const auto note{deprecation->args.empty()
                            ? stdx::none
                            : owner.ast.get_as_opt<ast::string_expr>(deprecation->args.front())}) {
        message += fmt::format(": {}", note->value);
    }

    a_.comp_.report_deprecated(a_.u_, src, std::move(message));
}

auto attributes::warn_deprecated_decl(const unit& owner, decl_id decl, const source& src) -> void {
    const auto& d{owner.uir->decl_at(decl)};
    if (!d.node) { return; }
    if (const auto stmt{owner.source->ast.get_as_opt<ast::decl_stmt>(*d.node)}) {
        warn_deprecated(*owner.source, stmt->attributes, owner.uir->string(d.name), src);
    }
}

auto attributes::warn_deprecated_field(types::type& type, usize index, const source& src) -> void {
    if (const auto st{type.get_data().as_opt<types::struct_t>()};
        st && index < st->ast_fields.size()) {
        warn_deprecated(
            st->enclosing, st->ast_fields[index].attributes, st->field_names[index], src);
    } else if (const auto ut{type.get_data().as_opt<types::union_t>()};
               ut && index < ut->ast_fields.size()) {
        warn_deprecated(
            ut->enclosing, ut->ast_fields[index].attributes, ut->field_names[index], src);
    }
}

auto attributes::in_testing_context() const -> bool {
    if (!a_.fn_) { return false; }
    if (a_.fn_->is_test) { return true; }

    if (a_.fn_->attributes && a_.fn_->attributes->testing) { return true; }

    // A closure written in a test or a `@[testing]` function is part of it
    const auto& declared{a_.fn_->owner->uir->decl_at(a_.fn_->decl)};
    if (declared.kind == decl_kind::TEST || testing_name(*a_.fn_->owner, a_.fn_->decl)) {
        return true;
    }
    if (a_.fn_->attributes) { return false; }

    // A generic's instance run at compile time hasn't folded its attributes, but the mark is syntax
    const auto& d{a_.fn_->owner->uir->decl_at(a_.fn_->decl)};
    return declares_literal(*a_.fn_->owner->uir, d, a_.fn_->func) &&
           testing_name(*a_.fn_->owner, a_.fn_->decl).has_value();
}

auto attributes::testing_name(const unit& owner, decl_id decl) -> stdx::option<std::string> {
    const auto& d{owner.uir->decl_at(decl)};
    if (!d.node) { return stdx::none; }
    const auto& tree{owner.source->ast};
    const auto  stmt{tree.get_as_opt<ast::decl_stmt>(*d.node)};
    if (!stmt) { return stdx::none; }

    // The mark may be on the declaration or on the literal it is initialized with
    const auto marked{[](const stdx::option<ast::attribute_list>& attributes) {
        return attributes && attributes->find(attribute_kind::TESTING);
    }};
    const auto literal{stmt->value ? tree.get_as_opt<ast::function_expr>(*stmt->value)
                                   : stdx::option<const ast::function_expr&>{}};
    if (!marked(stmt->attributes) && !(literal && marked(literal->attributes))) {
        return stdx::none;
    }

    return std::string{owner.uir->string(d.name)};
}

auto attributes::written_in_test_only(const source& src) const -> bool {
    const auto& tree{a_.u_.source->ast};
    const auto  at{a_.comp_.location_of(a_.u_, src)};
    const auto  within{[&](ast::node_id id) {
        return tree.location_of(id) <= at && at <= tree.end_location_of(id);
    }};

    for (const auto id : tree.nodes_of<ast::test_stmt>()) {
        if (within(id)) { return true; }
    }
    for (const auto id : tree.nodes_of<ast::decl_stmt>()) {
        if (ast::is_test_only(tree, id) && within(id)) { return true; }
    }
    for (const auto id : tree.nodes_of<ast::impl_stmt>()) {
        if (ast::is_test_only(tree, id) && within(id)) { return true; }
    }
    // An arm only a test build takes, its predicate `testing` alone
    for (const auto id : tree.nodes_of<ast::cfg_stmt>()) {
        for (const auto& arm : tree.get_as<ast::cfg_stmt>(id).arms) {
            if (!arm.predicate || arm.items.empty() || !arm.close) { continue; }
            const auto ident{tree.get_as_opt<ast::identifier_expr>(ast::node_id{*arm.predicate})};
            if (!ident || ident->name != "testing") { continue; }
            if (tree.location_of(ast::node_id{arm.items.front()}) <= at && at <= *arm.close) {
                return true;
            }
        }
    }
    return false;
}

auto attributes::testing_use_name(const unit& owner, decl_id decl, const operand& value)
    -> stdx::option<std::string> {
    if (auto marked{testing_name(owner, decl)}) { return marked; }
    const auto fn{value.as_opt<function_ref>()};
    if (!fn || !fn->fn->attributes || !fn->fn->attributes->testing) { return stdx::none; }
    return std::string{owner.uir->string(owner.uir->decl_at(decl).name)};
}

auto attributes::check_testing_use(std::string_view name, bool called, const source& src)
    -> result<void> {
    // A test may call it, pass it along or capture it, since all of that stays in the test
    if (in_testing_context() || written_in_test_only(src)) { return {}; }
    if (!called) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TESTING_FN_OUTSIDE_TEST,
            fmt::format("'{}' is a `@[testing]` function, so only a test or another `@[testing]` "
                        "function may use it",
                        name));
    }
    return a_.comp_.report(a_.u_,
                           src,
                           sema::error::TESTING_FN_OUTSIDE_TEST,
                           fmt::format("'{}' is a `@[testing]` function, so only a test or another "
                                       "`@[testing]` function may call it",
                                       name));
}

auto attributes::check_testing_ref(inst_id inst, bool called) -> result<void> {
    const auto found{a_.testing_refs_.find(inst)};
    if (found == a_.testing_refs_.end() || a_.naming_test_subject_) { return {}; }
    return check_testing_use(found->second, called, a_.src_of(inst));
}

} // namespace ghoti::sema::analysis
