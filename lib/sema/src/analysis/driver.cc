#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream> // IWYU pragma: keep
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/base.h>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "bounded_bodies.hh"
#include "calls.hh"
#include "conformance.hh"
#include "decls.hh"
#include "entry.hh"
#include "frames.hh"
#include "generators.hh"
#include "generics.hh"
#include "gir/const_value.hh"
#include "gir/entry.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "gir/module.hh"
#include "gir/place.hh"
#include "gir/verifier.hh" // IWYU pragma: keep
#include "impls.hh"
#include "module/sema/error.hh"
#include "module/stdlib.hh"
#include "races.hh"
#include "region_slots.hh"
#include "revision.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/c_header.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/astgen/astgen.hh"
#include "sema/cfg_evaluator.hh"
#include "sema/context.hh"
#include "sema/peer_type.hh"
#include "sema/sema.hh"
#include "sema/suppressions.hh"
#include "sema/uir/uir.hh"
#include "sema/unused.hh"
#include "sema/warnings.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/float128.hh"
#include "support/float_math.hh"
#include "support/int128.hh"
#include "support/path_utils.hh"
#include "syntax/builtins.hh"
#include "target/info.hh"
#include "types/ip/index.hh"
#include "types/kinds.hh"
#include "types/ownership.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace {

// How deep compile-time calls may nest until `@setEvalRecursionLimit` changes it
constexpr usize DEFAULT_RECURSION_LIMIT{256};

} // namespace

compilation::compilation(sema::context& ctx, const program& prog, analyze_options opts)
    : ctx_{ctx}, prog_{prog}, opts_{std::move(opts)},
      gir_{*prog.root, ctx.arena, ctx.pool.intern()}, ptr_bits_{ctx.target_info.facts.ptr_bits},
      limits_{.recursion  = DEFAULT_RECURSION_LIMIT,
              .unroll     = ctx.eval_unroll_limit,
              .steps      = ctx.eval_step_limit,
              .heap_bytes = ctx.eval_heap_limit},
      nominal_base_{ctx.nominals_declared} {
    // The builtin types are resolved when the prelude is injected
    ctx_.inject_prelude();

    for (const auto& lowered : prog.modules) { add_unit(*lowered.source, lowered.result.uir); }

    if (!ctx_.modules.has_builtin_module()) { return; }
    auto&      builtin_mod{ctx_.modules.builtin_module()};
    const auto cfg{sema::cfg_context::from(ctx_)};
    prelude_.emplace(astgen::lower_module(builtin_mod, {.cfg = cfg, .modules = ctx_.modules}));
    if (!prelude_->diagnostics.empty()) { return; }
    prelude_unit_.emplace(add_unit(builtin_mod, prelude_->uir).index);
}

namespace {

// Whether `path` is the prelude's own file, by its name and by what only the prelude declares
[[nodiscard]] auto is_prelude_file(const std::filesystem::path& path, const module_t& uir) -> bool {
    if (path.filename() != "builtin.gh" || path.parent_path().filename() != "sema") {
        return false;
    }
    constexpr std::array DECLARED{std::string_view{"Option"},
                                  std::string_view{"Generator"},
                                  std::string_view{"AsyncFrame"},
                                  std::string_view{"Drop"},
                                  std::string_view{"Copy"}};
    return std::ranges::all_of(DECLARED, [&](std::string_view name) {
        return std::ranges::any_of(uir.root_namespace().decls, [&](decl_id id) {
            return uir.string(uir.decl_at(id).name) == name;
        });
    });
}

} // namespace

compilation::compilation(sema::context&     ctx,
                         const program&     prog,
                         analyze_options    opts,
                         const compilation& parent)
    : ctx_{ctx}, prog_{prog}, opts_{std::move(opts)}, units_{parent.units_}, decls_{parent.decls_},
      instances_{parent.instances_}, generators_{parent.generators_},
      closure_bodies_{parent.closure_bodies_}, closure_generics_{parent.closure_generics_},
      const_functions_{parent.const_functions_}, plain_functions_{parent.plain_functions_},
      local_count_{parent.local_count_}, literal_digits_{parent.literal_digits_},
      generics_{parent.generics_}, impls_{parent.impls_}, impl_instances_{parent.impl_instances_},
      impl_matches_{parent.impl_matches_}, impl_names_{parent.impl_names_},
      interface_bound_{parent.interface_bound_}, bound_entries_{parent.bound_entries_},
      specific_over_{parent.specific_over_}, overlapping_{parent.overlapping_},
      disjoint_impls_{parent.disjoint_impls_}, instances_by_key_{parent.instances_by_key_},
      instances_by_symbol_{parent.instances_by_symbol_},
      gir_{*prog.root, ctx.arena, ctx.pool.intern()}, ptr_bits_{parent.ptr_bits_},
      allocs_{parent.allocs_}, memo_{parent.memo_}, limits_{.recursion  = DEFAULT_RECURSION_LIMIT,
                                                            .unroll     = ctx.eval_unroll_limit,
                                                            .steps      = ctx.eval_step_limit,
                                                            .heap_bytes = ctx.eval_heap_limit},
      break_origins_{parent.break_origins_}, next_frame_{parent.next_frame_},
      literal_globals_{parent.literal_globals_}, nominals_{parent.nominals_},
      nominal_base_{parent.nominal_base_}, merges_{parent.merges_},
      nominal_ids_{parent.nominal_ids_}, call_type_counts_{parent.call_type_counts_},
      vtables_{parent.vtables_}, prelude_unit_{parent.prelude_unit_},
      kernel_units_{parent.kernel_units_}, symbols_{parent.symbols_},
      exported_names_{parent.exported_names_}, declared_names_{parent.declared_names_},
      scope_numbers_{parent.scope_numbers_}, generic_versions_{parent.generic_versions_},
      exports_{parent.exports_}, requirements_{parent.requirements_},
      derived_requirements_{parent.derived_requirements_}, own_derives_{parent.own_derives_},
      stand_ins_{parent.stand_ins_}, bounded_seen_{parent.bounded_seen_},
      bounded_impls_seen_{parent.bounded_impls_seen_}, derived_matches_{parent.derived_matches_},
      broken_impls_{parent.broken_impls_}, tests_{parent.tests_},
      anonymous_tests_{parent.anonymous_tests_}, parent_{parent},
      inherited_units_{static_cast<u32>(parent.units_.size())},
      inherited_impls_{parent.impls_.size()}, inherited_checks_{parent.inherited_checks_},
      impl_patterns_{parent.impl_patterns_}, requested_sealed_{parent.requested_sealed_},
      analyzed_sealed_{parent.analyzed_sealed_}, sealed_borrows_{parent.sealed_borrows_},
      sealed_members_{parent.sealed_members_}, sealed_defaults_{parent.sealed_defaults_},
      sealed_vtables_{parent.sealed_vtables_}, sealed_growth_{parent.sealed_growth_},
      sealed_values_{parent.sealed_values_}, comptime_read_{parent.comptime_read_} {
    unreadable_     = parent.unreadable_;
    probe_made_     = parent.probe_made_;
    probe_reached_  = parent.probe_reached_;
    drop_instances_ = parent.drop_instances_;
    names_units_    = parent.names_units_;
    names_impls_    = parent.names_impls_;
    ASSERT(parent.frozen_, "an analysis is layered only over a frozen one");
    ASSERT(ctx_.nominals_declared == nominal_base_ + nominals_.size(),
           "a layer's context continues its parent's numbering");
    inherited_checks_.insert(parent.checked_impls_.begin(), parent.checked_impls_.end());

    for (const auto& lowered : prog.modules) {
        ASSERT(ctx_.modules.owns(*lowered.source), "a layer lowers only its own modules");
        add_unit(*lowered.source, lowered.result.uir);
    }
    for (const auto& revised : prog.revised) {
        if (!comp::revisions{*this}.add_revision(revised)) { misfit_ = true; }
    }
}

auto compilation::add_unit(mod::module_t& source, const module_t& uir, bool late) -> const unit& {
    const auto u{arena_.make<unit>(unit{.source          = &source,
                                        .uir             = &uir,
                                        .index           = static_cast<u32>(units_.size()),
                                        .late            = late,
                                        .is_prelude_file = is_prelude_file(source.path, uir)})};
    units_.emplace_back(u);
    decls_.emplace_back(uir.decls().size());
    return *u;
}

auto compilation::prelude_decl(std::string_view name, const unit& user, const source& use)
    -> result<operand> {
    if (!prelude_unit_) {
        return report(user,
                      use,
                      sema::error::UNDECLARED_IDENTIFIER,
                      fmt::format("'{}' is declared by the `builtin` module, which this program "
                                  "didn't load",
                                  name));
    }
    const auto& u{*units_[*prelude_unit_]};
    for (const auto decl : u.uir->root_namespace().decls) {
        if (u.uir->string(u.uir->decl_at(decl).name) == name) {
            return comp::decls{*this}.analyze_decl(u, decl, *u.uir->decl_at(decl).node);
        }
    }

    return report(user,
                  use,
                  sema::error::UNDECLARED_IDENTIFIER,
                  fmt::format("The `builtin` module doesn't declare '{}'", name));
}

auto compilation::math_kernel(math_function    function,
                              std::string_view name,
                              const unit&      user,
                              const source&    use) -> result<gsl::not_null<instance*>> {
    auto& loaded{kernel_units_[std::to_underlying(function)]};
    if (!loaded) {
        // Only the builtin's own file and what it imports
        const auto core{mod::find_core()};
        const auto path{core.transform([&](const std::filesystem::path& c) {
            return c.parent_path() / "kernels" / fmt::format("{}.gh", math_function_name(function));
        })};
        if (!path) {
            return report(user,
                          use,
                          sema::error::COMPTIME_EVALUATION_FAILED,
                          "Folding this needs the math kernels in `lib/core/kernels`, which "
                          "weren't found");
        }
        const auto root{ctx_.modules.try_get_file_module(*path)};
        if (!root) {
            return report(user,
                          use,
                          sema::error::COMPTIME_EVALUATION_FAILED,
                          fmt::format("The math kernel '{}' couldn't be loaded: {}",
                                      path->string(),
                                      root.error().get_message().value_or("unknown error")));
        }
        if ((*root)->is_errored()) {
            return report(user,
                          use,
                          sema::error::COMPTIME_EVALUATION_FAILED,
                          fmt::format("The math kernel '{}' failed to compile", path->string()));
        }

        // A program importing `core`, std or compiler_rt already has them as units
        const auto cfg{sema::cfg_context::from(ctx_)};
        for (auto& item : astgen::lower_reachable(**root, {.cfg = cfg, .modules = ctx_.modules})) {
            const auto all{units()};
            if (std::ranges::any_of(
                    all, [&](const unit& u) { return u.source.get() == item.source.get(); })) {
                continue;
            }
            const auto lowered{arena_.make<lowered_module>(std::move(item))};
            add_unit(*lowered->source, lowered->result.uir, true);
        }
        const auto all{units()};
        const auto kernel{std::ranges::find_if(
            all, [&](const unit& u) { return u.source.get() == root->get(); })};
        ASSERT(kernel != all.end(), "a kernel file is lowered with what it imports");
        loaded = (*kernel).index;
    }

    const auto& u{*units_[*loaded]};
    for (const auto decl : u.uir->root_namespace().decls) {
        if (u.uir->string(u.uir->decl_at(decl).name) != name) { continue; }
        const auto value{TRY(comp::decls{*this}.analyze_decl(u, decl, *u.uir->decl_at(decl).node))};
        const auto fn{value.as_opt<function_ref>()};
        ASSERT(fn, "every math kernel is a function");
        return fn->fn;
    }
    UNREACHABLE("each kernel file names its function for every float type");
}

auto compilation::prelude_function(std::string_view name, const unit& user, const source& use)
    -> result<gsl::not_null<instance*>> {
    // A program's own module-level function of the name overrides the `weak` default
    auto& names{*TRY(declared_names())};
    if (const auto found{names.candidates.find(std::string{name})};
        found != names.candidates.end()) {
        for (const auto& candidate : found->second) {
            if (prelude_unit_ && candidate.unit == *prelude_unit_) { continue; }
            const auto& u{*units_[candidate.unit]};
            const auto& d{u.uir->decl_at(candidate.decl)};

            // One in the root module wins even when it is `weak` itself
            if (d.owner || (d.has(decl_flags::WEAK) && !is_root(u)) ||
                (d.has(decl_flags::EXTERN) && !d.value_body)) {
                continue;
            }
            const auto value{TRY(comp::decls{*this}.analyze_decl(u, candidate.decl, *d.node))};
            if (const auto fn{value.as_opt<function_ref>()}) {
                request_body(*fn->fn);
                return fn->fn;
            }
        }
    }

    const auto value{TRY(prelude_decl(name, user, use))};
    const auto fn{value.as_opt<function_ref>()};
    ASSERT(fn, "the `builtin` module's entry points are functions");
    request_body(*fn->fn);
    return fn->fn;
}

auto compilation::prelude_type(std::string_view name, const unit& user, const source& use)
    -> result<gsl::not_null<types::type*>> {
    const auto value{TRY(prelude_decl(name, user, use))};
    const auto index{value.as_opt<ip::index>()};
    ASSERT(index && constants().is_type(*index), "the `builtin` module's named types are types");

    auto& type{constants().type_at(*index)};
    TRY(require_fields(user, use, type));
    return &type;
}

auto compilation::run(bool keep) -> outcome {
    PROFILE_FUNCTION();
    ASSERT(!frozen_, "a frozen analysis isn't run again");
    if (misfit_) {
        return outcome{.gir = stdx::none, .diagnostics = sema::diagnostics{}, .misfit = true};
    }
    analyze_roots();
    drain_queue();
    settle_probed_calls();
    settle_probe_leftovers();
    comp::bounded_bodies{*this}.check_bounded_generics();
    comp::conformance{*this}.check_deferred_twins();
    comp::region_slots{*this}.check_given_functions();
    comp::races{*this}.check();
    // A type may first be resolved in a probe, whose warnings go nowhere
    for (usize i{0}; i < nominals_.size(); ++i) {
        const auto& n{*nominals_[i]};
        if (!n.sealed && n.state == nominal_state::RESOLVED) {
            comp::region_slots{*this}.check_fields(n);
        }
    }
    report_unused();
    report_hidden_modules();
    // A frame still suspended once analysis ends can't be resumed by anything
    comp::frames{*this}.tear_down_frames();
    finish_indexes();
    if (cancelled()) {
        return outcome{.gir = stdx::none, .diagnostics = sema::diagnostics{}, .cancelled = true};
    }
    if (misfit_) {
        return outcome{.gir = stdx::none, .diagnostics = sema::diagnostics{}, .misfit = true};
    }
    check_main_visibility();
    comp::calls{*this}.check_call_modifiers();
    comp::entry{*this}.apply_exports();
    stdx::option<std::string> c_header;
    if (ctx_.c_header_name && diagnostics_.empty()) {
        c_header = c_header_writer{*this}.write(*ctx_.c_header_name);
    }

    // Logs print with the warnings, in the order they were reached
    for (auto& log : logs_) { warnings_.emplace_back(std::move(log)); }
    outcome out{
        .gir         = stdx::none,
        .diagnostics = sema::diagnostics{},
        .warnings    = std::move(warnings_),
        .root_values = root_values(),
        .c_header    = std::move(c_header),
    };
    if (!diagnostics_.empty()) {
        out.diagnostics = std::move(diagnostics_);
        return out;
    }
    if (keep || !opts_.emit) { return out; }

    gir::add_test_support(gir_,
                          {.bool_type = ctx_.get_builtin_resolved_type(types::type_kind::BOOL),
                           .table     = test_table_});
    mark_root_items();
    // Results and temporaries are written where they end up, never copied there
    gir::place_results(gir_);
#ifndef GHOTI_DIST
    // A module already in error poisons what reads it instead
    const bool sound{std::ranges::all_of(units(), [](const unit& u) {
        return u.source->is_ok() && u.source->parse_diagnostics.empty();
    })};
    // Sema builds well-formed GIR by construction, so a violation is a compiler bug.
    if (const auto found{sound ? gir::verify(gir_) : std::vector<gir::violation>{}};
        !found.empty()) {
        fmt::print(std::cerr, "GIR verifier:\n{}", gir::format_violations(found));
        std::abort();
    }
#endif
    out.gir.emplace(std::move(gir_));
    return out;
}

auto compilation::shown_value(ip::index value) -> stdx::option<std::string> {
    if (constants().is_type(value)) { return stdx::none; }
    if (const auto variant{variant_name(value)}) { return fmt::format(".{}", *variant); }

    const auto& data{constants().value_at(value).data};
    const bool  scalar{data.is<i64>() || data.is<u64>() || data.is<i128>() || data.is<u128>() ||
                       data.is<big_int>() || data.is<f128>() || data.is<bool>()};
    if (!scalar) { return stdx::none; }
    // The same few values are declared over and over, and a float's shortest digits are slow
    const auto [shown, fresh]{shown_values_.try_emplace(value)};
    if (fresh) { shown->second = gir::const_value::from_interned(constants(), value).mangle(); }
    return shown->second;
}

auto compilation::interface_method_name(const mod::module_t& m, ast::node_id signature)
    -> stdx::option<ast::node_id> {
    const auto [names, fresh]{interface_method_names_.try_emplace(&m)};
    if (fresh) {
        for (const auto id : m.ast.nodes_of<ast::interface_expr>()) {
            for (const auto& method : m.ast.get_as<ast::interface_expr>(id).methods) {
                names->second.emplace(ast::node_id{method.signature}.get_index(),
                                      ast::node_id{method.name});
            }
        }
    }
    const auto found{names->second.find(signature.get_index())};
    if (found == names->second.end()) { return stdx::none; }
    return found->second;
}

auto compilation::note_borrows(const unit& u, ast::node_id name, std::string shown) -> void {
    if (owns(u)) {
        u.source->index.set_borrows(name, std::move(shown));
        return;
    }
    sema::index::keep_fuller(ctx_.shown_borrows[u.source][name.get_index()], std::move(shown));
}

auto compilation::finish_indexes() -> void {
    if (!opts_.index) { return; }
    // Measuring a frame may analyze its body, which indexes names and may measure more
    const auto layout{ctx_.target_info.layout};
    while (!pending_layouts_.empty() || !pending_futures_.empty()) {
        for (const auto& pending : std::exchange(pending_layouts_, {})) {
            if (!layout_settled(*pending.type)) { continue; }
            pending.owner->index.set_layout(pending.name,
                                            {.size  = gir::size_of(*pending.type, layout),
                                             .align = gir::align_of(*pending.type, layout)});
        }
        for (const auto& pending : std::exchange(pending_futures_, {})) {
            const auto& gen{*pending.generator};
            if (gen.failed || !layout_settled(*gen.type)) { continue; }
            pending.owner->index.set_future(pending.name,
                                            {.output    = ctx_.type_display_name(*gen.yields),
                                             .size      = gir::size_of(*gen.type, layout),
                                             .is_async  = gen.kind == frame_kind::ASYNC,
                                             .is_stream = gen.kind == frame_kind::STREAM});
        }
    }

    // Put in order last, once nothing analyzed here adds a name
    for (usize i{inherited_units_}; i < units_.size(); ++i) {
        auto& m{*units_[i]->source};
        // Nothing else indexes the names the `builtin` module was lowered with
        if (prelude_unit_ && units_[i]->index == *prelude_unit_) {
            astgen::index_names(m, prelude_->names);
            continue;
        }
        m.index.finish(m);
    }
}

auto compilation::layout_settled(const types::type& type) -> bool {
    // The types a by-value part reaches, or none when one's fields aren't resolved yet
    const auto parts_of{
        [&](const types::type& t) -> stdx::option<std::vector<gsl::not_null<const types::type*>>> {
            const auto& data{t.get_data()};
            if (const auto arr{data.as_opt<types::array>()}) {
                return std::vector<gsl::not_null<const types::type*>>{&arr->underlying};
            }
            if (const auto closure{data.as_opt<types::closure_t>()}) {
                std::vector<gsl::not_null<const types::type*>> stored;
                for (const auto& capture : closure->captures) {
                    stored.emplace_back(capture.storage_type);
                }
                return stored;
            }
            const auto kind{t.get_kind()};
            // A frame is laid out once its body was split, which a failed body never is
            if (kind == types::type_kind::FRAME) {
                const auto layout{types::frame_layout(t)};
                if (!layout) { return stdx::none; }
                return std::vector<gsl::not_null<const types::type*>>{&*layout};
            }
            const bool nominal{kind == types::type_kind::STRUCT ||
                               kind == types::type_kind::UNION || kind == types::type_kind::ENUM};
            if (!nominal) { return std::vector<gsl::not_null<const types::type*>>{}; }
            // A tuple a builtin made, as a frame's layout is, has no declaration to resolve
            const auto n{nominal_of(t)};
            const auto tuple{data.as_opt<types::struct_t>()};
            const bool anonymous{!n && tuple && tuple->is_tuple};
            if (!anonymous && (!n || n->state != nominal_state::RESOLVED)) { return stdx::none; }

            std::vector<gsl::not_null<const types::type*>> parts;
            const auto                                     add{[&](const auto& fields) {
                for (const auto field : fields) {
                    if (!field) { return false; }
                    parts.emplace_back(&*field);
                }
                return true;
            }};
            if (const auto st{data.as_opt<types::struct_t>()}) {
                if (!add(st->fields)) { return stdx::none; }
            } else if (const auto ut{data.as_opt<types::union_t>()}) {
                if (!add(ut->fields)) { return stdx::none; }
            } else if (!data.is<types::enum_t>()) {
                return stdx::none;
            }
            return parts;
        }};

    struct frame {
        gsl::not_null<const types::type*>              type;
        std::vector<gsl::not_null<const types::type*>> parts;
        usize                                          next{0};
    };
    std::vector<frame>                                              stack;
    ankerl::unordered_dense::set<gsl::not_null<const types::type*>> open;
    ankerl::unordered_dense::set<gsl::not_null<const types::type*>> settled;

    const auto enter{[&](const types::type& t) {
        // Prevent a cycle by not rechecking a type
        if (settled.contains(&t)) { return true; }

        // Must hold itself by value if its still open, which is reported as an error elsewhere
        if (open.contains(&t)) { return false; }
        auto parts{parts_of(t)};
        if (!parts) { return false; }
        open.insert(&t);
        stack.emplace_back<frame>({.type = &t, .parts = std::move(*parts)});
        return true;
    }};

    if (!enter(type)) { return false; }
    while (!stack.empty()) {
        auto& top{stack.back()};
        if (top.next == top.parts.size()) {
            open.erase(top.type);
            settled.insert(top.type);
            stack.pop_back();
            continue;
        }
        const auto part{top.parts[top.next++]};
        if (!enter(*part)) { return false; }
    }
    return true;
}

auto compilation::analyze_roots() -> void {
    // Every impl is known before anything looks a member up
    for (usize i{inherited_units_}; i < units_.size(); ++i) {
        const auto& u{*units_[i]};
        // A revised module's impls are its old unit's
        if (revision_of(u)) { continue; }
        for (const auto decl : u.uir->root_namespace().decls) {
            if (u.uir->decl_at(decl).kind == decl_kind::IMPL) {
                comp::impls{*this}.register_impl(u, decl);
            }
        }
    }
    comp::impls{*this}.check_impl_coherence();

    // By index, since an analysis can add the math kernels' units, which are analyzed on demand
    const auto roots{units_.size()};
    const auto tested{ctx_.testing ? comp::entry{*this}.test_units()
                                   : std::vector<bool>(roots, false)};
    for (usize i{inherited_units_}; i < roots; ++i) {
        const auto& u{*units_[i]};
        if (prelude_unit_ && u.index == *prelude_unit_) { continue; }
        if (const auto rev{revision_of(u)}) {
            comp::revisions{*this}.analyze_revision(*rev);
            if (cancelled()) { return; }
            continue;
        }
        // A module an earlier analysis checked is analyzed only where something reaches it
        const bool checked{opts_.check_all && !opts_.checked_before.contains(u.source.get())};
        const bool tests_run{ctx_.testing && (opts_.library_tests || !is_library_unit(u)) &&
                             (tested[u.index] || (opts_.test_all && checked))};
        for (const auto decl : u.uir->root_namespace().decls) {
            const auto& d{u.uir->decl_at(decl)};
            switch (d.kind) {
            case decl_kind::VALUE: {
                // A declaration that is only `@compileError(...)` reports where it is used
                if (is_deferred_error(u, d) || (!checked && !is_lazy_root(u, d))) { break; }

                const auto value{comp::decls{*this}.analyze_decl(u, decl, *d.node)};
                // A generic function has no one symbol to export
                if (value && d.has(decl_flags::EXPORT) && value->is<generic_ref>()) {
                    DISCARD(report(u,
                                   source{*d.node},
                                   sema::error::TYPE_MISMATCH,
                                   "'export' can't export a generic function; export a "
                                   "non-generic wrapper that calls one instantiation"));
                    break;
                }
                if (!value || !checked) { break; }
                if (const auto g{value->as_opt<generic_ref>()}) {
                    comp::bounded_bodies{*this}.note_bounded_generic(*g->fn);
                }
                if (const auto type{comp::decls{*this}.declared_type(u, d.value_body, *value)}) {
                    comp::decls{*this}.analyze_members(u, *type);
                }

                break;
            }
            case decl_kind::IMPORT: break;
            case decl_kind::TEST:
                if (tests_run) { comp::entry{*this}.analyze_test(u, decl); }
                break;
            case decl_kind::IMPL:
                if (checked) { comp::impls{*this}.analyze_impl_roots(u, decl); }
                break;
            case decl_kind::COMPTIME: {
                // A top-level statement is checked but never run
                const auto body{u.uir->body(d.value_body)};
                analyzer   block{*this, u};
                if (!u.source->ast.get_as_opt<ast::block_stmt>(*d.node)) {
                    block.checking_statement(decl);
                    DISCARD(block.analyze_unemitted(body));
                    break;
                }

                DISCARD(block.eval_comptime(body));
                break;
            }
            }

            if (cancelled()) { return; }
        }
    }
}

auto compilation::is_lazy_root(const unit& u, const decl& d) const -> bool {
    // Top-level statements stay roots, since `@export` is written in them
    if (d.has(decl_flags::EXPORT)) { return true; }
    if (!is_root(u) || d.owner) { return false; }
    const auto name{u.uir->string(d.name)};
    return name == ctx_.user_main_name || name == PANIC_HANDLER;
}

auto compilation::check_main_visibility() -> void {
    // Only an executable's `main` must be `pub`, and one exported as `main` needn't be
    if (ctx_.testing || !comp::entry{*this}.start_unit() || root_unit().source->is_start) {
        return;
    }
    const bool exported{std::ranges::any_of(
        exports_, [](const function_export& e) { return e.name == "main" && !e.from_start; })};
    if (exported) { return; }

    const auto main{user_main_decl()};
    if (!main || main->has(decl_flags::PUBLIC)) { return; }
    DISCARD(report(root_unit(),
                   source{*main->node},
                   sema::error::TYPE_MISMATCH,
                   fmt::format("'{}' function must be declared 'pub'", ctx_.user_main_name)));
}

auto compilation::user_main_decl() const -> stdx::option<const decl&> {
    // A test build's entry is the program's own `test_runner`
    const std::string_view name{ctx_.testing ? std::string_view{"test_runner"}
                                             : std::string_view{ctx_.user_main_name}};
    const auto&            u{root_unit()};
    for (const auto id : u.uir->root_namespace().decls) {
        const auto& d{u.uir->decl_at(id)};
        if (d.kind == decl_kind::VALUE && !d.owner && d.node && u.uir->string(d.name) == name) {
            return d;
        }
    }
    return stdx::none;
}

auto compilation::drain_queue() -> void {
    PROFILE_FUNCTION();
    while (!queue_.empty() && !cancelled()) {
        const auto fn{queue_.back()};
        queue_.pop_back();
        if (body_analyzed(*fn)) { continue; }
        // A signature holding types, known once its fields are, leaves no runtime body
        const auto& d{fn->owner->uir->decl_at(fn->decl)};
        if (d.node) {
            const auto settled{settle_comptime_only(*fn, *fn->owner, source{*d.node})};
            if (!settled || *settled) { continue; }
        }
        DISCARD(analyze_body(*fn));
    }
}

auto compilation::settle_probed_calls() -> void {
    // A frame's body is laid out once, so real code that reaches it later analyzes nothing
    for (usize i{0}; !probe_reached_.empty() && i < gir_.get_functions().size(); ++i) {
        for (const auto segment : gir_.get_functions()[i]->get_segments()) {
            for (const auto inst : segment->get_instructions()) {
                if (inst->callee_name) { reach_again(*inst->callee_name); }
            }
        }
        if (i + 1 == gir_.get_functions().size()) { drain_queue(); }
    }
}

auto compilation::settle_probe_leftovers() -> void {
    if (probe_made_.empty()) { return; }
    PROFILE_FUNCTION();
    ankerl::unordered_dense::map<std::string_view, gsl::not_null<instance*>> functions;
    for (const auto fn : instances_) { functions.try_emplace(fn->symbol, fn); }

    // The constants still to read, each with whether something a probe made holds it
    std::vector<std::pair<ip::index, bool>> pending;
    std::vector<std::string_view>           opened;
    ankerl::unordered_dense::set<u32>       seen_kept;
    ankerl::unordered_dense::set<u32>       seen_held;

    // The first kept use of what a probe made opens it, and a function it names gets a body
    const auto note{[&](std::string_view name, bool held) {
        if (probe_made_.erase(name) != 0) {
            opened.emplace_back(name);
            return;
        }
        const auto fn{held ? functions.find(name) : functions.end()};
        if (fn != functions.end()) { request_body(*fn->second); }
    }};
    const auto read{[&](const gir::value& v, bool held) {
        if (const auto at{v.data.as_opt<ip::index>()}) { pending.emplace_back(*at, held); }
    }};
    const auto open{[&](std::string_view name) {
        if (const auto global{global_named(name)}) {
            if (global->init_value) { read(*global->init_value, true); }
            if (global->const_init) { pending.emplace_back(*global->const_init, true); }
        }
        for (const auto& u : units()) {
            for (const auto& vtable : u.source->dyn_vtables) {
                if (vtable.symbol != name) { continue; }
                for (const auto& slot : vtable.slots) { note(slot, true); }
            }
        }
    }};
    const auto scan{[&](ip::index at, bool held) {
        auto& seen{held ? seen_held : seen_kept};
        if (constants().is_type(at) || !seen.insert(std::to_underlying(at)).second) { return; }
        const auto& known{constants().value_at(at)};
        const auto  kind{known.type.transform([](const types::type& t) { return t.get_kind(); })};
        const bool  callable{kind == types::type_kind::FUNCTION ||
                             kind == types::type_kind::CLOSURE};
        if (const auto symbol{known.data.as_opt<std::string>()}; symbol && held && callable) {
            note(*symbol, true);
        }
        if (const auto address{known.data.as_opt<ip::address_value>()}) {
            note(address->symbol, held);
            for (const auto pointee : address->pointee) { pending.emplace_back(pointee, held); }
        }
        if (const auto object{known.data.as_opt<ip::dyn_value>()}) {
            note(object->data_symbol, held);
            note(object->vtable_symbol, held);
            if (object->object) { pending.emplace_back(*object->object, held); }
        }
        if (const auto aggregate{known.data.as_opt<ip::aggregate_value>()}) {
            for (const auto element : aggregate->elements) {
                if (element) { pending.emplace_back(*element, held); }
            }
        }
        if (const auto variant{known.data.as_opt<ip::union_value>()}) {
            for (const auto part : variant->payload) { pending.emplace_back(part, held); }
        }
    }};
    const auto settle{[&] {
        while (!pending.empty() || !opened.empty()) {
            if (!opened.empty()) {
                const auto name{opened.back()};
                opened.pop_back();
                open(name);
                continue;
            }
            const auto [at, held]{pending.back()};
            pending.pop_back();
            scan(at, held);
        }
    }};

    usize next_function{0};
    usize next_global{0};
    while (!probe_made_.empty() && !cancelled()) {
        const auto& kept{gir_.get_functions()};
        for (; next_function < kept.size(); ++next_function) {
            for (const auto segment : kept[next_function]->get_segments()) {
                for (const auto inst : segment->get_instructions()) {
                    if (inst->callee_name) { note(*inst->callee_name, false); }
                    for (const auto& operand : inst->operands) { read(operand, false); }
                    if (inst->destination) { read(*inst->destination, false); }
                }
            }
        }
        // A global or a vtable kept code made may point at one a probe made
        const auto& globals{gir_.get_globals()};
        for (; next_global < globals.size(); ++next_global) {
            const auto& global{*globals[next_global]};
            if (probe_made_.contains(global.name)) { continue; }
            if (global.init_value) { read(*global.init_value, false); }
            if (global.const_init) { pending.emplace_back(*global.const_init, false); }
        }
        for (const auto& u : units()) {
            for (const auto& vtable : u.source->dyn_vtables) {
                if (probe_made_.contains(vtable.symbol)) { continue; }
                for (const auto& slot : vtable.slots) { note(slot, false); }
            }
        }
        settle();
        if (queue_.empty()) { break; }
        drain_queue();
    }
}

auto compilation::freeze() -> void {
    ASSERT(!frozen_, "an analysis is frozen once");
    // A layer can't index the `builtin` module's names, so each type it declares is declared now
    if (opts_.index && prelude_unit_ && owns(*units_[*prelude_unit_])) {
        const auto& u{*units_[*prelude_unit_]};
        for (const auto decl : u.uir->root_namespace().decls) {
            const auto& d{u.uir->decl_at(decl)};
            if (d.kind != decl_kind::VALUE || !d.node || !d.value_body) { continue; }
            if (!comp::decls::declared_nominal(u, d)) { continue; }
            DISCARD(comp::decls{*this}.analyze_decl(u, decl, *d.node));
        }
    }
    // Layers can't lay out types made here, so lay out all now; diagnostics are unattributed
    for (usize i{0}; i < nominals_.size(); ++i) {
        const auto& n{*nominals_[i]};
        if (n.state != nominal_state::DECLARED || n.synthesized) { continue; }
        DISCARD(require_fields(*n.owner, n.owner->uir->src_of(n.inst), *n.type));
    }
    DISCARD(declared_names());
    drain_queue();
    settle_probed_calls();
    settle_probe_leftovers();
    // A layer can't analyze a body made here, so a frame still unsplit settles now
    settle_frames();
    finish_indexes();
    DISCARD(diagnostics_.split_off(0));
    DISCARD(warnings_.split_off(0));
    DISCARD(logs_.split_off(0));
    queue_.clear();
    runtime_site_.reset();

    for (const auto fn : instances_) { fn->sealed = true; }
    for (const auto n : nominals_) { n->sealed = true; }
    for (const auto g : generics_) { g->sealed = true; }
    for (auto& [key, matched] : impl_matches_) {
        if (matched) { matched->sealed = true; }
    }
    frozen_ = true;
}

auto compilation::settle_frames() -> void {
    // Settling a frame analyzes its body, which may make more generators
    for (usize settled{0}; settled != generators_.size();) {
        settled = generators_.size();
        std::vector<gsl::not_null<const types::type*>> frames;
        frames.reserve(settled);
        for (const auto& [frame, gen] : generators_) { frames.emplace_back(frame); }
        for (const auto frame : frames) { DISCARD(types::frame_layout(*frame)); }
    }
}

auto compilation::sealed_digest() const -> u64 {
    u64        hash{0xcbf29ce484222325ULL};
    const auto mix{[&](u64 value) { hash = (hash ^ value) * 0x100000001b3ULL; }};
    const auto mix_ptr{[&](const void* at) { mix(reinterpret_cast<uptr>(at)); }};
    const auto mix_text{[&](std::string_view text) { mix(std::hash<std::string_view>{}(text)); }};

    for (const auto size : {units_.size(),
                            instances_.size(),
                            nominals_.size(),
                            generics_.size(),
                            impls_.size(),
                            impl_instances_.size(),
                            memo_.size(),
                            symbols_.size(),
                            allocs_.size(),
                            stand_ins_.size(),
                            gir_.get_functions().size(),
                            gir_.get_globals().size(),
                            ctx_.pool.intern().size()}) {
        mix(size);
    }
    for (const auto& states : decls_) {
        for (const auto& state : states) {
            mix(std::to_underlying(state.status));
            mix(state.has_storage ? 1 : 0);
            mix(state.value ? 1 : 0);
        }
    }
    for (const auto fn : instances_) {
        mix((fn->queued ? 1U : 0U) | (fn->analyzed ? 2U : 0U) | (fn->comptime_only ? 4U : 0U) |
            (fn->depth_reported ? 8U : 0U) | (fn->attributes ? 16U : 0U) |
            (fn->made_at ? 32U : 0U));
        mix_ptr(fn->type.get());
        mix_ptr(fn->return_type.get());
        mix_text(fn->symbol);
    }
    for (const auto n : nominals_) {
        mix(std::to_underlying(n->state));
        mix(n->members.size());
        mix(n->enum_values.size());
        mix(n->captures.size());
        mix(n->declaring_decl ? 1 : 0);
        mix_text(n->name);
        mix_text(n->symbol_prefix);
        mix(n->type->is_resolved() ? 1 : 0);
    }
    for (const auto g : generics_) {
        mix((g->growth.runaway ? 1U : 0U) | (g->value_type ? 2U : 0U) | (g->attributes ? 4U : 0U));
        mix(g->growth.self_made);
        mix(g->value_id);
    }
    for (const auto& [key, applied] : impl_instances_) {
        if (!applied) { continue; }
        mix(applied->members.size());
        mix(applied->defaults.size());
        mix(applied->vtable ? 1 : 0);
    }
    return hash;
}

auto compilation::global_named(std::string_view symbol) const
    -> stdx::option<const gir::global_decl&> {
    for (const auto g : gir_.get_globals()) {
        if (g->name == symbol || g->link_name == symbol) { return *g; }
    }
    if (parent_) { return parent_->global_named(symbol); }
    return stdx::none;
}

auto compilation::member_state(nominal& n, decl_id decl) -> decl_state& {
    if (!n.sealed) { return n.members[decl]; }
    const auto [state, fresh]{sealed_members_.try_emplace({reinterpret_cast<uptr>(&n), decl})};
    if (const auto known{n.members.find(decl)}; fresh && known != n.members.end()) {
        state->second = known->second;
    }
    return state->second;
}

auto compilation::member_state(impl_instance& applied, decl_id decl) -> decl_state& {
    if (!applied.sealed) { return applied.members[decl]; }
    const auto [state,
                fresh]{sealed_members_.try_emplace({reinterpret_cast<uptr>(&applied), decl})};
    if (const auto known{applied.members.find(decl)}; fresh && known != applied.members.end()) {
        state->second = known->second;
    }
    return state->second;
}

auto compilation::growth_of(generic_fn& g) -> generic_growth& {
    if (!g.sealed) { return g.growth; }
    return sealed_growth_.try_emplace(&g, g.growth).first->second;
}

auto compilation::value_id_of(const generic_fn& g) const -> u32 {
    const auto here{sealed_values_.find(&g)};
    return here != sealed_values_.end() ? here->second.id : g.value_id;
}

auto compilation::is_deferred_error(const unit& u, const decl& d) -> bool {
    if (!d.value_body) { return false; }
    const auto& m{*u.uir};
    const auto  body{m.body(d.value_body)};
    if (body.empty() || m.tag_of(body.back()) != tag::yield) { return false; }
    const auto yielded{as_inst(m.data_of(body.back()).un.operand)};
    if (!yielded || m.tag_of(*yielded) != tag::builtin) { return false; }
    // Only the message's literal may come before the call
    const bool    only_literals{std::ranges::all_of(body.first(body.size() - 1), [&](inst_id i) {
        return i == *yielded || m.tag_of(i) == tag::str;
    })};
    record_reader rec{m, m.data_of(*yielded).pl.extra};
    return only_literals &&
           static_cast<syntax::builtin_t>(rec.u32_field()) == syntax::builtin_t::COMPILE_ERROR;
}

auto compilation::deferred_error_message(const unit& u, const decl& d) -> std::string {
    const auto    body{u.uir->body(d.value_body)};
    const auto    call{*as_inst(u.uir->data_of(body.back()).un.operand)};
    record_reader rec{*u.uir, u.uir->data_of(call).pl.extra};
    rec.skip_u32();
    return compile_error_message(*u.uir, rec.refs_field());
}

auto compilation::root_values() -> root_value_map {
    root_value_map values;
    for (const auto& u : units()) {
        if (u.source.get() != prog_.root.get()) { continue; }
        for (const auto decl : u.uir->root_namespace().decls) {
            const auto& state{decls_[u.index][std::to_underlying(decl)]};
            if (state.status != decl_status::RESOLVED || !state.value) { continue; }
            const auto index{[&] -> stdx::option<ip::index> {
                if (const auto g{state.value->as_opt<global_const>()}) { return g->value; }
                return state.value->as_opt<ip::index>().transform([](ip::index i) { return i; });
            }()};
            if (index) {
                values.insert_or_assign(std::string{u.uir->string(u.uir->decl_at(decl).name)},
                                        *index);
            }
        }
    }

    return values;
}

auto compilation::request_body(instance& fn) -> void {
    // A probe analyzes what it reaches itself, except a frame's body, which is laid out once
    if (probing() && checking_bounds_ == 0 && !fn.generator) {
        if (!fn.comptime_only && !body_analyzed(fn)) { probes_.back().reached.emplace_back(&fn); }
        return;
    }
    // A check queues nothing; a body it reached is queued again when real code reaches it
    if (fn.queued || fn.comptime_only || checking_bounds_ > 0) { return; }
    // A sealed function no parent wanted the body of is analyzed here, and noted here
    if (fn.sealed) {
        if (!requested_sealed_.insert(&fn).second) { return; }
    } else {
        fn.queued = true;
    }
    queue_.emplace_back(&fn);
}

auto compilation::reach_again(std::string_view symbol) -> void {
    const auto found{probe_reached_.find(std::string{symbol})};
    if (found != probe_reached_.end()) { request_body(*found->second); }
}

auto compilation::reach_again(const operand& value) -> void {
    if (probe_reached_.empty()) { return; }
    if (const auto fn{value.as_opt<function_ref>()}) { return reach_again(fn->fn->symbol); }
    const auto global{value.as_opt<global_const>()};
    const auto index{value.as_opt<ip::index>()};
    const auto known{global  ? stdx::option<ip::index>{global->value}
                     : index ? stdx::option<ip::index>{*index}
                             : stdx::none};
    if (!known) { return; }
    std::vector<ip::index>            pending{*known};
    ankerl::unordered_dense::set<u32> seen;
    while (!pending.empty()) {
        const auto at{pending.back()};
        pending.pop_back();
        if (constants().is_type(at) || !seen.insert(std::to_underlying(at)).second) { continue; }
        const auto& held{constants().value_at(at)};
        const auto  kind{held.type.transform([](const types::type& t) { return t.get_kind(); })};
        const auto  symbol{held.data.as_opt<std::string>()};
        if (symbol && kind == types::type_kind::FUNCTION) { reach_again(*symbol); }
        if (const auto address{held.data.as_opt<ip::address_value>()}) {
            if (!address->symbol.empty()) { reach_again(address->symbol); }
            pending.insert(pending.end(), address->pointee.begin(), address->pointee.end());
        }
        if (const auto aggregate{held.data.as_opt<ip::aggregate_value>()}) {
            for (const auto element : aggregate->elements) {
                if (element) { pending.emplace_back(*element); }
            }
        }
        if (const auto variant{held.data.as_opt<ip::union_value>()}) {
            pending.insert(pending.end(), variant->payload.begin(), variant->payload.end());
        }
    }
}

auto compilation::settle_comptime_only(instance& fn, const unit& u, const source& use)
    -> result<bool> {
    if (fn.comptime_only) { return true; }
    // An instance a ctor made for an untyped number has no runtime form
    const auto untyped_instance{[&](const nominal& n) {
        return n.creator && std::ranges::any_of(n.creator->bindings, [&](const param_binding& b) {
                   return b.value && constants().is_type(*b.value) &&
                          types::is_comptime_numeric(constants().type_at(*b.value).get_kind());
               });
    }};

    const auto holding{[&](types::type& type) -> result<bool> {
        const auto n{nominal_of(type)};
        if (n && n->state == nominal_state::DECLARED) { TRY(require_fields(u, use, type)); }
        return holds_types(type) || types::is_comptime_numeric(type.get_kind()) ||
               (n && untyped_instance(*n)) ||
               // Nor has a value with a frame that only compile time makes
               comp::generators{*this}.holds_comptime_only(type);
    }};
    bool       only{TRY(holding(*fn.return_type))};
    for (usize i{0}; i < fn.params.size() && !only; ++i) {
        // A type parameter's value is already bound, and `&self` reads through to its type
        auto& param{*fn.params[i]};
        if (!fn.bindings.empty() && param.get_kind() == types::type_kind::TYPE) { continue; }
        const auto pointee{types::pointee_of(param)};
        only = TRY(holding(pointee ? *pointee : param));
    }
    if (!fn.sealed) { fn.comptime_only = only; }
    return only;
}

auto compilation::infer_return(instance& fn, const unit& caller, const source& use)
    -> result<void> {
    if (!fn.infers_return || fn.return_type->get_kind() != types::type_kind::AUTO) { return {}; }
    if (body_analyzed(fn)) {
        return report(caller,
                      use,
                      sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
                      fmt::format("'{}' calls itself with the same arguments, so its return type "
                                  "must be written out instead of inferred",
                                  fn.source_name.empty() ? fn.symbol : fn.source_name));
    }

    const auto analyzed{analyze_body(fn)};
    if (!analyzed) { return stdx::err{analyzed.error()}; }
    return {};
}

namespace {

// Whether a function's own instructions return an untyped literal
[[nodiscard]] auto returns_untyped(const module_t& m, inst_id func) -> bool {
    record_reader     rec{m, m.data_of(func).pl.extra};
    const auto        params{rec.body_field()};
    const auto        ret{rec.body_field()};
    const auto        body{rec.body_field()};
    stdx::option<u32> first;
    for (const auto& part : {params, ret, body}) {
        if (part.empty()) { continue; }
        const auto at{std::to_underlying(part.front())};
        first = first ? std::min(*first, at) : at;
    }

    const auto untyped{[&](ref r) {
        const auto inst{as_inst(r)};
        if (!inst) { return false; }
        auto t{m.tag_of(*inst)};
        if (t == tag::neg) {
            const auto operand{as_inst(m.data_of(*inst).un.operand)};
            if (!operand) { return false; }
            t = m.tag_of(*operand);
        }
        return t == tag::int_value || t == tag::int_lit || t == tag::float_lit;
    }};
    for (u32 i{first.value_or(std::to_underlying(func))}; i < std::to_underlying(func); ++i) {
        const inst_id at{i};
        if (m.tag_of(at) == tag::ret && untyped(m.data_of(at).un.operand)) { return true; }
    }

    return false;
}

} // namespace

auto compilation::infer_peer_return(instance& fn) -> result<void> {
    // A first pass into a function no one emits sees every `return`, dropping what it reports
    gir::function scratch{ctx_.arena,
                          constants(),
                          std::string{},
                          ctx_.get_builtin_resolved_type(types::type_kind::VOID_)};
    std::vector<gsl::not_null<types::type*>> types;
    {
        const auto before{speculate()};
        analyzer   a{*this, *fn.owner, fn, scratch};
        types = a.collect_returns();
        abandon(before);
    }

    if (types.empty()) { return {}; }
    std::vector<sema::peer_operand> peers;
    peers.reserve(types.size());
    for (const auto type : types) { peers.emplace_back<sema::peer_operand>({.type = type}); }
    const auto peer{sema::peer_type(ctx_, peers)};
    if (!peer) { return {}; }
    fn.return_type = &ctx_.default_concrete(**peer);
    return {};
}

auto compilation::analyze_body(instance& fn) -> result<void> {
    PROFILE_FUNCTION();
    // A parent settles the return type of every function it makes, so none is left to infer here
    const bool infers{fn.infers_return && fn.return_type->get_kind() == types::type_kind::AUTO};
    ASSERT(!fn.sealed || !infers, "a sealed function's return type is already inferred");
    if (fn.sealed) {
        if (infers) { return stdx::err{stop::POISON}; }
        analyzed_sealed_.insert(&fn);
    } else {
        fn.analyzed = true;
    }
    open_bodies_.insert(&fn);
    const auto closed{gsl::finally([&] { open_bodies_.erase(&fn); })};
    // A closure that borrows compile-time memory runs only there, so it has no runtime body
    if (!fn.comptime_env.empty()) { return {}; }

    // A comptime parameter bound to an untyped value may be what a `return` hands back
    const auto binds_untyped{std::ranges::any_of(fn.bindings, [&](const param_binding& b) {
        if (!b.value || constants().is_type(*b.value)) { return false; }
        const auto type{constants().value_at(*b.value).type};
        return type && types::is_comptime_numeric(type->get_kind());
    })};
    if (fn.infers_return && fn.return_type->get_kind() == types::type_kind::AUTO &&
        (binds_untyped || returns_untyped(*fn.owner->uir, fn.func))) {
        TRY(infer_peer_return(fn));
    }

    // A probe's bodies go into a module nothing keeps, and real code analyzes them again
    stdx::option<gir::module_t> unkept;
    if (probing() && !fn.generator) {
        unkept.emplace(*fn.owner->source, arena_, constants());
        probes_.back().analyzed.emplace_back(&fn);
    }
    auto& emitted{unkept ? *unkept : gir_};

    const auto variadic{fn.type->get_data().as_opt<types::function>().transform(
        [](const types::function& sig) { return sig.is_variadic; })};
    auto&      gir_fn{emitted.add_function(
        fn.symbol, *TRY(gir_type(fn)), false, false, variadic.value_or(false), fn.linkage)};
    if (const auto sig{fn.type->get_data().as_opt<types::function>()}) {
        gir_fn.set_calling_conv(sig->conv);
    }

    gir_fn.set_weak(fn.weak);
    if (const auto& d{fn.owner->uir->decl_at(fn.decl)}; d.link_name.len != 0) {
        gir_fn.set_link_name(std::string{fn.owner->uir->string(d.link_name)});
    }
    if (!fn.source_name.empty()) { gir_fn.set_source_name(fn.source_name); }
    gir_fn.set_qualified_name(qualified_name(fn));
    gir_fn.set_source_file(fn.owner->source->path.string());
    const auto at{location_of(*fn.owner, fn.owner->uir->src_of(fn.func)).one_based()};
    gir_fn.set_location(static_cast<u32>(at.line), static_cast<u32>(at.column));
    if (fn.generator) { return comp::generators{*this}.analyze_generator(fn, gir_fn); }
    const auto pattern{fn.return_type->get_data().as_opt<types::ctor_pattern>()};
    analyzer   a{*this, *fn.owner, fn, gir_fn};
    const auto analyzed{a.analyze_function()};
    if (pattern && analyzed && fn.return_type->get_kind() != types::type_kind::AUTO) {
        if (const auto why{
                comp::generics{*this}.ctor_pattern_mismatch(*pattern, *fn.return_type)}) {
            return report(*fn.owner,
                          fn.owner->uir->src_of(fn.func),
                          sema::error::RETURN_TYPE_MISMATCH,
                          fmt::format("'{}' returns '{}', which doesn't match '{}' ({})",
                                      fn.source_name.empty() ? fn.symbol : fn.source_name,
                                      ctx_.type_display_name(*fn.return_type),
                                      pattern->display,
                                      *why));
        }
    }
    if (fn.infers_return && !fn.sealed) {
        const auto span{ctx_.pool.get_many_unsafe(fn.params.size())};
        for (usize i{0}; i < fn.params.size(); ++i) { span[i] = fn.params[i]; }
        const auto& sig{fn.type->get_data().as<types::function>()};
        fn.type = &ctx_.get_function(span, *fn.return_type, sig.is_variadic, sig.conv, false);
        if (fn.env) { fn.type = &with_environment(*fn.type, *fn.env->type); }
        gir_fn.set_type(*TRY(gir_type(fn)));
    }

    if (!analyzed) { return stdx::err{analyzed.error()}; }
    return {};
}

auto compilation::report(const unit&                          u,
                         const source&                        src,
                         sema::error                          code,
                         std::string                          message,
                         const stdx::option<diagnostic_note>& note,
                         std::vector<diagnostic_fix>          fixes) -> stdx::err<stop> {
    std::vector<diagnostic_note> notes;
    if (note) { notes.emplace_back(*note); }
    return report_noted(u, src, code, std::move(message), std::move(notes), std::move(fixes));
}

auto compilation::report_noted(const unit&                  u,
                               const source&                src,
                               sema::error                  code,
                               std::string                  message,
                               std::vector<diagnostic_note> notes,
                               std::vector<diagnostic_fix>  fixes) -> stdx::err<stop> {
    auto        span{span_of(u, src)};
    const auto* origin{u.source.get()};
    ++reports_;
    if (code == sema::error::COMPILE_ERROR_REACHED) { ++compile_errors_reached_; }

    // The entry code's `@compileError` is the program's mistake, so it points at `main`
    if (code == sema::error::COMPILE_ERROR_REACHED && u.source->is_start && !is_root(u)) {
        if (const auto main{user_main_decl()}) {
            message = fmt::format(
                "{} (required by {}:{})", message, u.source->path.generic_string(), span.start);
            span   = span_of(root_unit(), source{*main->node});
            origin = root_unit().source.get();
            // A fix edits the text it was written for, which isn't `main`'s
            fixes.clear();
        }
    }

    // A body run at compile time and analyzed for runtime reports its errors once
    const bool repeated{std::ranges::any_of(diagnostics_, [&](const sema::diagnostic& seen) {
        return seen.get_error() == code && seen.get_message() == message &&
               seen.get_span() == span && seen.origin().get() == origin;
    })};
    if (repeated) { return stdx::err{stop::POISON}; }

    sema::diagnostic d{std::move(message), code, span};
    d.set_origin(*origin);
    for (auto& note : notes) { d.with_note(std::move(note.text), std::move(note.at)); }
    for (auto& fix : fixes) {
        d.with_fix(std::move(fix.title), std::move(fix.edits), fix.applicability);
    }
    if (origin_hint_ && code == sema::error::TYPE_MISMATCH &&
        origin_hint_->origin.get() == origin && origin_hint_->span == span) {
        d.with_note(origin_hint_->note.text, origin_hint_->note.at);
    }
    add_call_notes(d);
    diagnostics_.emplace_back(std::move(d));
    return stdx::err{stop::POISON};
}

auto compilation::report_lowered(const unit& u, sema::diagnostic d) -> void {
    const auto* origin{u.source.get()};
    const bool  repeated{std::ranges::any_of(diagnostics_, [&](const sema::diagnostic& seen) {
        return seen.get_error() == d.get_error() && seen.get_message() == d.get_message() &&
               seen.get_span() == d.get_span() && seen.origin().get() == origin;
    })};
    if (repeated) { return; }

    ++reports_;
    d.set_origin(*origin);
    diagnostics_.emplace_back(std::move(d));
}

auto compilation::is_root(const unit& u) const noexcept -> bool {
    return u.source.get() == prog_.root.get();
}

auto compilation::share_program(const unit& a, const unit& b) -> bool {
    if (prog_.roots.size() < 2 || a.index == b.index) { return true; }
    if (!root_reach_) {
        ankerl::unordered_dense::map<const mod::module_t*, u32> by_source;
        for (const auto& u : units()) { by_source.emplace(u.source.get(), u.index); }

        auto& reach{root_reach_.emplace(units_.size())};
        for (u32 root{0}; root < prog_.roots.size(); ++root) {
            const auto start{by_source.find(prog_.roots[root].get())};
            if (start == by_source.end()) { continue; }
            std::vector<u32> pending{start->second};
            reach[start->second].emplace_back(root);
            while (!pending.empty()) {
                const auto& u{*units_[pending.back()]};
                pending.pop_back();
                for (const auto& import : u.uir->imports()) {
                    if (!import.path) { continue; }
                    const auto loaded{ctx_.modules.find_file_module(*import.path)};
                    const auto next{loaded ? by_source.find(loaded.get()) : by_source.end()};
                    if (next == by_source.end() || next->second >= reach.size()) { continue; }
                    auto& roots{reach[next->second]};
                    if (!roots.empty() && roots.back() == root) { continue; }
                    roots.emplace_back(root);
                    pending.emplace_back(next->second);
                }
            }
        }
    }

    // A unit no root imports, like the `builtin` module or a math kernel, is in every program
    const auto& reach{*root_reach_};
    if (a.index >= reach.size() || b.index >= reach.size()) { return true; }
    const auto& first{reach[a.index]};
    const auto& second{reach[b.index]};
    if (first.empty() || second.empty()) { return true; }
    usize i{0};
    usize j{0};
    while (i < first.size() && j < second.size()) {
        if (first[i] == second[j]) { return true; }
        first[i] < second[j] ? ++i : ++j;
    }
    return false;
}

auto compilation::mark_root_items() -> void {
    ankerl::unordered_dense::set<std::string_view> root_fns;
    for (const auto fn : instances_) {
        if (is_root(*fn->owner)) { root_fns.insert(fn->symbol); }
    }

    gir_.mark_import_boundary(
        [&](const gir::function& fn) { return root_fns.contains(fn.get_name()); },
        [&](const gir::global_decl& g) { return root_globals_.contains(g.name); });
}

auto compilation::qualified_name(const instance& fn) -> std::string {
    const auto& owner{*fn.owner};
    const auto  path{owner.source->path};
    // The compiler's own module has no file to be named after
    const auto module{path.has_stem() && path.string() != "<builtin>"
                          ? path_utils::module_name(path)
                          : std::string{"builtin"}};
    const auto name{fn.source_name.empty()
                        ? std::string{owner.uir->string(owner.uir->decl_at(fn.decl).name)}
                        : fn.source_name};
    if (fn.scope) { return fmt::format("{}.{}.{}", module, fn.scope->name, name); }
    return fmt::format("{}.{}", module, name);
}

auto compilation::callee_name(const instance& fn) -> std::string_view {
    if (!fn.local_name.empty()) { return fn.local_name; }
    const auto& owner{*fn.owner};
    const auto  name{fn.source_name.empty()
                         ? std::string{owner.uir->string(owner.uir->decl_at(fn.decl).name)}
                         : fn.source_name};
    if (!fn.scope) { return lasting_name(name); }
    return lasting_name(fmt::format("{}.{}", fn.scope->name, name));
}

auto compilation::function_named(std::string_view symbol) -> stdx::option<instance&> {
    for (const auto fn : instances_) {
        if (fn->symbol == symbol) { return *fn; }
    }

    return stdx::none;
}

auto compilation::local_constant_global(ip::index value, types::type& type) -> std::string_view {
    if (const auto held{local_constant_globals_.find(value)};
        held != local_constant_globals_.end()) {
        return held->second;
    }
    auto  name{literal_global_name("local_const")};
    auto& global{gir_.add_global(name, type, true, stdx::none, gir::linkage::INTERNAL)};
    global.const_init.emplace(value);
    return local_constant_globals_.emplace(value, std::move(name)).first->second;
}

auto compilation::suppressed(const unit& u, source_location at, sema::error code) -> bool {
    auto held{suppressions_.find(u.source.get())};
    if (held == suppressions_.end()) {
        held =
            suppressions_
                .emplace(u.source.get(), sema::suppressions::of(std::string_view{u.source->source}))
                .first;
    }
    return held->second.suppresses(at.line, code);
}

auto compilation::report_deprecated(const unit& u, const source& src, std::string message) -> void {
    const auto level{ctx_.warnings.of(sema::error::DEPRECATED_USE)};
    if (level == sema::warning_level::ALLOW) { return; }
    const auto at{location_of(u, src)};
    if (suppressed(u, at, sema::error::DEPRECATED_USE)) { return; }
    if (!ctx_.reported_deprecations
             .insert(fmt::format("{}:{}:{}", u.source->path.string(), at.line, at.column))
             .second) {
        return;
    }

    if (level == sema::warning_level::DENY) {
        DISCARD(report(u, src, sema::error::DEPRECATED_USE, std::move(message)));
        return;
    }

    sema::diagnostic warning{std::move(message), sema::error::DEPRECATED_USE, span_of(u, src)};
    warning.set_origin(*u.source);
    warning.set_level(diagnostic_level::WARNING);
    warnings_.emplace_back(std::move(warning));
}

auto compilation::report_unused() -> void {
    PROFILE_FUNCTION();
    const auto unused{ctx_.warnings.of(sema::error::UNUSED_DECLARATION)};
    const auto unused_mut{ctx_.warnings.of(sema::error::UNUSED_MUT)};
    if (unused == sema::warning_level::ALLOW && unused_mut == sema::warning_level::ALLOW) {
        return;
    }

    for (usize i{inherited_units_}; i < units_.size(); ++i) {
        const auto& u{*units_[i]};
        const auto& m{*u.source};
        const bool  rooted{std::ranges::any_of(
            prog_.roots, [&](const auto& root) { return root.get() == u.source.get(); })};
        // A library's unused names are for whoever has it open, not every program that imports it
        const bool left{sema::in_library(ctx_.modules, m.path) &&
                        (!rooted || ctx_.defers_library_unused)};
        if (left || (prelude_unit_ && u.index == *prelude_unit_)) { continue; }

        // Start reads the entry points by name
        std::vector<std::string_view> read_by_start;
        if (u.source.get() == root_unit().source.get()) {
            read_by_start = {ctx_.user_main_name, "test_runner"};
        }
        for (auto& [d, named] : sema::unused_reports(m, read_by_start)) {
            const auto level{ctx_.warnings.of(d.get_error())};
            if (level == sema::warning_level::ALLOW) { continue; }
            if (level == sema::warning_level::DENY) {
                diagnostics_.emplace_back(std::move(d));
                continue;
            }
            const auto key{fmt::format("{}:{}:{}:{}",
                                       m.path.string(),
                                       named.start.line,
                                       named.start.column,
                                       static_cast<u32>(d.get_error()))};
            if (!ctx_.reported_warnings.insert(key).second) { continue; }
            d.set_level(diagnostic_level::WARNING);
            warnings_.emplace_back(std::move(d));
        }
    }
}

auto compilation::report_hidden_modules() -> void {
    PROFILE_FUNCTION();
    if (ctx_.warnings.of(sema::error::HIDDEN_MODULE) == sema::warning_level::ALLOW) { return; }
    for (usize i{inherited_units_}; i < units_.size(); ++i) {
        const auto& u{*units_[i]};
        if (sema::in_library(ctx_.modules, u.source->path)) { continue; }
        for (const auto& import : u.uir->imports()) {
            if (!import.is_library ||
                !ctx_.modules.hidden_module(import.spec, u.source->parent_path)) {
                continue;
            }
            const std::string_view given{import.spec == mod::PACKAGE_IMPORT
                                             ? "the root of this file's package"
                                             : "the library of that name"};
            report_warning(u,
                           source{import.node},
                           sema::error::HIDDEN_MODULE,
                           fmt::format("'{0}' is {1}, not the folder beside this file; import "
                                       "\"{0}/{2}\" to name the folder's module",
                                       import.spec,
                                       given,
                                       path_utils::DIRECTORY_MODULE));
        }
    }
}

auto compilation::finish_checks(late_checks outer) -> void {
    comp::region_slots{*this}.check_given_functions();
    comp::races{*this}.check();
    given_functions_ = std::move(outer.given);
    crossings_       = std::move(outer.crossings);
}

auto compilation::report_borrow(const unit&                  u,
                                const source&                src,
                                sema::error                  code,
                                std::string                  message,
                                std::vector<diagnostic_note> notes,
                                std::vector<diagnostic_fix>  fixes) -> void {
    // Each instance of a generic finds the same mistake, and may word it by its own types
    const auto span{span_of(u, src)};
    if (std::ranges::any_of(diagnostics_, [&](const sema::diagnostic& seen) {
            return seen.get_error() == code && seen.get_span() == span &&
                   seen.origin().get() == u.source.get();
        })) {
        return;
    }
    DISCARD(report_noted(u, src, code, std::move(message), std::move(notes), std::move(fixes)));
}

auto compilation::report_warning(const unit&                  u,
                                 const source&                src,
                                 sema::error                  code,
                                 std::string                  message,
                                 std::vector<diagnostic_note> notes,
                                 std::vector<diagnostic_fix>  fixes) -> void {
    const auto level{ctx_.warnings.of(code)};
    if (level == sema::warning_level::ALLOW) { return; }
    const auto at{location_of(u, src)};
    if (suppressed(u, at, code)) { return; }
    if (level == sema::warning_level::DENY) {
        const auto note{notes.empty() ? stdx::none
                                      : stdx::option<diagnostic_note>{std::move(notes.front())}};
        DISCARD(report(u, src, code, std::move(message), note, std::move(fixes)));
        return;
    }
    if (!ctx_.reported_warnings
             .insert(fmt::format("{}:{}:{}:{}",
                                 u.source->path.string(),
                                 at.line,
                                 at.column,
                                 static_cast<u32>(code)))
             .second) {
        return;
    }

    sema::diagnostic warning{std::move(message), code, span_of(u, src)};
    warning.set_origin(*u.source);
    for (auto& note : notes) { warning.with_note(std::move(note.text), std::move(note.at)); }
    for (auto& fix : fixes) {
        warning.with_fix(std::move(fix.title), std::move(fix.edits), fix.applicability);
    }
    warning.set_level(diagnostic_level::WARNING);
    warnings_.emplace_back(std::move(warning));
}

auto compilation::report_log(const unit& u, const source& src, std::string message) -> void {
    const auto span{span_of(u, src)};
    const bool repeated{std::ranges::any_of(logs_, [&](const sema::diagnostic& seen) {
        return seen.get_message() == message && seen.get_span() == span &&
               seen.origin().get() == u.source.get();
    })};
    if (repeated) { return; }

    sema::diagnostic log{std::move(message), sema::error::COMPILE_LOG, span};
    log.set_origin(*u.source);
    log.set_level(diagnostic_level::INFO);
    logs_.emplace_back(std::move(log));
}

auto compilation::location_of(const unit& u, const source& src) -> source_location {
    return src.visit([&](const auto& id) { return u.source->ast.location_of(id); });
}

auto compilation::span_of(const unit& u, const source& src) -> source_span {
    return src.visit([&](const auto& id) {
        return source_span{u.source->ast.location_of(id), u.source->ast.end_location_of(id)};
    });
}

} // namespace ghoti::sema::analysis

namespace ghoti::sema {

auto analyze(context& ctx, const program& prog, const analyze_options& opts) -> outcome {
    PROFILE_FUNCTION();
    analysis::compilation comp{ctx, prog, opts};
    return comp.run();
}

struct layer::state {
    sema::context&                            ctx;
    layer_input                               input;
    program                                   prog;
    stdx::nullable_box<analysis::compilation> comp{};
    stdx::option<outcome>                     result{};

    state(sema::context& c, layer_input in)
        : ctx{c}, input{std::move(in)}, prog{.root    = input.roots.front(),
                                             .modules = input.modules,
                                             .roots   = input.roots,
                                             .revised = input.revised} {}
};

layer::layer(sema::context&             ctx,
             layer_input                input,
             const analyze_options&     opts,
             stdx::option<const layer&> parent)
    : state_{stdx::make_box<state>(ctx, std::move(input))} {
    PROFILE_FUNCTION();
    auto& s{*state_};
    s.comp = parent ? stdx::make_nullable_box<analysis::compilation>(
                          ctx, s.prog, opts, *parent->state_->comp)
                    : stdx::make_nullable_box<analysis::compilation>(ctx, s.prog, opts);
    s.result.emplace(s.comp->run(true));
}

layer::~layer()                                   = default;
layer::layer(layer&&) noexcept                    = default;
auto layer::operator=(layer&&) noexcept -> layer& = default;

auto layer::result() noexcept -> outcome& { return *state_->result; }

auto layer::comptime_read() const noexcept -> const comptime_reads& {
    return state_->comp->comptime_read();
}

auto layer::modules() noexcept -> gsl::span<astgen::lowered_module> {
    return state_->input.modules;
}

auto layer::freeze() -> void {
    ASSERT(!state_->result->cancelled,
           "a cancelled analysis is incomplete, so nothing builds on it");
    state_->comp->freeze();
    state_->ctx.freeze();
}

auto layer::is_frozen() const noexcept -> bool { return state_->comp->is_frozen(); }

auto layer::digest() const -> u64 { return state_->comp->sealed_digest(); }

} // namespace ghoti::sema
