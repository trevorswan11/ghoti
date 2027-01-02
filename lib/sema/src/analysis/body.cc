#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "arith.hh"
#include "asm.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/statement.hh"
#include "attributes.hh"
#include "callables.hh"
#include "calls.hh"
#include "concat.hh"
#include "default_args.hh"
#include "drops.hh"
#include "dyn.hh"
#include "entry.hh"
#include "generators.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "impls.hh"
#include "index.hh"
#include "init.hh"
#include "iteration.hh"
#include "match.hh"
#include "math.hh"
#include "module/sema/error.hh"
#include "module/sema/side_tables.hh"
#include "modules.hh"
#include "region_slots.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "syntax/builtins.hh"
#include "synthesized.hh"
#include "types.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/type.hh"
#include "unwrap.hh"

namespace ghoti::sema::analysis {

namespace {

// Whether the region an instruction names is its own borrow's, not given to a named type
[[nodiscard]] constexpr auto is_borrowing_type(tag t) noexcept -> bool {
    return t == tag::ref_type || t == tag::slice_type || t == tag::slice_type_aligned ||
           t == tag::dyn_type || t == tag::fn_type || t == tag::param;
}

// The type a well-known type operand denotes, none for one Sema doesn't implement yet
[[nodiscard]] auto well_known_type(sema::context& ctx, well_known w) -> stdx::option<types::type&> {
    const auto c_type{[&](std::string_view name) -> stdx::option<types::type&> {
        const auto found{ctx.c_types.find(name)};
        if (found == ctx.c_types.end()) { return stdx::none; }
        return *found->second;
    }};

    const auto builtin{[&](types::type_kind kind) -> stdx::option<types::type&> {
        return ctx.get_builtin_resolved_type(kind);
    }};

    switch (w) {
    case well_known::c_char_type:         return c_type("c_char");
    case well_known::c_short_type:        return c_type("c_short");
    case well_known::c_ushort_type:       return c_type("c_ushort");
    case well_known::c_int_type:          return c_type("c_int");
    case well_known::c_uint_type:         return c_type("c_uint");
    case well_known::c_long_type:         return c_type("c_long");
    case well_known::c_ulong_type:        return c_type("c_ulong");
    case well_known::c_longlong_type:     return c_type("c_longlong");
    case well_known::c_ulonglong_type:    return c_type("c_ulonglong");
    case well_known::c_longdouble_type:   return c_type("c_longdouble");
    case well_known::u8_type:             return ctx.get_int(8, false);
    case well_known::i8_type:             return ctx.get_int(8, true);
    case well_known::u16_type:            return ctx.get_int(16, false);
    case well_known::i16_type:            return ctx.get_int(16, true);
    case well_known::u32_type:            return ctx.get_int(32, false);
    case well_known::i32_type:            return ctx.get_int(32, true);
    case well_known::u64_type:            return ctx.get_int(64, false);
    case well_known::i64_type:            return ctx.get_int(64, true);
    case well_known::u128_type:           return ctx.get_int(128, false);
    case well_known::i128_type:           return ctx.get_int(128, true);
    case well_known::usize_type:          return builtin(types::type_kind::USIZE);
    case well_known::isize_type:          return builtin(types::type_kind::ISIZE);
    case well_known::f16_type:            return builtin(types::type_kind::F16);
    case well_known::f32_type:            return builtin(types::type_kind::F32);
    case well_known::f64_type:            return builtin(types::type_kind::F64);
    case well_known::f80_type:            return builtin(types::type_kind::F80);
    case well_known::f128_type:           return builtin(types::type_kind::F128);
    case well_known::bool_type:           return builtin(types::type_kind::BOOL);
    case well_known::type_type:           return builtin(types::type_kind::TYPE);
    case well_known::void_type:           return builtin(types::type_kind::VOID_);
    case well_known::noreturn_type:       return builtin(types::type_kind::NORETURN);
    case well_known::comptime_int_type:   return builtin(types::type_kind::COMPTIME_INT);
    case well_known::comptime_float_type: return builtin(types::type_kind::COMPTIME_FLOAT);
    case well_known::opaque_type:         return builtin(types::type_kind::OPAQUE);
    case well_known::nullptr_type:        return builtin(types::type_kind::NULLPTR);
    case well_known::auto_type:           return builtin(types::type_kind::AUTO);
    default:                              return stdx::none;
    }
}

} // namespace

analyzer::analyzer(compilation& comp, const unit& u, stdx::option<decl_id> declaring) noexcept
    : comp_{comp}, u_{u}, declaring_{declaring}, frame_{comp.next_frame()},
      alloc_base_{comp.alloc_count()} {}

analyzer::analyzer(compilation& comp, const unit& u, instance& fn, gir::function& gir_fn) noexcept
    : comp_{comp}, u_{u}, fn_{fn}, gir_fn_{gir_fn}, captures_{fn.captures},
      pack_captures_{fn.pack_captures}, scope_{fn.scope}, self_type_{fn.self_type}, impl_{fn.impl},
      bounds_{fn.bounds}, frame_{comp.next_frame()}, alloc_base_{comp.alloc_count()} {}

analyzer::~analyzer() { comp_.release_allocs(alloc_base_); }

auto analyzer::eval_comptime(gsl::span<const inst_id> body) -> result<operand> {
    const auto scope{comptime_scope()};
    auto       analyzed{analyze_body(body)};
    if (!analyzed && !gir_fn_) { return stdx::err{explain_failed_eval(body, analyzed.error())}; }
    const auto out{TRY(std::move(analyzed))};
    // A written type names its arguments, which nothing copies or moves
    if (!gir_fn_ && !typing_) { check_definedness(body, true); }
    // Nothing encloses the body here to return from or break out of
    if (jump_) {
        jump_.reset();
        return comp_.report(u_,
                            src_of(body.back()),
                            sema::error::ILLEGAL_CONTROL_FLOW,
                            "A compile-time expression here can't `return`, `break` or `continue` "
                            "out of itself");
    }

    ASSERT(out.yielded, "a compile-time body that doesn't jump yields its value");
    return *out.yielded;
}

auto analyzer::eval_type(gsl::span<const inst_id> body, const source& src)
    -> result<gsl::not_null<types::type*>> {
    ASSERT(!body.empty(), "AstGen gives every written type a body");
    const bool outer{std::exchange(typing_, true)};
    const auto done{gsl::finally([&] { typing_ = outer; })};
    const auto value{TRY(eval_comptime(body))};
    return denoted_type(value, src);
}

auto analyzer::pattern_type(gsl::span<const inst_id> body, const source& src)
    -> result<gsl::not_null<types::type*>> {
    const bool outer{std::exchange(reads_pattern_, true)};
    const auto done{gsl::finally([&] { reads_pattern_ = outer; })};
    return signature_type(body, src);
}

auto analyzer::signature_type(gsl::span<const inst_id> body, const source& src)
    -> result<gsl::not_null<types::type*>> {
    auto type{eval_type(body, src)};
    if (type || type.error() != stop::RUNTIME) { return type; }
    return comp_.report_runtime_need(u_,
                                     stdx::none,
                                     sema::error::TYPE_CAPTURES_RUNTIME_VALUE,
                                     "A parameter or return type is known at compile time, so it "
                                     "can't use a runtime parameter's value; mark the parameter "
                                     "`comptime`");
}

auto analyzer::check_naked_body() -> result<void> {
    // A naked function has no prologue to give ordinary code a frame, so only assembly may run
    const auto node{src_of(fn_->func).as_opt<ast::node_id>()};
    const auto literal{node ? u_.source->ast.get_as_opt<ast::function_expr>(*node) : stdx::none};
    if (!literal || !literal->body) { return {}; }
    const auto& ast{u_.source->ast};
    for (const auto statement : ast.get_as<ast::block_stmt>(*literal->body).statements) {
        const ast::node_id id{statement};
        const auto         stmt{ast.get_as_opt<ast::expr_stmt>(id)};
        if (stmt && stmt->expression.get_kind() == ast::node_kind::ASM_EXPRESSION) { continue; }
        // A `@cfg` statement only chooses which target's assembly is there
        if (id.get_kind() == ast::node_kind::CFG_STATEMENT) { continue; }
        return comp_.report(u_,
                            source{id},
                            sema::error::ILLEGAL_ATTRIBUTE,
                            "A '@[naked]' function's body may only hold inline assembly, since it "
                            "has no prologue to give other code a frame");
    }
    return {};
}

namespace {

// Whether `type` is a closure that holds a `mut x` capture, which its calls change
[[nodiscard]] auto keeps_state(const types::type& type) -> bool {
    const auto closure{type.get_data().as_opt<types::closure_t>()};
    return closure && std::ranges::any_of(closure->captures, [](const auto& capture) {
               return capture.mode == types::capture_mode::OWNED;
           });
}

} // namespace

auto analyzer::analyze_function() -> result<void> {
    PROFILE_FUNCTION();
    ASSERT(fn_ && gir_fn_, "a function analysis has a function");
    builder_.set_insert_point(*gir_fn_, gir_fn_->add_segment());
    const auto leave{comp_.enter_body(*fn_)};

    record_reader rec{record(fn_->func)};
    const auto    params{params_of(mod(), rec.body_field())};
    rec.skip_body();
    const auto body{rec.body_field()};
    rec.skip_u32().skip_u32();
    const auto attrs{rec.body_field()};

    // A type written in the signature alone, like an unread `struct { ... }` parameter, still
    // needs its fields for the function to be emitted
    const auto settle{[&](this const auto& self, types::type& type) -> result<void> {
        if (const auto arr{type.get_data().as_opt<types::array>()}) {
            return self(arr->underlying);
        }
        return comp_.require_fields(u_, src_of(fn_->func), type);
    }};
    for (const auto param : fn_->params) { TRY(settle(*param)); }
    TRY(settle(*fn_->return_type));

    // A generator's body takes its frame and whether it's cancelling before anything else
    if (generating_) {
        auto& ctx{comp_.ctx()};
        DISCARD(gir_fn_->add_param("frame",
                                   ctx.get_pointer(types::mut::MUTABLE, ctx.get_int(8, false))));
        DISCARD(gir_fn_->add_param("cancelling", builtin(types::type_kind::BOOL)));
        if (generating_->context) { DISCARD(gir_fn_->add_param("cx", *generating_->context)); }
    }

    // A closure's body takes its environment before its own parameters
    stdx::option<gir::value> env_self;
    if (fn_->env) {
        auto&       self_type{*fn_->type->get_data().as<types::function>().params[0]};
        const auto& added{gir_fn_->add_param(std::string{fn_->env->self_name}, self_type)};
        env_self.emplace(added.id, self_type);
        own_env_ = env_self;
    }

    for (usize i{0}, slot{0}; const auto param : params) {
        // What it runs defaults for, its caller doesn't give
        if (fn_->fills && i >= fn_->fills->given) { break; }
        const auto binding{fn_->bindings.empty() ? stdx::option<param_binding>{}
                                                 : stdx::option<param_binding>{fn_->bindings[i]}};
        ++i;
        if (binding && binding->value) { TRY(bind_comptime_param(param, *binding->value)); }
        if (binding && binding->pack_size && !binding->has_slot) {
            bind_comptime_pack(param, binding->pack_values);
            continue;
        }
        if (binding && !binding->has_slot) { continue; }

        record_reader p{record(param)};
        const auto    name{p.str_field()};
        p.skip_body().skip_body();
        const auto param_flags{p.u32_field()};
        if (binding && binding->pack_size) {
            std::vector<operand> elements;
            for (usize k{0}; k < *binding->pack_size; ++k) {
                // A slice arrives in a slot of its own
                auto&            type{*fn_->params[slot++]};
                const auto&      added{gir_fn_->add_param(fmt::format("{}#{}", name, k), type)};
                const gir::value value{added.id, type};
                if (type.get_kind() == types::type_kind::SLICE) {
                    elements.emplace_back(slot_value{.address = value, .type = &type});
                } else if (TRY(drops{*this}.needed(type))) {
                    // The body drops it where it is
                    may_drop_ = true;
                    const auto spilled{spill(value, type, true)};
                    elements.emplace_back(
                        slot_value{.address = spilled.address, .type = &type, .is_mutable = true});
                } else {
                    elements.emplace_back(value);
                }
            }

            values_.insert_or_assign(param, pack_ref{static_cast<u32>(packs_.size())});
            packs_.emplace_back(std::move(elements));
            continue;
        }

        auto&       type{*fn_->params[slot++]};
        const bool  dropped{TRY(drops{*this}.needed(type))};
        const bool  discarded{(param_flags & flags::PARAM_DISCARDED) != 0 || name == "_"};
        const auto& added{gir_fn_->add_param(discarded ? std::string{} : std::string{name}, type)};
        const gir::value value{added.id, type};
        if (comp_.indexing(u_)) { lsp_index{*this}.note_type(param, operand{value}); }
        if (binding && binding->value) { continue; }

        // A slice parameter is passed in a slot of its own, and a written one is spilled to one
        if (type.get_kind() == types::type_kind::SLICE) {
            values_.insert_or_assign(param, slot_value{.address = value, .type = &type});
        } else if ((param_flags & flags::PARAM_WRITTEN) != 0 || type.is_generic_value() ||
                   keeps_state(type) || dropped) {
            // Called through its address: a capturing generic, or a closure with a copy of its own
            // One the body drops is dropped where it is
            may_drop_ = may_drop_ || dropped;
            const auto spilled{spill(value, type, true)};
            values_.insert_or_assign(
                param, slot_value{.address = spilled.address, .type = &type, .is_mutable = true});
        } else {
            values_.insert_or_assign(param, value);
        }
    }

    // A tracked function takes where it was called after its own parameters
    if (comp::entry{comp_}.tracks_caller(*fn_)) {
        auto&       location{*TRY(comp_.prelude_type("SourceLocation", u_, src_of(fn_->func)))};
        const auto& added{gir_fn_->add_param("caller", location)};
        caller_location_.emplace(gir::value{added.id, location});
    }

    if (env_self) { callables{*this}.bind_environment(*fn_->env, *env_self); }

    // Attribute args read comptime params above; sealed fns keep theirs, so folding stays local
    stdx::option<sema::resolved_attributes> folded_here;
    if (!fn_->attributes) {
        const auto& d{mod().decl_at(fn_->decl)};
        auto        folded{TRY(attributes{*this}.fold_attributes(
            attrs,
            {.target       = ast::attribute_target::FN,
             .returns_void = fn_->return_type->get_kind() == types::type_kind::VOID_,
             .declared_by  = declares_literal(mod(), d, fn_->func) ? stdx::option<const decl&>{d}
                                                                   : stdx::none}))};

        // A body that starts with `@branchHint(.cold)` makes its function cold
        folded.cold = branch_hint_of(body) == ast::branch_hint::COLD;
        if (fn_->sealed) {
            folded_here.emplace(folded);
        } else {
            fn_->attributes = folded;
        }
    }

    const auto& attributes{fn_->attributes ? *fn_->attributes : *folded_here};
    gir_fn_->set_attributes(attributes);
    if (!attributes.testing && analysis::attributes{*this}.in_testing_context()) {
        auto marked{attributes};
        marked.testing = true;
        gir_fn_->set_attributes(marked);
    }
    if (attributes.naked) { TRY(check_naked_body()); }
    if (fn_->fills) { return default_args{*this}.run_helper(); }

    const auto reported{comp_.report_count()};
    whole_body_ = body;
    const auto out{analyze_body(body)};
    if (out && comp_.report_count() == reported && failed_.empty()) {
        check_definedness(body);
        // Reading other bodies may ask for a frame's size, so a generator's is laid out first
        if (generating_) {
            borrows_due_ = true;
        } else {
            finish_borrows();
        }
    }
    // After the body, as a default may call the function, whose result is known then
    default_args{*this}.check_unused();
    if (terminated()) { return {}; }

    // An inferred return type with no `return` to fix it is `void`, unless the body failed first
    if (collected_returns_) { return {}; }
    if (generating_ && generating_->kind != frame_kind::ASYNC) {
        generators{*this}.finish_generator();
        if (!out) { return stdx::err{out.error()}; }
        return {};
    }
    if (fn_->infers_return && fn_->return_type->get_kind() == types::type_kind::AUTO) {
        const bool failed{!out || comp_.report_count() != reported || !failed_.empty()};
        fn_->return_type = failed ? &comp_.ctx().get_poison() : &builtin(types::type_kind::VOID_);
        if (failed) { return stdx::err{stop::POISON}; }
    }

    auto& ret{*fn_->return_type};
    // A naked body owns its own control flow, so falling off its end is unreachable
    if (attributes.naked) {
        builder_.emit_unreachable();
    } else if (ret.get_kind() == types::type_kind::VOID_) {
        // An `async fn` returning nothing is ready once its body ends
        if (generating_) {
            TRY(generators{*this}.finish_async(void_value(), src_of(fn_->func)));
        } else {
            builder_.emit_return();
        }
    } else {
        // Code nothing reaches, like what follows an endless loop, never falls off the end
        const auto here{std::to_underlying(builder_.get_segment()->get_id())};
        const auto reachable{gir_fn_->reachable_segments()};
        const bool falls_off{here < reachable.size() && reachable[here]};
        // A body that already failed reports why instead
        const bool failed{!out || comp_.report_count() != reported || !failed_.empty()};
        if (!failed && falls_off && ret.get_kind() != types::type_kind::NORETURN &&
            !ret.is_generic_value() && !ret.is_poison()) {
            return comp_.report(u_,
                                src_of(fn_->func),
                                sema::error::RETURN_TYPE_MISMATCH,
                                fmt::format("Function expecting return type '{}' does not return "
                                            "a value on all code paths",
                                            comp_.ctx().type_display_name(ret)));
        }
        if (generating_) {
            builder_.emit_unreachable();
        } else {
            builder_.emit_return(
                constant(comp_.constants().intern(ip::undefined_value{}, ret), ret));
        }
    }

    return {};
}

auto analyzer::stays_where_it_is(ref tested) const -> bool {
    const auto type{type_held(tested)};
    if (type && type->get_kind() == types::type_kind::REFERENCE) { return true; }
    const auto inst{as_inst(tested)};
    if (!inst) { return false; }
    switch (mod().tag_of(*inst)) {
    case tag::load:
    case tag::deref:
    case tag::capture:
    case tag::field_val:
    case tag::field_ptr:
    case tag::elem_val:
    case tag::elem_ptr:  return true;
    default:             return false;
    }
}

auto analyzer::type_owned(ref r) const -> stdx::option<const types::type&> {
    const auto inst{as_inst(r)};
    const auto owned{inst ? unrolled_owners_.find(*inst) : unrolled_owners_.end()};
    if (owned != unrolled_owners_.end()) { return *owned->second; }
    return type_held(r);
}

auto analyzer::type_held(ref r) const -> stdx::option<const types::type&> {
    const auto inst{as_inst(r)};
    const auto held{inst ? values_.find(*inst) : values_.end()};
    if (held == values_.end()) { return stdx::none; }
    if (const auto slot{held->second.as_opt<place>()}) { return *slot->pointee; }
    if (const auto slot{held->second.as_opt<slot_value>()}) { return *slot->type; }
    if (const auto value{held->second.as_opt<gir::value>()}) { return value->type; }
    if (const auto memory{held->second.as_opt<comptime_place>()}; memory && memory->path.empty()) {
        return comp_.alloc_at(*memory).type;
    }
    const auto  known{held->second.as_opt<ip::index>()};
    const auto& pool{comp_.constants()};
    if (known && !pool.is_type(*known)) { return pool.value_at(*known).type; }
    return stdx::none;
}

auto analyzer::pack_type(ref r) -> stdx::option<const types::type&> {
    const auto inst{as_inst(r)};
    const auto held{inst ? values_.find(*inst) : values_.end()};
    const auto pack{held == values_.end() ? stdx::none : held->second.as_opt<pack_ref>()};
    if (!pack) { return stdx::none; }
    std::vector<gsl::not_null<types::type*>> types;
    for (const auto& value : packs_[pack->index]) { types.emplace_back(&type_of(value)); }
    return comp_.ctx().get_tuple(types, false);
}

auto analyzer::finish_borrows() -> void {
    borrows_due_ = false;
    check_borrows(whole_body_);
    if (comp_.indexes()) { note_borrows(); }
}

auto analyzer::note_borrows() -> void {
    const auto& d{mod().decl_at(fn_->decl)};
    if (!d.node) { return; }
    // A type constructor's member reads its parameters through a closure
    const auto value{mod().body(d.value_body)};
    const auto yielded{!value.empty() && mod().tag_of(value.back()) == tag::yield
                           ? as_inst(mod().data_of(value.back()).un.operand)
                           : stdx::none};
    const bool closed{yielded && mod().tag_of(*yielded) == tag::closure};
    if (!yielded ||
        (closed ? *record(*yielded).ref_field() : inst_ref(*yielded)) != inst_ref(fn_->func)) {
        return;
    }
    const auto decl{u_.source->ast.get_as_opt<ast::decl_stmt>(*d.node)};
    if (!decl) { return; }
    if (auto shown{comp::region_slots{comp_}.describe_borrows(*fn_)}) {
        comp_.note_borrows(u_, ast::node_id{decl->name}, std::move(*shown));
    }
}

auto analyzer::forget_untyped_target(inst_id failed) -> void {
    // A `let mut` whose first store failed never got a type, so it holds no value either
    if (mod().tag_of(failed) != tag::store) { return; }
    const auto target{as_inst(mod().data_of(failed).bin.lhs)};
    if (!target || mod().tag_of(*target) != tag::alloc_mut) { return; }
    const auto held{values_.find(*target)};
    if (held == values_.end()) { return; }
    const auto slot{held->second.as_opt<place>()};
    if (!slot || slot->address.type || slot->pointee->get_kind() != types::type_kind::UNDEFINED) {
        return;
    }
    values_.erase(held);
    failed_.insert(*target);
}

namespace {

// Whether `t` only says where values are dropped
[[nodiscard]] constexpr auto is_drop_step(tag t) noexcept -> bool {
    return t == tag::drops || t == tag::temps || t == tag::drop_temps || t == tag::drop_subject;
}

} // namespace

auto analyzer::analyze_body(gsl::span<const inst_id> body) -> result<flow> {
    const bool hintless{std::exchange(hintless_body_, false)};
    body_hints_.emplace_back(hintless ? stdx::none : hint_inst_of(body));
    safety_scopes_.emplace_back();
    running_.emplace_back(body);
    // `@setEval*Limit` scopes over the rest of the body it is written in
    const auto saved_limits{comp_.limits()};
    const auto temps{temp_scopes_.size()};
    const auto pop_scope{gsl::finally([&] {
        // A path that ends inside a statement never reaches where its temporaries end
        if (temp_scopes_.size() > temps) {
            temp_scopes_.erase(temp_scopes_.begin() + static_cast<idiff>(temps),
                               temp_scopes_.end());
        }
        body_hints_.pop_back();
        safety_scopes_.pop_back();
        running_.pop_back();
        comp_.limits() = saved_limits;
    })};

    // A runtime body is a lexical block, whose variables a debugger shows only while inside it
    const auto outer_block{builder_.get_scope()};
    const auto outer_location{builder_.get_location()};
    if (gir_fn_ && !is_comptime() && !body.empty()) {
        const auto at{comp_.location_of(u_, src_of(body.front())).one_based()};
        builder_.set_scope(gir_fn_->add_block({.parent = outer_block,
                                               .line   = static_cast<u32>(at.line),
                                               .column = static_cast<u32>(at.column)}));
    }
    // What follows the body, such as a loop's step, is placed at the statement that holds it
    const auto pop_block{gsl::finally([&] {
        builder_.set_scope(outer_block);
        builder_.set_location(outer_location);
    })};

    if (!gir_fn_) { note_addressed_decls(body); }

    // A `dyn` receiver's vtable entry is loaded before the call's arguments
    if (!is_comptime()) {
        for (usize at{0}; at < body.size(); ++at) {
            const auto inst{body[at]};
            // A call an `if` tests is tried at compile time before it is emitted
            if (mod().tag_of(inst) == tag::condbr || mod().tag_of(inst) == tag::condbr_comptime) {
                auto rec{record(inst)};
                auto cond{as_inst(*rec.ref_field())};

                // `!f()` tests the call it negates
                if (cond && mod().tag_of(*cond) == tag::bool_not) {
                    cond = as_inst(mod().data_of(*cond).un.operand);
                }

                if (cond && std::ranges::contains(body, *cond) &&
                    (mod().tag_of(*cond) == tag::call || mod().tag_of(*cond) == tag::field_call)) {
                    tested_calls_.insert(*cond);
                    if (mod().tag_of(inst) == tag::condbr_comptime) {
                        comptime_tests_.insert(*cond);
                    }
                }
                continue;
            }

            if (mod().tag_of(inst) != tag::field_call) { continue; }
            auto rec{record(inst)};
            rec.skip_ref().skip_str().skip_u32().skip_ref().skip_refs();
            DISCARD(rec.words_field());
            const auto args{arguments_of(body.first(at), rec.inst_field())};
            if (args.empty()) { continue; }
            auto& calls{dyn_receivers_[args.front()]};
            if (!std::ranges::contains(calls, inst)) { calls.emplace_back(inst); }
        }
    }

    note_receiver_reads(body);
    note_exit(body);
    for (usize at{0}; at < body.size(); ++at) {
        const auto inst{body[at]};
        // A cancelled evaluation unwinds as a failure, which its analysis never reports
        if (is_comptime() && comp_.evaluation_cancelled()) { return stdx::err{stop::POISON}; }
        if (is_comptime() && comp_.over_step_limit()) {
            if (!comp_.take_step_limit_report()) { return stdx::err{stop::POISON}; }
            return comp_.report(
                u_,
                src_of(inst),
                sema::error::COMPTIME_EVALUATION_FAILED,
                fmt::format("Compile-time evaluation ran past the editor's limit of "
                            "{} instructions; raise `comptimeStepLimit` if it is "
                            "meant to run this long",
                            *comp_.limits().steps));
        }
        if (mod().tag_of(inst) == tag::str) { continue; }
        if (mod().tag_of(inst) == tag::yield) {
            if (is_comptime()) {
                TRY(drops{*this}.keep_known(mod().data_of(inst).un.operand));
                TRY(drops{*this}.take_known(inst, false));
            }
            const auto& d{mod().data_of(inst)};
            const auto  yielded{TRY(resolve(d.un.operand, src_of(inst)))};
            if (may_drop_ && !is_comptime()) { drops{*this}.note_emitted(inst); }
            return flow{.yielded = yielded};
        }

        if (!is_comptime()) { arith{*this}.start_bool_ops(inst); }
        if (const auto call{dyn_receivers_.find(inst)}; call != dyn_receivers_.end()) {
            for (const auto made : call->second) { dyn_objects{*this}.prepare_dyn_call(made); }
        }
        if (const auto call{receiver_reads_.find(inst)}; call != receiver_reads_.end()) {
            for (const auto made : std::vector{call->second}) { read_receiver_first(made, inst); }
        }

        // A block statement among others is a scope of its own, which no hint may lead
        if (mod().tag_of(inst) == tag::block) {
            const auto rest{body.subspan(at + 1)};
            hintless_body_ = !std::ranges::all_of(
                rest, [&](inst_id after) { return ends_arm(mod().tag_of(after)); });
        }

        const bool known_temps{is_comptime() && !temp_scopes_.empty()};
        if (known_temps) { TRY(drops{*this}.take_known(inst, false)); }
        const auto reached{comp_.compile_errors_reached()};
        auto       value{tested_calls_.contains(inst) ? tested_call(inst) : analyze_inst(inst)};
        if (!value) {
            // Nothing runs this again, so a value only compile time has is missing for good
            if (!is_comptime() && !comp_.speculating_runtime() && value.error() == stop::RUNTIME) {
                value = at_comptime_boundary(std::move(value), src_of(inst));
            }
            // One tried at compile time that needs the running program is analyzed again for it
            if (!is_comptime() || value.error() != stop::RUNTIME) { failed_.insert(inst); }
            forget_untyped_target(inst);
            // Failed instructions poison dependents so other errors report; `@compileError` halts
            if (is_comptime() || comp_.compile_errors_reached() != reached) {
                return stdx::err{value.error()};
            }

            continue;
        }

        // Each probe analyzes what it names, as an earlier one's findings went with it
        if (comp_.probing()) { comp_.reach_again(*value); }

        const bool takes_regions{mod().names_regions() && !mod().regions_named_by(inst).empty() &&
                                 !is_borrowing_type(mod().tag_of(inst))};
        if (takes_regions && !check_region_arity(inst, *value)) {
            failed_.insert(inst);
            if (is_comptime()) { return stdx::err{stop::POISON}; }
            continue;
        }

        // Where a call returned a runtime reference, for a read of it that must follow at once
        const bool is_call{mod().tag_of(inst) == tag::call ||
                           mod().tag_of(inst) == tag::field_call};
        if (const auto made{value->as_opt<gir::value>()};
            is_call && made && made->type &&
            made->type->get_kind() == types::type_kind::REFERENCE && !is_comptime()) {
            reference_segments_.insert_or_assign(inst, builder_.get_segment()->get_id());

            // An operator reads its left side as soon as the call returns, before its right side
            const auto pointee{types::pointee_of(*made->type)};
            const auto user{arith{*this}.reading_binary(body, inst)};
            if (user && !pointee->get_data().is<types::union_t>()) {
                const auto read{TRY(read_through_reference(*made, src_of(inst)))};
                early_reads_.insert_or_assign(*user, std::pair{*made, read});
            }
        }

        // A memory builtin's buffer view sits on its argument, which was typed as itself
        // Nor does a drop have the type of the local it is found at
        if (comp_.indexing(u_) && mod().tag_of(inst) != tag::mem_view &&
            !is_drop_step(mod().tag_of(inst))) {
            lsp_index{*this}.note_type(inst, *value);
        }
        if (known_temps) {
            values_.insert_or_assign(inst, *value);
            TRY(drops{*this}.take_known(inst, true));
        }
        if (is_comptime() &&
            (mod().tag_of(inst) == tag::let_value || mod().tag_of(inst) == tag::store)) {
            TRY(drops{*this}.take_apart_known(inst));
        }
        if (!is_comptime() && gir_fn_ && !terminated() && waits_to_call(*value) &&
            runs_before_use(body, at)) {
            keep_place(inst);
        }
        // Compile time runs each call as it comes to it, so the type is found ahead of the use
        if (is_comptime() && !comp_.looking_ahead() && waits_to_call(*value)) {
            if (runs_before_use(body, at)) {
                if (const auto wanted{type_used_as(body, at, *value)}) {
                    value =
                        coerce_to(*value, *wanted, src_of(inst), {.what = use_site::kind::STORE});
                    if (!value) { return stdx::err{value.error()}; }
                }
            }
        }
        if (!temp_scopes_.empty()) {
            value = drops{*this}.keep_unused(body, at, std::move(*value));
            if (!value) { return stdx::err{value.error()}; }
        }
        values_.insert_or_assign(inst, std::move(*value));
        // Another turn of an `unroll` may give this another type
        if (!unrolling_.empty() && !comp_.ctx().move_only_types.empty()) {
            const auto type{type_held(inst_ref(inst))};
            if (type && types::is_move_only(comp_.ctx().move_only_types, *type)) {
                unrolled_owners_.insert_or_assign(inst, type.raw());
            }
        }
        if (is_call) {
            drops{*this}.check_deferred(inst);
            drops{*this}.note_released(inst);
        }
        if (!is_comptime() && TRY(drops{*this}.may_drop(inst))) { drops{*this}.note_emitted(inst); }
        // A local declared again or assigned holds a value again
        if (!moved_.empty()) {
            moved_.erase(inst);
            const auto target{mod().tag_of(inst) == tag::store
                                  ? as_inst(mod().data_of(inst).bin.lhs)
                                  : stdx::none};
            if (target) { moved_.erase(*target); }
        }
        if (jump_) { return flow{}; }
        if (!is_comptime() && terminated()) {
            path_ends_.insert(inst);
            return flow{};
        }
    }

    return flow{};
}

auto analyzer::runs_before_use(gsl::span<const inst_id> body, usize at) -> bool {
    // What only names or lists something neither changes nor reads what a call does
    const auto quiet{[](tag t) {
        switch (t) {
        case tag::int_value:
        case tag::int_lit:
        case tag::float_lit:
        case tag::str:
        case tag::implicit_access:
        case tag::int_type:
        case tag::decl_val:
        case tag::decl_ref:
        case tag::import:
        case tag::capture:
        case tag::own_type:
        case tag::builtin_ref:
        case tag::field_ptr:
        case tag::ref_of:
        case tag::address_of:
        case tag::init_struct:
        case tag::init_array:
        case tag::array_lit:
        case tag::func:
        case tag::temps:
        case tag::type_of:         return true;
        default:                   return false;
        }
    }};
    auto       value{inst_ref(body[at])};
    for (const auto next : body.subspan(at + 1)) {
        bool used{false};
        uir::each_operand(mod(), next, [&](ref r) { used = used || r == value; }, [](auto) {});
        const auto t{mod().tag_of(next)};
        if (used && (t == tag::drops || t == tag::drop_temps)) { return false; }
        // Where the value is only handed on, what it becomes part of is used later
        if (used && (t == tag::unwrap || drops{*this}.passes_on(next))) {
            value = inst_ref(next);
            continue;
        }
        if (used) { return false; }
        if (!quiet(t)) { return true; }
    }
    return false;
}

auto analyzer::type_used_as(gsl::span<const inst_id> body, usize at, const operand& value)
    -> stdx::option<types::type&> {
    // An unwrap waits in turn, and has nothing run before it
    if (at + 1 < body.size() && mod().tag_of(body[at + 1]) == tag::unwrap &&
        record(body[at + 1]).ref_field() == inst_ref(body[at])) {
        return stdx::none;
    }
    const auto inst{[&] {
        if (const auto cast{value.as_opt<cast_ref>()}) { return cast->inst; }
        if (const auto call{value.as_opt<implicit_call>()}) { return call->inst; }
        return value.as<implicit_unwrap>().inst;
    }()};

    // What runs up to the use is put back, as it runs again after the call
    const auto ahead{comp_.look_ahead()};
    const auto warnings{comp_.warning_count()};
    const auto before{comp_.speculate()};
    const auto own{comp_.declaration_scope()};
    const auto probing{comp_.probe_scope()};
    auto       checks{comp_.set_aside_checks()};
    const auto restore{gsl::finally([&,
                                     values  = values_,
                                     failed  = failed_,
                                     jump    = jump_,
                                     sites   = drop_sites_,
                                     temps   = temps_,
                                     scopes  = temp_scopes_,
                                     moved   = moved_,
                                     runs    = runs_,
                                     globals = used_globals_]() mutable {
        values_       = std::move(values);
        failed_       = std::move(failed);
        jump_         = std::move(jump);
        drop_sites_   = std::move(sites);
        temps_        = std::move(temps);
        temp_scopes_  = std::move(scopes);
        moved_        = std::move(moved);
        runs_         = std::move(runs);
        used_globals_ = std::move(globals);
        asking_.reset();
        comp_.finish_checks(std::move(checks));
        comp_.abandon(before);
        comp_.drop_warnings(warnings);
    })};
    values_.insert_or_assign(body[at], value);
    asking_.emplace(asked_type{.inst = inst});
    DISCARD(analyze_body(body.subspan(at + 1)));
    return asking_->type;
}

auto analyzer::keep_place(inst_id inst) -> void {
    const auto hole{new_segment()};
    const auto after{new_segment()};
    emit_goto(hole);
    switch_to(hole);
    emit_goto(after);
    switch_to(after);
    kept_places_.insert_or_assign(inst, hole);
}

auto analyzer::tested_call(inst_id inst) -> result<operand> {
    // A call an `if` tests on known arguments folds when it can (or must) run at compile time
    if (!comptime_tests_.contains(inst) && !operands_known(inst)) { return analyze_inst(inst); }
    const auto before{comp_.speculate()};

    // Run again like an analyzed instruction so operands are read at comptime too
    values_.insert_or_assign(inst, operand{gir::value{}});
    const auto folded{[&] {
        // An `if comptime` condition is compile-time code, any other stands in for a runtime call
        const bool for_runtime{!is_comptime() && !comptime_tests_.contains(inst)};
        const auto folding{comp_.folding_scope(comp_.folds_for_runtime() || for_runtime)};
        const auto scope{comptime_scope()};
        return reevaluate(inst_ref(inst), src_of(inst));
    }()};
    values_.erase(inst);
    const auto known{folded ? comptime_value(*folded) : stdx::none};
    if (known && !comp_.constants().is_type(*known)) { return operand{*known}; }

    // An `if comptime` condition that can't run at compile time fails as it did there
    if (!folded && folded.error() != stop::RUNTIME && comptime_tests_.contains(inst)) {
        return stdx::err{folded.error()};
    }

    comp_.abandon(before);
    return analyze_inst(inst);
}

auto analyzer::analyze_inst(inst_id inst) -> result<operand> {
    const auto t{mod().tag_of(inst)};
    set_location(src_of(inst));
    // A `return` with errdefers pending asks whether its value fails
    if (t == tag::ret_failure) { return unwrap{*this}.analyze_ret_failure(inst); }
    if (t == tag::failure_is_set) { return unwrap{*this}.analyze_failure_is_set(inst); }
    if (t == tag::failure_residual) { return unwrap{*this}.analyze_failure_residual(inst); }

    switch (t) {
    case tag::int_value:        return type_checks{*this}.analyze_int_value(inst);
    case tag::int_lit:          return type_checks{*this}.analyze_int_lit(inst);
    case tag::float_lit:        return type_checks{*this}.analyze_float_lit(inst);
    case tag::int_type:         return type_checks{*this}.analyze_int_type(inst);
    case tag::func:             return type_checks{*this}.analyze_func(inst);
    case tag::capture:          return analyze_capture(inst);
    case tag::own_type:         return analyze_own_type(inst);
    // Regions are erased, so the type named is the type
    case tag::with_regions:     return resolve(mod().data_of(inst).un.operand, src_of(inst));
    case tag::closure:          return analyze_closure(inst);

    case tag::add:
    case tag::sub:
    case tag::mul:
    case tag::div:
    case tag::mod:
    case tag::add_wrap:
    case tag::sub_wrap:
    case tag::mul_wrap:
    case tag::add_sat:
    case tag::sub_sat:
    case tag::mul_sat:
    case tag::shl_sat:
    case tag::shl_wrap:
    case tag::shl:
    case tag::shr:
    case tag::bit_and:
    case tag::bit_or:
    case tag::bit_xor:
    case tag::cmp_eq:
    case tag::cmp_ne:
    case tag::cmp_lt:
    case tag::cmp_le:
    case tag::cmp_gt:
    case tag::cmp_ge:           return arith{*this}.analyze_binary(inst, t);
    case tag::bool_and:         return arith{*this}.analyze_bool_op(inst, true);
    case tag::bool_or:          return arith{*this}.analyze_bool_op(inst, false);
    case tag::neg:
    case tag::neg_wrap:
    case tag::pos:
    case tag::bool_not:
    case tag::bit_not:          return arith{*this}.analyze_unary(inst, t);
    case tag::int_only:         return arith{*this}.analyze_int_only(inst);

    case tag::decl_val:         return analyze_decl_val(inst, false);
    case tag::decl_ref:         return analyze_decl_val(inst, true);
    case tag::import:           return modules{*this}.analyze_import(inst);
    case tag::alloc_mut:        return analyze_alloc_mut(inst, false);
    case tag::alloc_comptime:   return analyze_alloc_mut(inst, true);
    case tag::let_value:        return analyze_let_value(inst);
    case tag::const_local:      return analyze_const_local(inst);
    case tag::store:            return analyze_store(inst);
    case tag::load:             return analyze_load(inst);
    case tag::move:             return analyze_move(inst);
    case tag::discard:          return analyze_discard(inst);
    case tag::unused:           return entry{*this}.analyze_unused(inst);

    case tag::block:            return analyze_block(inst);
    case tag::block_comptime:   return analyze_block_comptime(inst);
    case tag::condbr_comptime:  return analyze_condbr_comptime(inst);
    case tag::eval_branch:      return analyze_eval_branch(inst);
    case tag::release:          return analyze_release(inst);
    case tag::drops:            return drops{*this}.analyze_drops(inst);
    case tag::temps:            return drops{*this}.begin_temps(inst);
    case tag::drop_temps:       return drops{*this}.analyze_drop_temps(inst);
    case tag::drop_subject:     return drops{*this}.analyze_drop_subject(inst);
    case tag::unreachable:      return analyze_unreachable(inst);
    // The parser reported what it could not read
    case tag::poison:           comp_.note_unreadable(); return stdx::err{stop::POISON};
    case tag::builtin:          return analyze_builtin(inst);
    case tag::type_of:          return analyze_type_of(inst);
    case tag::probe:            return analyze_probe(inst);
    // The builtin that takes it runs its body where it needs the value
    case tag::deferred:         return void_value();
    case tag::loop:             return analyze_loop(inst);
    case tag::condbr:           return analyze_condbr(inst);
    case tag::break_to:         return analyze_break(inst);
    case tag::repeat:           return analyze_repeat(inst);
    case tag::ret:              return analyze_ret(inst);
    case tag::ret_value:        return analyze_ret_value(inst);
    case tag::mem_view:         return math{*this}.analyze_mem_view(inst);
    case tag::concat:           return concat{*this}.analyze_concat(inst);
    case tag::unwrap:           return unwrap{*this}.analyze_unwrap(inst);
    case tag::merge_enums:      return synthesized{*this}.analyze_merge_enums(inst);
    case tag::unwrap_branch:    return unwrap{*this}.analyze_unwrap_branch(inst);
    case tag::residual:         return unwrap{*this}.analyze_residual(inst);
    case tag::ret_residual:     return unwrap{*this}.analyze_ret_residual(inst);
    case tag::residual_item:    return unwrap{*this}.analyze_residual_item(inst);
    case tag::call:             return calls{*this}.analyze_call(inst);
    case tag::field_call:       return calls{*this}.analyze_field_call(inst);

    case tag::ptr_type:
    case tag::ref_type:
    case tag::slice_type:       return type_checks{*this}.analyze_elem_type(inst, t);
    case tag::ptr_type_aligned: return type_checks{*this}.analyze_elem_type(inst, tag::ptr_type);
    case tag::slice_type_aligned:
        return type_checks{*this}.analyze_elem_type(inst, tag::slice_type);
    case tag::array_type: return type_checks{*this}.analyze_array_type(inst);
    case tag::fn_type:    return type_checks{*this}.analyze_fn_type(inst);
    case tag::tuple_type: return type_checks{*this}.analyze_tuple_type(inst);
    case tag::struct_decl:
        return analyze_nominal_decl(inst,
                                    (record(inst).u32_field() & flags::AGG_OPAQUE) != 0
                                        ? types::type_kind::OPAQUE
                                        : types::type_kind::STRUCT);
    case tag::union_decl:      return analyze_nominal_decl(inst, types::type_kind::UNION);
    case tag::enum_decl:       return analyze_nominal_decl(inst, types::type_kind::ENUM);
    case tag::interface_decl:  return impls{*this}.analyze_interface_decl(inst);
    case tag::dyn_type:        return dyn_objects{*this}.analyze_dyn_type(inst);
    case tag::bound_type:      return dyn_objects{*this}.analyze_bound_type(inst);
    case tag::negated_type:    return dyn_objects{*this}.analyze_negated_type(inst);
    case tag::gen_start:       return generators{*this}.analyze_gen_start(inst);
    case tag::gen_yield:       return generators{*this}.analyze_gen_yield(inst);
    case tag::await_future:    return generators{*this}.analyze_await_future(inst);
    case tag::await_iterables: return generators{*this}.analyze_await_iterables(inst);
    case tag::some_residual:   return generators{*this}.analyze_some_residual(inst);
    case tag::cancel_residual: return generators{*this}.analyze_cancel_residual(inst);

    case tag::implicit_access: return enum_literal{inst};
    case tag::undeclared:      {
        // Undeclared names in impl methods resolve to interface associated items or target members
        const auto name{mod().string(mod().data_of(inst).str)};
        // A signature is read before its function's instance exists, so the impl is the analyzer's
        const auto impl{fn_ && fn_->impl ? fn_->impl : impl_};
        if (impl) {
            if (const auto item{TRY(comp::impls{comp_}.default_associated(*impl, name))}) {
                return *item;
            }
            if (const auto own{TRY(impl_target_member(*impl, name, src_of(inst)))}) { return *own; }
        }
        const auto span{comp_.span_of(u_, src_of(inst))};
        auto       help{
            sema::spelling_help_for(name, span, sema::names_visible_at(*u_.source, span.start))};
        return comp_.report(u_,
                            src_of(inst),
                            sema::error::UNDECLARED_IDENTIFIER,
                            fmt::format("Use of undeclared identifier '{}'", name),
                            help.note,
                            std::move(help.fixes));
    }
    case tag::init_struct: return initializers{*this}.analyze_init_struct(inst);
    case tag::with_init:   return initializers{*this}.analyze_with_init(inst);
    case tag::init_array:  return initializers{*this}.analyze_init_array(inst);
    case tag::array_lit:   return initializers{*this}.analyze_array_lit(inst);
    case tag::field_val:   return analyze_step(inst, [&] { return analyze_field_val(inst); });
    case tag::field_ptr:   return analyze_step(inst, [&] { return analyze_field_ptr(inst); });
    case tag::elem_val:    return analyze_step(inst, [&] { return analyze_elem_val(inst); });
    case tag::elem_ptr:    return analyze_step(inst, [&] { return analyze_elem_ptr(inst); });
    case tag::asm_expr:    return inline_asm{*this}.analyze_asm(inst);
    case tag::ref_of:      return noting_written_ref(analyze_ref_of(inst, false));
    case tag::address_of:  return analyze_ref_of(inst, true);
    case tag::deref:       return analyze_deref(inst);
    case tag::match:       return match{*this}.analyze_match(inst);
    case tag::slice:       return iteration{*this}.analyze_slice(inst);
    case tag::range:       return iteration{*this}.analyze_range(inst);
    case tag::for_iter:    return iteration{*this}.analyze_for(inst);
    case tag::bind:
    case tag::for_cursor:
    case tag::for_item:    return iteration{*this}.analyze_bind(inst);

    // A builtin is only ever called, never named as a value
    case tag::builtin_ref:
        return comp_.report(u_,
                            src_of(inst),
                            sema::error::TYPE_MISMATCH,
                            fmt::format("'{}' is a builtin and must be called",
                                        syntax::builtin_name(static_cast<syntax::builtin_t>(
                                            mod().data_of(inst).un.aux))));

    default: break;
    }

    UNREACHABLE("every instruction AstGen places in a body is analyzed above");
}

auto analyzer::resolve(ref r, const source& src) -> result<operand> {
    if (const auto w{as_well_known(r)}) {
        // `c_va_list` is whatever the `builtin` module declares for the target
        if (*w == well_known::c_va_list_type) {
            return interned_type(*TRY(comp_.prelude_type("CVaList", u_, src)));
        }
        return well_known_operand(*w);
    }
    const auto inst{*as_inst(r)};
    const auto found{values_.find(inst)};

    // A string literal is a constant `[N:0]u8`
    if (found == values_.end() && std::to_underlying(inst) < mod().instruction_count() &&
        mod().tag_of(inst) == tag::str) {
        const auto text{mod().string(mod().data_of(inst).str)};
        auto&      ctx{comp_.ctx()};
        auto& type{ctx.get_array(types::mut::CONSTANT, true, text.size(), ctx.get_int(8, false))};
        return comp_.constants().intern(std::string{text}, type);
    }

    // Unreadable source has no value wherever it is read from, a signature included
    if (found == values_.end() && std::to_underlying(inst) < mod().instruction_count() &&
        mod().tag_of(inst) == tag::poison) {
        return stdx::err{stop::POISON};
    }

    if (found == values_.end()) {
        // A failed instruction left no value, and its failure was already reported
        if (std::to_underlying(inst) < mod().instruction_count() &&
            (!is_comptime() || failed_.contains(inst))) {
            return stdx::err{stop::POISON};
        }

        // What depends on unreadable source has no value either
        if (comp_.saw_unreadable() && !comp_.speculating()) { return stdx::err{stop::POISON}; }

        // A parameter has no value yet where its own type, or that of one before it, is read
        if (!comp_.speculating() && std::to_underlying(inst) < mod().instruction_count() &&
            mod().tag_of(inst) == tag::param) {
            return comp_.report(
                u_,
                src,
                sema::error::UNDECLARED_IDENTIFIER,
                fmt::format("'{}' can't be used in its own type, or in that of a parameter before "
                            "it",
                            record(inst).str_field()));
        }

        // Only a speculated signature reads a parameter it never bound
        ASSERT(comp_.speculating(), "a body reads only its own instructions' values");
        return comp_.needs_runtime(u_, src);
    }

    // A `@[testing]` function may only be named to be called
    if (!testing_refs_.empty() && resolving_callee_ != inst && aliased_ != inst) {
        TRY(attributes{*this}.check_testing_ref(inst, false));
    }

    // A signature's runtime parameter is a placeholder whose type alone `@TypeOf` may ask
    if (only_types_ && found->second.is<gir::value>()) { return found->second; }

    // A comptime read of a runtime value runs what computed it again, at compile time
    if (is_comptime() && (found->second.is<gir::value>() || found->second.is<merge_ref>() ||
                          found->second.is<slot_value>())) {
        return reevaluate(r, src);
    }

    // An aggregate global is its value at compile time
    if (const auto g{found->second.as_opt<global_const>()}; g && is_comptime()) { return g->value; }
    return found->second;
}

auto analyzer::resolve_value(ref r, const source& src) -> result<operand> {
    auto op{TRY(resolve(r, src))};

    // Comptime memory used as a value reads what it holds
    if (const auto p{op.as_opt<comptime_place>()}) { return load_comptime(*p); }

    // Around unreadable source a place can stand where its load was never lowered
    if (comp_.saw_unreadable() && (op.is<place>() || op.is<global_ref>())) {
        return stdx::err{stop::POISON};
    }
    ASSERT(!op.is<place>() && !op.is<global_ref>(), "AstGen loads a place before using its value");

    return op;
}

auto analyzer::resolve_type(ref r, const source& src) -> result<gsl::not_null<types::type*>> {
    const auto op{TRY(resolve(r, src))};
    return denoted_type(op, src);
}

auto analyzer::well_known_operand(well_known w) -> operand {
    auto& ctx{comp_.ctx()};
    auto& pool{comp_.constants()};
    if (const auto type{well_known_type(ctx, w)}) { return interned_type(*type); }
    switch (w) {
    case well_known::bool_true:  return pool.intern(true, builtin(types::type_kind::BOOL));
    case well_known::bool_false: return pool.intern(false, builtin(types::type_kind::BOOL));
    case well_known::void_value:
        return pool.intern(ip::void_value{}, builtin(types::type_kind::VOID_));
    case well_known::undefined:
        return pool.intern(ip::undefined_value{}, builtin(types::type_kind::UNDEFINED));
    case well_known::nullptr_value:
        return pool.intern(ip::nullptr_value{}, builtin(types::type_kind::NULLPTR));
    case well_known::builtin_module:
        if (const auto prelude{comp::modules{comp_}.prelude_module()}) { return *prelude; }
        break;
    default: break;
    }

    UNREACHABLE("AstGen names only the well-known values above, and the prelude is always loaded");
}

auto analyzer::comptime_value(const operand& op) -> stdx::option<ip::index> {
    if (const auto index{op.as_opt<ip::index>()}) { return *index; }
    return stdx::none;
}

auto analyzer::type_of(const operand& op) -> types::type& {
    auto& pool{comp_.constants()};
    return op.visit(
        [&](ip::index i) -> types::type& {
            if (pool.is_type(i)) { return builtin(types::type_kind::TYPE); }
            return pool.value_at(i).type.value_or(builtin(types::type_kind::VOID_));
        },
        [](const gir::value& v) -> types::type& { return *v.type; },
        [](const function_ref& f) -> types::type& { return *f.fn->type; },
        [&](const generic_ref&) -> types::type& { return builtin(types::type_kind::AUTO); },
        [](const place& p) -> types::type& { return *p.pointee; },
        [&](merge_ref m) -> types::type& {
            // An inferred cast has no type yet, so an untyped number beside it names the merge's
            const auto& arrivals{merges_[m.index].arrivals};
            const auto  typed{std::ranges::find_if(
                arrivals, [](const incoming& arrival) { return !arrival.value.is<cast_ref>(); })};
            return type_of((typed != arrivals.end() ? *typed : arrivals.front()).value);
        },
        [](const global_ref& g) -> types::type& { return *g.type; },
        [&](const comptime_place& p) -> types::type& {
            if (!p.path.empty()) { return *p.path.back().type; }
            return comp_.alloc_at(p).type.value_or(builtin(types::type_kind::UNDEFINED));
        },
        [](const slot_value& s) -> types::type& { return *s.type; },
        [&](anon_init) -> types::type& { return builtin(types::type_kind::UNDEFINED); },
        [&](enum_literal) -> types::type& { return builtin(types::type_kind::ENUM_LITERAL); },
        [](const global_const& g) -> types::type& { return *g.type; },
        [&](const module_ref& m) -> types::type& {
            return comp_.ctx().get_module(*m.target->source);
        },
        [&](cast_ref) -> types::type& { return builtin(types::type_kind::UNDEFINED); },
        [&](pack_ref) -> types::type& { return builtin(types::type_kind::VOID_); },
        [&](implicit_call) -> types::type& { return builtin(types::type_kind::UNDEFINED); },
        [&](implicit_unwrap) -> types::type& { return builtin(types::type_kind::UNDEFINED); },
        [&](slice_literal) -> types::type& { return builtin(types::type_kind::UNDEFINED); },
        [&](const method_set&) -> types::type& { return builtin(types::type_kind::AUTO); });
}

auto analyzer::denoted_type(const operand& op, const source& src)
    -> result<gsl::not_null<types::type*>> {
    const auto index{comptime_value(op)};
    if (!index || !comp_.constants().is_type(*index)) {
        if (op.is<pack_ref>()) {
            return comp_.report(u_,
                                src,
                                sema::error::PACK_USE_OUT_OF_POSITION,
                                "A parameter pack is not a type; use `@TypeOf(rest[k])` for an "
                                "element's type, or `rest.len` for its length");
        }
        const auto& found{type_of(op)};
        if (found.is_poison()) { return stdx::err{stop::POISON}; }
        // An arm a known condition skips may name a type that can't be made for it
        if (index && known_is<ip::undefined_value>(comp_.constants(), *index)) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                "This type is undefined, so nothing can be made of it");
        }
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("expected a type, found a value of type '{}'",
                                        comp_.ctx().type_display_name(found)));
    }

    return &comp_.constants().type_at(*index);
}

auto analyzer::interned_type(types::type& t) -> ip::index { return t.get_ip_index(); }

auto analyzer::collect_returns() -> std::vector<gsl::not_null<types::type*>> {
    collected_returns_.emplace();
    DISCARD(analyze_function());
    return *std::exchange(collected_returns_, stdx::none);
}

} // namespace ghoti::sema::analysis
