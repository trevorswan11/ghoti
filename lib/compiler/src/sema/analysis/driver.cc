#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/base.h>
#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/pointers>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/statement.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/module.hh"
#include "compiler/gir/verifier.hh"
#include "compiler/ip/index.hh"
#include "compiler/module/stdlib.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/cfg_evaluator.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/peer_type.hh"
#include "compiler/sema/sema.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/syntax/builtins.hh"
#include "support/diagnostic.hh"
#include "support/float_math.hh"

namespace ghoti::sema::analysis {

namespace {

// How deep compile-time calls may nest until `@setEvalRecursionLimit` changes it
constexpr usize DEFAULT_RECURSION_LIMIT{256};

} // namespace

compilation::compilation(sema::context& ctx, const program& prog, const analyze_options& opts)
    : ctx_{ctx}, prog_{prog}, opts_{opts}, gir_{*prog.root, ctx.arena, ctx.pool.intern()},
      ptr_bits_{codegen::target_facts::resolve(ctx.target_opts.triple_str).ptr_bits},
      limits_{.recursion = DEFAULT_RECURSION_LIMIT, .unroll = ctx.eval_unroll_limit},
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

auto compilation::add_unit(mod::module_t& source, const module_t& uir) -> const unit& {
    const auto u{arena_.make<unit>(
        unit{.source = &source, .uir = &uir, .index = static_cast<u32>(units_.size())})};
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
            return analyze_decl(u, decl, *u.uir->decl_at(decl).node);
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
            if (!late_units_from_) { late_units_from_ = static_cast<u32>(units_.size()); }
            add_unit(*lowered->source, lowered->result.uir);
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
        const auto value{TRY(analyze_decl(u, decl, *u.uir->decl_at(decl).node))};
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
            if (d.owner || (d.has(decl_flags::WEAK) && !is_root(u))) { continue; }
            const auto value{TRY(analyze_decl(u, candidate.decl, *d.node))};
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
    -> result<gsl::not_null<sema::type*>> {
    const auto value{TRY(prelude_decl(name, user, use))};
    const auto index{value.as_opt<ip::index>()};
    ASSERT(index && constants().is_type(*index), "the `builtin` module's named types are types");

    auto& type{constants().type_at(*index)};
    TRY(require_fields(user, use, type));
    return &type;
}

auto compilation::run() -> outcome {
    PROFILE_FUNCTION();
    analyze_roots();
    drain_queue();
    check_bounded_generics();
    if (cancelled()) {
        return outcome{.gir = stdx::none, .diagnostics = sema::diagnostics{}, .cancelled = true};
    }
    check_main_visibility();
    check_call_modifiers();
    apply_exports();

    // Logs print with the warnings, in the order they were reached
    for (auto& log : logs_) { warnings_.emplace_back(std::move(log)); }
    outcome out{
        .gir         = stdx::none,
        .diagnostics = sema::diagnostics{},
        .warnings    = std::move(warnings_),
        .root_values = root_values(),
    };
    if (!diagnostics_.empty()) {
        out.diagnostics = std::move(diagnostics_);
        return out;
    }

    mark_root_items();
#if defined(GHOTI_DEBUG) || defined(GHOTI_FUZZ)
    // Sema builds well-formed GIR by construction, so a violation is a compiler bug. A module
    // already in error, which only lenient analysis lets through, poisons what reads it instead
    const bool sound{std::ranges::all_of(units(), [](const unit& u) { return u.source->is_ok(); })};
    if (const auto found{sound ? gir::verify(gir_) : std::vector<gir::violation>{}};
        !found.empty()) {
        fmt::print(std::cerr, "GIR verifier:\n{}", gir::format_violations(found));
        std::abort();
    }
#endif
    out.gir.emplace(std::move(gir_));
    return out;
}

auto compilation::analyze_roots() -> void {
    // Every impl is known before anything looks a member up
    for (const auto& u : units()) {
        for (const auto decl : u.uir->root_namespace().decls) {
            if (u.uir->decl_at(decl).kind == decl_kind::IMPL) { register_impl(u, decl); }
        }
    }
    check_impl_coherence();

    // By index, since an analysis can add the math kernels' units, which are analyzed on demand
    const auto roots{units_.size()};
    const auto tested{ctx_.testing ? test_units() : std::vector<bool>(roots, false)};
    for (usize i{0}; i < roots; ++i) {
        const auto& u{*units_[i]};
        if (prelude_unit_ && u.index == *prelude_unit_) { continue; }
        // A module an earlier analysis checked is analyzed only where something reaches it
        const bool checked{opts_.check_all && !opts_.checked_before.contains(u.source.get())};
        for (const auto decl : u.uir->root_namespace().decls) {
            const auto& d{u.uir->decl_at(decl)};
            switch (d.kind) {
            case decl_kind::VALUE: {
                // A declaration that is only `@compileError(...)` reports where it is used
                if (is_deferred_error(u, d) || (!checked && !is_lazy_root(u, d))) { break; }

                const auto value{analyze_decl(u, decl, *d.node)};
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
                if (const auto g{value->as_opt<generic_ref>()}) { note_bounded_generic(*g->fn); }
                if (const auto type{declared_type(u, d.value_body, *value)}) {
                    analyze_members(u, *type);
                }

                break;
            }
            case decl_kind::IMPORT: break;
            case decl_kind::TEST:
                if (ctx_.testing && (tested[u.index] || (opts_.test_all && checked))) {
                    analyze_test(u, decl);
                }
                break;
            case decl_kind::IMPL:
                if (checked) { analyze_impl_roots(u, decl); }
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
    if (ctx_.testing || !start_unit() || root_unit().source->is_start) { return; }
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
        if (fn->analyzed) { continue; }
        // A signature holding types, known once its fields are, leaves no runtime body
        const auto& d{fn->owner->uir->decl_at(fn->decl)};
        if (d.node) {
            const auto settled{settle_comptime_only(*fn, *fn->owner, source{*d.node})};
            if (!settled || *settled) { continue; }
        }
        DISCARD(analyze_body(*fn));
    }
}

auto compilation::is_deferred_error(const unit& u, const decl& d) const -> bool {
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

auto compilation::deferred_error_message(const unit& u, const decl& d) const -> std::string {
    const auto    body{u.uir->body(d.value_body)};
    const auto    call{*as_inst(u.uir->data_of(body.back()).un.operand)};
    record_reader rec{*u.uir, u.uir->data_of(call).pl.extra};
    rec.skip_u32();
    return compile_error_message(*u.uir, rec.refs_field());
}

auto compilation::root_values() -> ankerl::unordered_dense::map<std::string, ip::index> {
    ankerl::unordered_dense::map<std::string, ip::index> values;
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
    // A check queues nothing; a body it reached is queued again when real code reaches it
    if (fn.queued || fn.comptime_only || checking_bounds_ > 0) { return; }
    fn.queued = true;
    queue_.emplace_back(&fn);
}

auto compilation::settle_comptime_only(instance& fn, const unit& u, const source& use)
    -> result<bool> {
    if (fn.comptime_only) { return true; }
    // An instance a ctor made for an untyped number has no runtime form
    const auto untyped_instance{[&](const nominal& n) {
        return n.creator && std::ranges::any_of(n.creator->bindings, [&](const param_binding& b) {
                   return b.value && constants().is_type(*b.value) &&
                          sema::is_comptime_numeric(constants().type_at(*b.value).get_kind());
               });
    }};
    const auto holding{[&](sema::type& type) -> result<bool> {
        const auto n{nominal_of(type)};
        if (n && n->state == nominal_state::DECLARED) { TRY(require_fields(u, use, type)); }
        return holds_types(type) || sema::is_comptime_numeric(type.get_kind()) ||
               (n && untyped_instance(*n));
    }};
    fn.comptime_only = TRY(holding(*fn.return_type));
    for (usize i{0}; i < fn.params.size() && !fn.comptime_only; ++i) {
        // A type parameter's value is already bound, and `&self` reads through to its type
        auto& param{*fn.params[i]};
        if (!fn.bindings.empty() && param.get_kind() == sema::type_kind::TYPE) { continue; }
        const auto pointee{sema::pointee_of(param)};
        fn.comptime_only = TRY(holding(pointee ? *pointee : param));
    }
    return fn.comptime_only;
}

auto compilation::infer_return(instance& fn, const unit& caller, const source& use)
    -> result<void> {
    if (!fn.infers_return || fn.return_type->get_kind() != sema::type_kind::AUTO) { return {}; }
    if (fn.analyzed) {
        return report(caller,
                      use,
                      sema::error::COMPTIME_RECURSION_LIMIT_EXCEEDED,
                      fmt::format("'{}' calls itself with the same arguments, so its return type "
                                  "must be written out instead of inferred",
                                  fn.source_name));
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
                          ctx_.get_builtin_resolved_type(sema::type_kind::VOID_)};
    std::vector<gsl::not_null<sema::type*>> types;
    {
        const auto before{speculate()};
        analyzer   a{*this, *fn.owner, fn, scratch};
        types = a.collect_returns();
        abandon(before);
    }

    if (types.empty()) { return {}; }
    std::vector<sema::peer_operand> peers;
    for (const auto type : types) { peers.emplace_back<sema::peer_operand>({.type = type}); }
    const auto peer{sema::peer_type(ctx_, peers)};
    if (!peer) { return {}; }
    fn.return_type = &ctx_.default_concrete(**peer);
    return {};
}

auto compilation::analyze_body(instance& fn) -> result<void> {
    PROFILE_FUNCTION();
    fn.analyzed = true;
    // A comptime parameter bound to an untyped value may be what a `return` hands back
    const auto binds_untyped{std::ranges::any_of(fn.bindings, [&](const param_binding& b) {
        if (!b.value || constants().is_type(*b.value)) { return false; }
        const auto type{constants().value_at(*b.value).type};
        return type && sema::is_comptime_numeric(type->get_kind());
    })};
    if (fn.infers_return && fn.return_type->get_kind() == sema::type_kind::AUTO &&
        (binds_untyped || returns_untyped(*fn.owner->uir, fn.func))) {
        TRY(infer_peer_return(fn));
    }

    const auto variadic{fn.type->get_data().as_opt<sema::types::function>().transform(
        [](const sema::types::function& sig) { return sig.is_variadic; })};
    auto&      gir_fn{
        gir_.add_function(fn.symbol, *fn.type, false, false, variadic.value_or(false), fn.linkage)};
    if (const auto sig{fn.type->get_data().as_opt<sema::types::function>()}) {
        gir_fn.set_calling_conv(sig->conv);
    }

    gir_fn.set_weak(fn.weak);
    if (const auto& d{fn.owner->uir->decl_at(fn.decl)}; d.link_name.len != 0) {
        gir_fn.set_link_name(std::string{fn.owner->uir->string(d.link_name)});
    }
    if (!fn.source_name.empty()) { gir_fn.set_source_name(fn.source_name); }
    gir_fn.set_qualified_name(qualified_name(fn));
    const auto pattern{fn.return_type->get_data().as_opt<sema::types::ctor_pattern>()};
    analyzer   a{*this, *fn.owner, fn, gir_fn};
    const auto analyzed{a.analyze_function()};
    if (pattern && analyzed && fn.return_type->get_kind() != sema::type_kind::AUTO) {
        if (const auto why{ctor_pattern_mismatch(*pattern, *fn.return_type)}) {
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
    if (fn.infers_return) {
        auto span{ctx_.pool.get_many_unsafe(fn.params.size())};
        for (usize i{0}; i < fn.params.size(); ++i) { span[i] = fn.params[i]; }
        const auto conv{fn.type->get_data().as<sema::types::function>().conv};
        fn.type = &ctx_.get_function(span, *fn.return_type, false, conv, false);
        if (fn.env) { fn.type = &with_environment(*fn.type, *fn.env->type); }
        gir_fn.set_type(*fn.type);
    }

    if (!analyzed) { return stdx::err{analyzed.error()}; }
    return {};
}

auto compilation::report(const unit&                          u,
                         const source&                        src,
                         sema::error                          code,
                         std::string                          message,
                         const stdx::option<diagnostic_note>& note) -> stdx::err<stop> {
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
    if (note) { d.with_note(note->text, note->at); }
    if (origin_hint_ && code == sema::error::TYPE_MISMATCH &&
        origin_hint_->origin.get() == origin && origin_hint_->span == span) {
        d.with_note(origin_hint_->note.text, origin_hint_->note.at);
    }
    add_call_notes(d);
    diagnostics_.emplace_back(std::move(d));
    return stdx::err{stop::POISON};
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

auto compilation::qualified_name(const instance& fn) const -> std::string {
    const auto& owner{*fn.owner};
    const auto  path{owner.source->path};
    // The compiler's own module has no file to be named after
    const auto module{path.has_stem() && path.string() != "<builtin>" ? path.stem().string()
                                                                      : std::string{"builtin"}};
    const auto name{fn.source_name.empty()
                        ? std::string{owner.uir->string(owner.uir->decl_at(fn.decl).name)}
                        : fn.source_name};
    if (fn.scope) { return fmt::format("{}.{}.{}", module, fn.scope->name, name); }
    return fmt::format("{}.{}", module, name);
}

auto compilation::callee_name(const instance& fn) -> std::string_view {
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

auto compilation::report_deprecated(const unit& u, const source& src, std::string message) -> void {
    if (ctx_.deprecated_policy == sema::deprecation_policy::ALLOW) { return; }
    const auto at{location_of(u, src)};
    if (!ctx_.reported_deprecations
             .insert(fmt::format("{}:{}:{}", u.source->path.string(), at.line, at.column))
             .second) {
        return;
    }

    if (ctx_.deprecated_policy == sema::deprecation_policy::DENY) {
        DISCARD(report(u, src, sema::error::DEPRECATED_USE, std::move(message)));
        return;
    }

    sema::diagnostic warning{std::move(message), sema::error::DEPRECATED_USE, span_of(u, src)};
    warning.set_origin(*u.source);
    warning.set_level(diagnostic_level::WARNING);
    warnings_.emplace_back(std::move(warning));
}

auto compilation::report_warning(const unit&   u,
                                 const source& src,
                                 sema::error   code,
                                 std::string   message) -> void {
    const auto at{location_of(u, src)};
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

auto compilation::location_of(const unit& u, const source& src) const -> source_location {
    return src.visit([&](const auto& id) { return u.source->ast.location_of(id); });
}

auto compilation::span_of(const unit& u, const source& src) const -> source_span {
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

} // namespace ghoti::sema
