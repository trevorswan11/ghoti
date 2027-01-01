#include "generators.hh"

#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <gsl/util>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/statement.hh"
#include "conformance.hh"
#include "drops.hh"
#include "entry.hh"
#include "frames.hh"
#include "gir/builder.hh"
#include "gir/entry.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "gir/place.hh"
#include "gir/split.hh"
#include "indexables.hh"
#include "init.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/continuation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/frame_types.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "target/info.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/ownership.hh"
#include "types/type.hh"
#include "unwrap.hh"

namespace ghoti::sema::analysis {

namespace {

// The index of `name` among a struct's or union's fields
[[nodiscard]] auto named_field(gsl::span<const std::string_view> names, std::string_view name)
    -> usize {
    const auto found{std::ranges::find(names, name)};
    ASSERT(found != names.end(), "`builtin` declares the field");
    return static_cast<usize>(found - names.begin());
}

// Whether `type` holds `frame` by value, so a frame laid out with it would contain itself
[[nodiscard]] auto holds_frame(const types::type& type, const types::type& frame) -> bool {
    if (&type == &frame) { return true; }
    if (const auto settled{type.get_data().as_opt<types::frame_t>()}) {
        const auto layout{settled->storage->layout};
        return layout && holds_frame(*layout, frame);
    }
    if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (holds_frame(st->type_at(i), frame)) { return true; }
        }
        return false;
    }
    if (const auto un{type.get_data().as_opt<types::union_t>()}) {
        return std::ranges::any_of(un->fields, [&](const stdx::option<types::type&>& field) {
            return field && holds_frame(*field, frame);
        });
    }
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        return holds_frame(arr->underlying, frame);
    }
    return false;
}

// Whether `type` and every frame it holds can be laid out, settling each on demand
[[nodiscard]] auto measurable(const types::type&                                type,
                              ankerl::unordered_dense::set<const types::type*>& seen) -> bool {
    if (!seen.insert(&type).second) { return true; }
    if (type.get_kind() == types::type_kind::FRAME) {
        const auto layout{types::frame_layout(type)};
        return layout && measurable(*layout, seen);
    }
    if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!measurable(st->type_at(i), seen)) { return false; }
        }
        return true;
    }
    if (const auto un{type.get_data().as_opt<types::union_t>()}) {
        return std::ranges::all_of(un->fields, [&](const stdx::option<types::type&>& field) {
            return !field || measurable(*field, seen);
        });
    }
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        return measurable(arr->underlying, seen);
    }
    // One whose declaration failed has no fields to measure
    const auto kind{type.get_kind()};
    return kind != types::type_kind::STRUCT && kind != types::type_kind::UNION &&
           (kind != types::type_kind::ENUM || type.get_data().is<types::enum_t>());
}

// Makes the variant `name` of the union at `address` active, giving where its payload is
auto activate(gir::builder& b, const gir::value& address, std::string_view name) -> gir::value {
    const auto& ut{address.type->get_data().as<types::union_t>()};
    const auto  index{static_cast<u32>(named_field(ut.field_names, name))};
    DISCARD(b.emit_set_union_tag(address, index));
    auto& payload{*ut.fields[index]};
    return gir::value{b.emit_union_payload_ptr(address, index, payload), payload};
}

// Stores the finished state in the frame at `frame`
auto store_finished(gir::builder& b, compilation& c, const gir::function::parameter& frame)
    -> void {
    auto&      state_type{c.ctx().get_int(32, false)};
    const auto state{b.emit_cast(gir::instruction_kind::PTR_CAST,
                                 gir::value{frame.id, frame.type},
                                 c.ctx().get_pointer(types::mut::MUTABLE, state_type))};
    DISCARD(b.emit_store(
        state, gir::value{c.constants().intern(u64{gir::FRAME_FINISHED}, state_type), state_type}));
}

// A finished frame's `.none` or `.ready(.none)`, built by instructions: no aggregate is an operand
[[nodiscard]] auto emit_finished(gir::builder& b, const generator_info& gen) -> gir::value {
    auto&            resumed{*gen.resumed};
    const gir::value slot{b.emit_alloca(resumed), resumed};
    const auto       option{gen.context ? activate(b, slot, "ready") : slot};
    DISCARD(activate(b, option, "none"));
    return gir::value{b.emit_load(slot, resumed), resumed};
}

} // namespace

auto generators::prelude_instance(std::string_view                                   ctor_name,
                                  std::initializer_list<gsl::not_null<types::type*>> args,
                                  const source& src) -> result<gsl::not_null<types::type*>> {
    const auto ctor{TRY(a_.comp_.prelude_decl(ctor_name, a_.u_, src))};
    const auto generic{ctor.as_opt<generic_ref>()};
    ASSERT(generic, "the prelude's type constructor is a generic function");
    std::vector<call_arg> call_args;
    for (const auto arg : args) {
        call_args.emplace_back(call_arg{.value = operand{a_.interned_type(*arg)}});
    }
    const auto made{TRY(a_.call_generic(*generic->fn, std::move(call_args), src, src))};
    const auto index{a_.comptime_value(made)};
    ASSERT(index && a_.comp_.constants().is_type(*index),
           "a prelude type constructor makes a type");
    auto& type{a_.comp_.constants().type_at(*index)};
    TRY(a_.comp_.require_fields(a_.u_, src, type));
    return &type;
}

auto comp::generators::make_generator(analyzer&        sig,
                                      const unit&      u,
                                      std::string_view name,
                                      types::type&     yields,
                                      frame_kind       frame_of,
                                      const source& src) -> result<gsl::not_null<generator_info*>> {
    const bool returns{frame_of == frame_kind::ASYNC};
    const bool polled{frame_of != frame_kind::GEN};
    const auto kind{yields.get_kind()};
    if (kind == types::type_kind::AUTO) {
        return c_.report(u,
                         src,
                         sema::error::TYPE_MISMATCH,
                         fmt::format("An `{} fn` names the type it {}, which its body can't infer",
                                     keywords_of(frame_of),
                                     returns ? "returns" : "yields"));
    }
    const bool nothing{kind == types::type_kind::VOID_ && !returns};
    if (nothing || kind == types::type_kind::NORETURN ||
        (!types::is_value_type(kind) && kind != types::type_kind::VOID_) ||
        types::is_comptime_numeric(kind) || types::holds_type_values(yields)) {
        return c_.report(u,
                         src,
                         sema::error::TYPE_MISMATCH,
                         fmt::format("An `{} fn` {} values at runtime, which '{}' has none of",
                                     keywords_of(frame_of),
                                     returns ? "returns" : "yields",
                                     c_.ctx_.type_display_name(yields)));
    }

    auto& frame{c_.ctx_.make_frame(name)};
    auto& option{*TRY(sig.option_type(yields, src))};
    auto& resumed{polled ? *TRY(analysis::generators{sig}.prelude_instance("Poll", {&option}, src))
                         : option};
    const std::string_view made_by{frame_of == frame_kind::GEN     ? "Generator"
                                   : frame_of == frame_kind::ASYNC ? "AsyncFrame"
                                                                   : "AsyncGenerator"};
    auto& made{*TRY(analysis::generators{sig}.prelude_instance(made_by, {&frame, &yields}, src))};
    stdx::option<types::type&> context;
    if (polled) {
        context =
            c_.ctx_.get_reference(types::mut::MUTABLE, *TRY(c_.prelude_type("Context", u, src)));
    }
    auto& info{*c_.arena_.make<generator_info>(generator_info{
        .yields  = &yields,
        .resumed = &resumed,
        .frame   = &frame,
        .type    = &made,
        .context = context,
        .resume_symbol =
            fmt::format("{}.resume.{}", name, frame.get_data().as<types::frame_t>().id),
        .kind = frame_of,
    })};
    c_.generators_.emplace(&frame, &info);
    return &info;
}

auto comp::generators::generator_of(const types::type& frame) const
    -> stdx::option<generator_info&> {
    if (const auto found{c_.generators_.find(&frame)}; found != c_.generators_.end()) {
        return *found->second;
    }
    return stdx::none;
}

auto comp::generators::holds_comptime_only(const types::type& type) const -> bool {
    ankerl::unordered_dense::set<gsl::not_null<const types::type*>> seen;
    std::vector<gsl::not_null<const types::type*>>                  pending{&type};
    while (!pending.empty()) {
        const auto& at{*pending.back()};
        pending.pop_back();
        if (!seen.insert(&at).second) { continue; }

        const auto& data{at.get_data()};
        if (at.get_kind() == types::type_kind::FRAME) {
            const auto gen{generator_of(at)};
            if (gen && gen->only_comptime) { return true; }
        } else if (const auto pointee{types::pointee_of(at)}) {
            pending.emplace_back(pointee.get());
        } else if (const auto arr{data.as_opt<types::array>()}) {
            pending.emplace_back(&arr->underlying);
        } else if (const auto st{data.as_opt<types::struct_t>()}) {
            for (const auto& field : st->fields) {
                if (field) { pending.emplace_back(field.get()); }
            }
        } else if (const auto ut{data.as_opt<types::union_t>()}) {
            for (const auto& field : ut->fields) {
                if (field) { pending.emplace_back(field.get()); }
            }
        }
    }
    return false;
}

auto comp::generators::settle_on_demand(instance& fn) -> void {
    auto& gen{*fn.generator};
    gen.body.emplace(fn);
    gen.frame->get_data().as<types::frame_t>().storage->on_demand = [&c = c_, &fn] {
        auto& frame{*fn.generator->frame};
        if (!fn.analyzed) { DISCARD(c.analyze_body(fn)); }
        if (types::frame_layout(frame)) { return; }

        // Measured while its own body is analyzed, or after that failed: it's empty, and wrong
        if (fn.analyzed && !fn.generator->failed) {
            DISCARD(c.report(*fn.owner,
                             fn.owner->uir->src_of(fn.func),
                             sema::error::TYPE_MISMATCH,
                             fmt::format("'{}' needs its own size while its body is analyzed",
                                         fn.source_name.empty() ? fn.symbol : fn.source_name)));
        }
        types::settle_frame(frame, c.ctx_.get_tuple({}, true));
    };
}

auto comp::generators::analyze_generator(instance& fn, gir::function& constructor) -> result<void> {
    auto& gen{*fn.generator};
    auto& own_frame{*gen.frame->get_data().as<types::frame_t>().storage};
    own_frame.analyzing = true;
    const auto  done{gsl::finally([&] { own_frame.analyzing = false; })};
    const auto& src{fn.owner->uir->src_of(fn.func)};
    // A closure's environment is an argument like any other, own_frame in the frame first
    std::vector<gsl::not_null<types::type*>> arguments;
    if (fn.env) { arguments.emplace_back(fn.type->get_data().as<types::function>().params[0]); }
    arguments.insert(arguments.end(), fn.params.begin(), fn.params.end());

    // Each resume passes the frame, whether it's cancelling, and an `async fn`'s context
    auto& address{c_.ctx_.get_pointer(types::mut::MUTABLE, c_.ctx_.get_int(8, false))};
    auto& boolean{c_.ctx_.get_builtin_resolved_type(types::type_kind::BOOL)};
    std::vector<gsl::not_null<types::type*>> passed{&address, &boolean};
    if (gen.context) { passed.emplace_back(&*gen.context); }

    // A function type keeps its parameter list, so the list lives in the pool
    const auto signature{[&](gsl::span<const gsl::not_null<types::type*>> extra) -> types::type& {
        const auto params{c_.ctx_.pool.get_many_unsafe(passed.size() + extra.size())};
        std::ranges::copy(passed, params.begin());
        std::ranges::copy(extra, params.begin() + static_cast<idiff>(passed.size()));
        return c_.ctx_.get_function(
            params, *gen.resumed, false, ast::calling_convention::AUTO, false);
    }};

    // The body suspends at each `yield` or `.await`, and is split into what `@resume` calls
    gir::function body{
        c_.arena_, c_.constants(), fmt::format("{}.body", fn.symbol), signature(arguments)};
    // An `async fn`'s body returns its output, which each `return` wraps in `Poll`
    const auto as_body{[&] {
        auto* const returns{fn.return_type.get()};
        if (gen.kind == frame_kind::ASYNC) { fn.return_type = gen.yields; }
        return gsl::finally([&fn, returns] { fn.return_type = returns; });
    }};
    analyzer   a{c_, *fn.owner, fn, body};
    {
        const auto restore{as_body()};
        a.generate(gen);
        if (const auto analyzed{a.analyze_function()}; !analyzed) {
            gen.failed = true;
            return stdx::err{analyzed.error()};
        }

        // A body whose `@[testing]` callee gave up on the test ends as if it had finished
        if (comp::entry{c_}.is_testing(fn)) {
            ankerl::unordered_dense::set<std::string_view> testing;
            for (const auto callee : c_.instances_) {
                if (comp::entry{c_}.is_testing(*callee)) { testing.insert(callee->symbol); }
            }
            gir::add_abort_checks(
                body,
                boolean,
                [&](std::string_view callee) { return testing.contains(callee); },
                [&](gir::builder& b) {
                    store_finished(b, c_, *body.get_params().front());
                    b.emit_return(emit_finished(b, gen));
                });
            auto marked{constructor.get_attributes()};
            marked.testing = true;
            constructor.set_attributes(marked);
        }
    }

    auto& resume{c_.gir_.add_function(gen.resume_symbol, signature({}))};
    resume.set_calling_conv(ast::calling_convention::AUTO);
    resume.set_source_file(fn.owner->source->path.string());
    DISCARD(resume.add_param("frame", address));
    DISCARD(resume.add_param("cancelling", boolean));
    if (gen.context) { DISCARD(resume.add_param("cx", *gen.context)); }
    // What the frame keeps is measured to share space, but not a frame that would hold itself
    const auto layout{c_.ctx_.target_info.layout};
    const auto measure{[&](const types::type& type) -> stdx::option<gir::measured> {
        ankerl::unordered_dense::set<const types::type*> seen;
        if (holds_frame(type, *gen.frame) || !measurable(type, seen)) { return stdx::none; }
        return gir::measured{.size  = gir::size_of(type, layout),
                             .align = gir::align_of(type, layout)};
    }};
    // A drop nothing reaches would give the frame values that are never made
    body.clear_unreachable();
    // What the body places stays in its frame, and it returns no result slot of its own
    gir::place_results(body, {.result_slot = false});
    const auto split{gir::split(
        body,
        resume,
        sema::context_frame_types{c_.ctx_},
        [&](gir::builder& b) { return emit_finished(b, gen); },
        measure,
        gen.drops_at_start ? gir::start_mode::RUNS : gir::start_mode::FINISHES)};
    if (holds_frame(split.layout, *gen.frame)) {
        gen.failed = true;
        const auto name{fn.source_name.empty() ? fn.symbol : fn.source_name};
        return c_.report(*fn.owner,
                         src,
                         sema::error::TYPE_MISMATCH,
                         gen.kind != frame_kind::GEN
                             ? fmt::format("'{}' awaits a call of itself, so its frame would hold "
                                           "itself; await a `&mut dyn builtin.Future` whose frame "
                                           "the caller allocates instead",
                                           name)
                             : fmt::format("'{}' keeps a generator of its own across a `yield`, so "
                                           "its frame would hold itself",
                                           name));
    }
    // Measured while the body was analyzed, it already reported why and settled as empty
    if (gen.frame->get_data().as<types::frame_t>().storage->layout) {
        return stdx::err{stop::POISON};
    }
    types::settle_frame(*gen.frame, split.layout, split.shared);
    if (a.borrows_due()) {
        const auto restore{as_body()};
        a.finish_borrows();
    }

    // Hover shows what a call of a declared, non-generic one gives
    const auto& declared{fn.owner->uir->decl_at(fn.decl)};
    if (c_.indexing(*fn.owner) && fn.bindings.empty() && !fn.env && declared.node) {
        auto& m{*fn.owner->source};
        if (const auto stmt{m.ast.get_as_opt<ast::decl_stmt>(*declared.node)}) {
            c_.note_future(m, ast::node_id{stmt->name}, gen);
        }
    }

    // A call starts the frame at state 0 with the arguments in their fields
    gir::builder b{constructor, constructor.add_segment()};
    auto&        made{*gen.type};
    const auto   slot{b.emit_alloca(made)};
    DISCARD(b.emit_store(slot, gir::value{c_.constants().intern(ip::zero_value{}, made), made}));
    const auto& fields{made.get_data().as<types::struct_t>()};
    auto&       usize_type{c_.ctx_.get_builtin_resolved_type(types::type_kind::USIZE)};
    const auto  frame_at{b.emit_get_element_ptr(
        gir::value{slot, made},
        {gir::value{
            c_.constants().intern(u64{named_field(fields.field_names, "frame")}, usize_type),
            usize_type}},
        *gen.frame)};
    for (usize i{0}; i < arguments.size(); ++i) {
        auto&      type{*arguments[i]};
        const auto name{fn.env && i == 0 ? std::string{"env"} : fmt::format("arg.{}", i)};
        const auto param{constructor.add_param(name, type).id};
        const auto field{b.emit_get_element_ptr(
            gir::value{frame_at, split.layout},
            {gir::value{c_.constants().intern(u64{split.param_fields[i]}, usize_type), usize_type}},
            type)};
        DISCARD(b.emit_store(field, gir::value{param, type}));
    }
    DISCARD(b.emit_return(gir::value{b.emit_load(slot, made), made}));
    return {};
}

auto generators::finish_generator() -> void {
    mark_finished();
    DISCARD(a_.builder_.emit_return(emit_finished(a_.builder_, *a_.generating_)));
}

auto generators::finish_async(const operand& output, const source& src) -> result<void> {
    auto&       resumed{*a_.generating_->resumed};
    const auto& poll{resumed.get_data().as<types::union_t>()};
    const auto  ready{named_field(poll.field_names, "ready")};
    auto&       option{*poll.fields[ready]};
    const auto& opt{option.get_data().as<types::union_t>()};
    const auto  some{
        TRY(initializers{a_}.union_of(option, named_field(opt.field_names, "some"), output, src))};
    const auto value{
        TRY(a_.as_runtime(TRY(initializers{a_}.union_of(resumed, ready, some, src)), src))};
    mark_finished();
    DISCARD(a_.builder_.emit_return(value));
    return {};
}

auto generators::mark_finished() -> void {
    // An operand only asked for its type, as in `@TypeOf(f()?)`, has no frame to finish
    if (a_.scratch_) { return; }
    store_finished(a_.builder_, a_.comp_, *a_.gir_fn_->get_params().front());
}

auto generators::analyze_gen_start(inst_id inst) -> result<operand> {
    const auto cancel_body{a_.record(inst).body_field()};
    if (!a_.generating_) { return a_.void_value(); }
    // One given something to release by hand does so in its body, which even a cancelled one starts
    for (const auto param : a_.fn_->params) {
        if (!TRY(comp::drops{a_.comp_}.must_release(*param, !a_.is_comptime()))) { continue; }
        a_.generating_->drops_at_start = true;
        return a_.void_value();
    }
    if (a_.is_comptime()) {
        if (!a_.frame_body_ || !a_.frame_cancelling_) { return a_.void_value(); }
        DISCARD(TRY(a_.analyze_body(cancel_body)));
        a_.jump_ = jump{.what = jump::kind::RETURN, .target = {}, .value = a_.void_value()};
        a_.frame_cancelled_ = true;
        return a_.void_value();
    }
    if (!TRY(drops{a_}.owns_arguments(*a_.fn_))) { return a_.void_value(); }

    a_.generating_->drops_at_start = true;
    const auto& cancelling{*a_.gir_fn_->get_params()[1]};
    const auto  cancel{a_.new_segment()};
    const auto  go{a_.new_segment()};
    DISCARD(a_.builder_.emit_cond_goto(gir::value{cancelling.id, cancelling.type}, cancel, go));
    a_.switch_to(cancel);
    DISCARD(TRY(a_.analyze_body(cancel_body)));
    if (!a_.terminated()) { finish_generator(); }
    a_.switch_to(go);
    return a_.void_value();
}

auto generators::analyze_gen_yield(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  operand_ref{*rec.ref_field()};
    const auto  cancel_body{rec.body_field()};
    if (!a_.generating_ || a_.generating_->kind == frame_kind::ASYNC) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::ILLEGAL_CONTROL_FLOW,
                               "`yield` belongs in the body of a `gen fn` or `async gen fn`");
    }
    if (a_.is_comptime() && !a_.frame_body_) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "A `yield` runs only in its generator's body");
    }

    auto&      gen{*a_.generating_};
    const auto value{TRY(a_.resolve_value(operand_ref, src))};
    const auto yielded{TRY(a_.coerce_to(value, *gen.yields, src, {}))};
    const auto handed{TRY(yielded_value(gen, yielded, src))};
    // At compile time the frame hands the value back and waits to be resumed
    if (a_.is_comptime()) {
        DISCARD(TRY(comptime_suspend(handed, cancel_body, false)));
        return a_.void_value();
    }
    const auto some{TRY(a_.as_runtime(handed, src))};

    const auto resume{a_.new_segment()};
    const auto cancel{a_.new_segment()};
    DISCARD(a_.builder_.emit_suspend(some, resume, cancel));

    // Dropping the generator here runs the defers pending at this `yield`, then it's finished
    a_.switch_to(cancel);
    DISCARD(TRY(a_.analyze_body(cancel_body)));
    if (!a_.terminated()) { finish_generator(); }

    a_.switch_to(resume);
    return a_.void_value();
}

auto generators::analyze_await_future(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  operand_ref{*rec.ref_field()};
    const auto  flags_of_await{rec.u32_field()};
    const bool  in_place{(flags_of_await & flags::PLACE) != 0};
    const auto  cancel_body{rec.body_field()};
    if (!a_.generating_ || !a_.generating_->context) {
        return a_.comp_.report(
            a_.u_, src, sema::error::ILLEGAL_CONTROL_FLOW, "`.await` belongs in an `async fn`");
    }
    if (a_.is_comptime() && a_.frame_body_) {
        a_.note_moved(operand_ref);
        return comptime_await(
            operand_ref, in_place, cancel_body, (flags_of_await & flags::AWAIT_CLEANUP) != 0, src);
    }
    TRY(a_.require_runtime(src));

    // A fresh future lives only while it's awaited, so its block ends with the `.await`
    const auto outer_scope{a_.builder_.get_scope()};
    const auto at{a_.comp_.location_of(a_.u_, src).one_based()};
    a_.builder_.set_scope(a_.gir_fn_->add_block({.parent = outer_scope,
                                                 .line   = static_cast<u32>(at.line),
                                                 .column = static_cast<u32>(at.column)}));
    const auto restore_scope{gsl::finally([&] { a_.builder_.set_scope(outer_scope); })};

    // A future is polled in its place, through a reference, or from a frame slot when it's fresh
    auto&      ctx{a_.comp_.ctx()};
    bool       borrowed{false};
    const auto locate{[&] -> result<place> {
        if (in_place) {
            auto at{a_.settle(TRY(a_.address_of(operand_ref, src)))};
            borrowed = at.indirect;
            return at;
        }
        const auto value{TRY(a_.resolve_value(operand_ref, src))};
        auto&      type{a_.type_of(value)};
        if (type.get_kind() == types::type_kind::REFERENCE && !type.is_constant()) {
            borrowed = true;
            return place{.address    = TRY(a_.as_runtime(value, src)),
                         .pointee    = &*types::pointee_of(type),
                         .is_mutable = true};
        }
        return a_.spill(TRY(a_.as_runtime(value, src)), *ctx.pool.value_type(type), false);
    }};
    auto       found{TRY(locate())};
    // A variable holding a reference awaits what it refers to
    if (found.pointee->get_kind() == types::type_kind::REFERENCE && !found.pointee->is_constant()) {
        auto& referent{*types::pointee_of(*found.pointee)};
        found    = place{.address = a_.load(found), .pointee = &referent, .is_mutable = true};
        borrowed = true;
    }
    const auto future{found};
    // One awaited by value ends with its `.await`, whichever way that goes
    const bool drops_future{!borrowed && TRY(drops{a_}.needed(*future.pointee))};
    auto&      future_type{*future.pointee};
    const auto dyn{future_type.get_data().as_opt<types::dyn_t>()};
    const auto dyn_output{dyn ? future_output_of(*dyn, src) : stdx::none};
    const auto applied{dyn ? stdx::option<impl_instance&>{}
                           : TRY(unwrap{a_}.prelude_impl(future_type, "Future", src))};
    const auto output{dyn_output ? dyn_output
                      : applied  ? TRY(unwrap{a_}.associated_type(*applied, "Output", src))
                                 : stdx::none};
    if ((!applied && !dyn_output) || !output) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'{}' isn't a `builtin.Future`, so `.await` can't wait for it",
                        ctx.type_display_name(future_type)));
    }

    // One only asked for its type polls nothing, and has no context to poll with
    if (a_.scratch_) {
        const gir::value result{a_.builder_.emit_alloca(*output), *output};
        return operand{gir::value{a_.builder_.emit_load(result, *output), *output}};
    }

    // The output arrives by a poll, or by a cancellation the future finished anyway
    const auto&      cx{*a_.gir_fn_->get_params()[2]};
    const auto&      cancelling{*a_.gir_fn_->get_params()[1]};
    const gir::value arrived{a_.builder_.emit_alloca(*output), *output};
    const gir::value self{future.address.data, ctx.get_reference(types::mut::MUTABLE, future_type)};
    // A `dyn` is polled through its vtable, by the prelude's helper for it
    const auto dispatch{[&](std::string_view method) -> result<operand> {
        if (!dyn) {
            std::vector<operand> args{operand{self}, operand{gir::value{cx.id, cx.type}}};
            return unwrap{a_}.call_impl_method(*applied, method, std::move(args), src);
        }
        const auto            helper{TRY(
            a_.comp_.prelude_decl(method == "poll" ? "poll_dyn" : "poll_cancel_dyn", a_.u_, src))};
        std::vector<call_arg> args;
        args.emplace_back(call_arg{.value = operand{a_.interned_type(*output)}});
        args.emplace_back(call_arg{.value = operand{self}});
        args.emplace_back(call_arg{.value = operand{gir::value{cx.id, cx.type}}});
        return a_.call_generic(*helper.as<generic_ref>().fn, std::move(args), src, src);
    }};
    const auto call{[&](std::string_view method) -> result<gir::value> {
        const auto polled{TRY(a_.as_runtime(TRY(dispatch(method)), src))};
        return a_.spill(polled, *polled.type, false).address;
    }};
    auto&      resumed{*a_.generating_->resumed};
    const auto pending{[&] -> result<gir::value> {
        const auto& names{resumed.get_data().as<types::union_t>().field_names};
        return a_.as_runtime(TRY(initializers{a_}.union_of(
                                 resumed, named_field(names, "pending"), a_.void_value(), src)),
                             src);
    }};
    const auto ready_of{[](const gir::value& slot) {
        return named_field(slot.type->get_data().as<types::union_t>().field_names, "ready");
    }};

    // Cancelling reaches each `.await` through its cancel loop, except one inside a `defer`
    const bool cleanup{(flags_of_await & flags::AWAIT_CLEANUP) != 0};
    const auto polling{a_.new_segment()};
    const auto cancel{cleanup ? polling : a_.new_segment()};
    const auto done{a_.new_segment()};
    if (cleanup) {
        DISCARD(a_.builder_.emit_goto(polling));
    } else {
        DISCARD(a_.builder_.emit_cond_goto(
            gir::value{cancelling.id, cancelling.type}, cancel, polling));
    }

    // A pending poll suspends to poll again, or to cancel
    a_.switch_to(polling);
    const auto polled{TRY(call("poll"))};
    const auto ready{ready_of(polled)};
    const auto waiting{a_.new_segment()};
    const auto took{a_.new_segment()};
    DISCARD(a_.builder_.emit_cond_goto(a_.is_active_variant(polled, ready), took, waiting));
    a_.switch_to(waiting);
    DISCARD(a_.builder_.emit_suspend(TRY(pending()), polling, cancel));
    a_.switch_to(took);
    DISCARD(
        a_.builder_.emit_store(arrived,
                               a_.load(place{.address    = a_.union_payload(polled, ready, *output),
                                             .pointee    = &*output,
                                             .is_mutable = false})));
    DISCARD(a_.builder_.emit_goto(done));

    // A future that finished anyway gives its output to go on with; one that stopped runs defers
    if (!cleanup) {
        a_.switch_to(cancel);
        const auto stopped{TRY(call("poll_cancel"))};
        const auto stop_ready{ready_of(stopped)};
        const auto still{a_.new_segment()};
        const auto answered{a_.new_segment()};
        DISCARD(
            a_.builder_.emit_cond_goto(a_.is_active_variant(stopped, stop_ready), answered, still));
        a_.switch_to(still);
        DISCARD(a_.builder_.emit_suspend(TRY(pending()), cancel, cancel));

        a_.switch_to(answered);
        auto&       option{*stopped.type->get_data().as<types::union_t>().fields[stop_ready]};
        const auto& opt{option.get_data().as<types::union_t>()};
        const auto  some{named_field(opt.field_names, "some")};
        const auto  outcome{a_.union_payload(stopped, stop_ready, option)};
        const auto  anyway{a_.new_segment()};
        const auto  dropped{a_.new_segment()};
        DISCARD(a_.builder_.emit_cond_goto(a_.is_active_variant(outcome, some), anyway, dropped));
        a_.switch_to(anyway);
        DISCARD(a_.builder_.emit_store(
            arrived,
            a_.load(place{.address    = a_.union_payload(outcome, some, *output),
                          .pointee    = &*output,
                          .is_mutable = false})));
        DISCARD(a_.builder_.emit_goto(done));

        a_.switch_to(dropped);
        if (drops_future) { TRY(drops{a_}.call_drop(future, src)); }
        DISCARD(TRY(a_.analyze_body(cancel_body)));
        if (!a_.terminated()) {
            mark_finished();
            DISCARD(a_.builder_.emit_return(emit_finished(a_.builder_, *a_.generating_)));
        }
    }

    a_.switch_to(done);
    if (drops_future) { TRY(drops{a_}.call_drop(future, src)); }
    return operand{a_.load(place{.address = arrived, .pointee = &*output, .is_mutable = false})};
}

auto generators::await_fixes(types::type&       from,
                             const types::type& target,
                             const use_site&    site,
                             const source&      src) -> result<std::vector<diagnostic_fix>> {
    std::vector<diagnostic_fix> fixes;
    if (!a_.generating_ || !a_.generating_->context) { return fixes; }
    const auto written{site.from.and_then([](ref r) { return as_inst(r); })};
    const auto node{written ? a_.src_of(*written).as_opt<ast::node_id>() : stdx::none};
    if (!node) { return fixes; }

    const auto applied{
        TRY(unwrap{a_}.prelude_impl(*a_.comp_.ctx().pool.value_type(from), "Future", src))};
    const auto output{applied ? TRY(unwrap{a_}.associated_type(*applied, "Output", src))
                              : stdx::none};
    if (!output || !types::is_same_unqualified(*output, target)) { return fixes; }
    const auto end{a_.u_.source->ast.end_location_of(*node)};
    fixes.emplace_back<diagnostic_fix>({
        .title = "Add `.await` to wait for its output",
        .edits = {fix_edit{.span = source_span{end, end}, .replacement = ".await"}},
    });
    return fixes;
}

auto generators::is_stream(types::type& t, const source& src) -> result<bool> {
    auto& stream{*TRY(a_.comp_.prelude_type("Stream", a_.u_, src))};
    return dyn_meets(t, stream) || TRY(comp::conformance{a_.comp_}.implements(t, stream));
}

auto generators::analyze_await_iterables(inst_id inst) -> result<operand> {
    auto        rec{a_.record(inst)};
    const auto& src{a_.src_of(inst)};
    const auto  refs{rec.refs_field()};
    const auto& ctx{a_.comp_.ctx()};
    bool        streams{false};
    bool        failed{false};
    for (const auto r : refs) {
        const auto written{as_inst(r)};
        const auto at{written ? a_.src_of(*written) : src};
        auto&      given{a_.type_of(TRY(a_.resolve_value(r, at)))};
        if (given.is_poison()) { return stdx::err{stop::POISON}; }
        auto& walked{given.get_kind() == types::type_kind::REFERENCE ? *types::pointee_of(given)
                                                                     : given};
        if (TRY(is_stream(walked, at))) {
            streams = true;
            continue;
        }
        if (walked.get_kind() == types::type_kind::ARRAY ||
            walked.get_kind() == types::type_kind::SLICE) {
            // An array handed over gives its items away, and anything else keeps them
            const bool  given_away{&walked == &given &&
                                   walked.get_kind() == types::type_kind::ARRAY};
            const auto  list{walked.get_data().as_opt<types::array>()};
            const auto& item{list ? list->underlying
                                  : walked.get_data().as<types::slice>().underlying};
            if (!given_away && refuses_copy(item, at)) { failed = true; }
            continue;
        }

        // An iterator's items come one call at a time, which a plain loop takes, indexed or not
        auto&      iterator{*TRY(a_.comp_.prelude_type("Iterator", a_.u_, at))};
        const bool iterates{TRY(comp::conformance{a_.comp_}.implements(walked, iterator))};
        if (const auto owner{iterates ? stdx::none : TRY(indexables{a_}.owner_of(walked, at))}) {
            auto&      iface{*TRY(a_.comp_.prelude_type("Indexable", a_.u_, at))};
            const auto item{TRY(a_.interface_member_of(*owner, iface, "Item", at))};
            if (refuses_copy(*TRY(a_.denoted_type(item, at)), at)) { failed = true; }
            continue;
        }
        DISCARD(a_.comp_.report(
            a_.u_,
            at,
            sema::error::TYPE_MISMATCH,
            fmt::format("A `for` with `.await` walks streams, arrays, slices and ranges, not a "
                        "'{}'{}",
                        ctx.type_display_name(walked),
                        iterates ? "; an iterator's items need no `.await`" : "")));
        failed = true;
    }
    if (failed) { return stdx::err{stop::POISON}; }
    if (!streams) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               "A `for` with `.await` waits on a `builtin.Stream`, and nothing it "
                               "walks is one; drop `.await` for a plain `for`");
    }
    return a_.void_value();
}

auto generators::refuses_copy(const types::type& item, const source& src) -> bool {
    const auto& ctx{a_.comp_.ctx()};
    if (!types::is_move_only(ctx.move_only_types, item)) { return false; }
    DISCARD(a_.comp_.report(
        a_.u_,
        src,
        sema::error::MOVE_ONLY_COPY,
        fmt::format("A `for` with `.await` copies each item out of what holds it, and '{}' is "
                    "move-only; walk it in a plain `for`, by reference",
                    ctx.type_display_name(item))));
    return true;
}

auto generators::for_await_fixes(const source& src) -> std::vector<diagnostic_fix> {
    std::vector<diagnostic_fix> fixes;
    const auto                  node{src.as_opt<ast::node_id>()};
    if (!node || !a_.generating_ || !a_.generating_->context) { return fixes; }
    const auto loop{a_.u_.source->ast.get_as_opt<ast::for_loop_expr>(*node)};
    if (!loop) { return fixes; }
    const auto start{a_.u_.source->ast.location_of(ast::node_id{loop->block})};
    fixes.emplace_back<diagnostic_fix>({
        .title = "Add `.await` to take each item as it comes",
        .edits = {fix_edit{.span = source_span{start, start}, .replacement = ".await "}},
    });
    return fixes;
}

auto generators::future_output_of(const types::dyn_t& dyn, const source& src)
    -> stdx::option<types::type&> {
    const auto future{a_.comp_.prelude_type("Future", a_.u_, src)};
    if (!future || &dyn.interface != future->get()) { return stdx::none; }
    const auto& names{dyn.interface.get_data().as<types::interface_t>().assoc_type_names};
    return *dyn.assoc_bindings[named_field(names, "Output")];
}

auto generators::analyze_some_residual(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    const auto  residual{TRY(a_.resolve_value(a_.mod().data_of(inst).un.operand, src))};
    auto& option{*TRY(a_.option_of(*a_.comp_.ctx().pool.value_type(a_.type_of(residual)), src))};
    const auto& names{option.get_data().as<types::union_t>().field_names};
    return initializers{a_}.union_of(option, named_field(names, "some"), residual, src);
}

auto generators::analyze_cancel_residual(inst_id inst) -> result<operand> {
    const auto& src{a_.src_of(inst)};
    // What a failure of the body's output would carry, which a cancellation has none of
    const auto shape{TRY(unwrap{a_}.unwrap_shape_of(*a_.fn_->return_type, src))};
    if (!shape) { return stdx::err{stop::POISON}; }
    auto&       option{*TRY(a_.option_of(*shape->residual, src))};
    const auto& names{option.get_data().as<types::union_t>().field_names};
    return initializers{a_}.union_of(option, named_field(names, "none"), a_.void_value(), src);
}

auto generators::builtin_resume(gsl::span<const ref> args, const source& src) -> result<operand> {
    if (args.empty()) { TRY(a_.expect_arity(args, 2, src)); }
    const auto frame{TRY(a_.resolve_value(args[0], src))};
    const auto pointee{types::pointee_of(a_.type_of(frame))};
    const auto gen{pointee ? comp::generators{a_.comp_}.generator_of(*pointee) : stdx::none};
    if (!gen) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::TYPE_MISMATCH,
                               fmt::format("`@resume` takes the address of a generator's or a "
                                           "future's frame, not '{}'",
                                           a_.comp_.ctx().type_display_name(a_.type_of(frame))));
    }
    // A future's frame is polled with its context too
    TRY(a_.expect_arity(args, gen->context ? 3 : 2, src));
    if (a_.is_comptime()) { return comptime_resume(frame, *gen, args, src); }
    TRY(a_.require_runtime(src));

    auto&                   ctx{a_.comp_.ctx()};
    auto&                   address{ctx.get_pointer(types::mut::MUTABLE, ctx.get_int(8, false))};
    std::vector<gir::value> values{gir::value{a_.builder_.emit_cast(gir::instruction_kind::PTR_CAST,
                                                                    TRY(a_.as_runtime(frame, src)),
                                                                    address),
                                              address}};
    std::vector<gsl::not_null<types::type*>> wanted{&a_.builtin(types::type_kind::BOOL)};
    if (gen->context) { wanted.emplace_back(&*gen->context); }
    for (usize i{0}; i < wanted.size(); ++i) {
        const auto given{TRY(a_.resolve_value(args[i + 1], src))};
        const auto coerced{TRY(a_.coerce_to(
            given, *wanted[i], src, {.what = use_site::kind::ARGUMENT, .arg_index = i + 2}))};
        values.emplace_back(TRY(a_.as_runtime(coerced, src)));
    }
    // Nothing else may have asked for it, as where only the frame's type is named
    if (gen->body) { a_.comp_.request_body(*gen->body); }
    const auto resumed{a_.builder_.emit_call(gen->resume_symbol, std::move(values), *gen->resumed)};
    ASSERT(resumed, "a resume gives what the frame's body hands back");
    return operand{gir::value{*resumed, *gen->resumed}};
}

auto generators::yielded_value(generator_info& gen, const operand& yielded, const source& src)
    -> result<operand> {
    auto&       resumed{*gen.resumed};
    const auto& un{resumed.get_data().as<types::union_t>()};
    if (gen.kind == frame_kind::GEN) {
        return initializers{a_}.union_of(
            resumed, named_field(un.field_names, "some"), yielded, src);
    }
    // A stream's item is ready with it
    const auto ready{named_field(un.field_names, "ready")};
    auto&      option{*un.fields[ready]};
    const auto some{TRY(initializers{a_}.union_of(
        option,
        named_field(option.get_data().as<types::union_t>().field_names, "some"),
        yielded,
        src))};
    return initializers{a_}.union_of(resumed, ready, some, src);
}

auto generators::comptime_frame_value(generator_info& gen, u32 id) -> operand {
    auto&       pool{a_.comp_.constants()};
    const auto& made{gen.type->get_data().as<types::struct_t>()};
    // Its frame is the continuation's handle, and the safety check's bookkeeping starts unset
    std::vector<stdx::option<ip::index>> fields;
    for (usize i{0}; i < made.fields.size(); ++i) {
        auto& field{made.type_at(i)};
        if (&field == gen.frame.get()) {
            fields.emplace_back(pool.intern(ip::frame_value{.continuation = id}, field));
            continue;
        }
        fields.emplace_back(types::is_integer(field.get_kind())
                                ? pool.intern(u64{0}, field)
                                : pool.intern(ip::undefined_value{}, field));
    }
    return operand{pool.intern(ip::aggregate_value{std::move(fields)}, *gen.type)};
}

auto generators::comptime_resume(const operand&       frame,
                                 generator_info&      gen,
                                 gsl::span<const ref> args,
                                 const source&        src) -> result<operand> {
    const auto known{a_.comptime_value(TRY(a_.read_through_pointer(frame, src)))};
    const auto handle{known ? known_as<ip::frame_value>(a_.comp_.constants(), *known) : stdx::none};
    if (!handle) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::COMPTIME_EVALUATION_FAILED,
                               "Only a generator or future made at compile time resumes there");
    }

    resume_request request;
    const auto     cancelling{TRY(a_.coerce_to(
        TRY(a_.resolve_value(args[1], src)), a_.builtin(types::type_kind::BOOL), src, {}))};
    const auto     flag{
        known_as<bool>(a_.comp_.constants(), TRY(a_.require_comptime(cancelling, src)))};
    request.cancelling = flag && *flag;
    if (gen.context) {
        const auto cx{
            TRY(a_.coerce_to(TRY(a_.resolve_value(args[2], src)), *gen.context, src, {}))};
        request.context = TRY(a_.require_comptime(cx, src));
    }
    return comp::frames{a_.comp_}.resume_frame(handle->continuation, request, a_.u_, src);
}

auto generators::comptime_suspend(const operand&           value,
                                  gsl::span<const inst_id> cancel_body,
                                  bool                     cleanup) -> result<bool> {
    const auto request{comp::frames{a_.comp_}.suspend_frame(value)};
    // The analysis is ending, so the frame unwinds without running anything more
    if (request.tear_down) { return stdx::err{stop::POISON}; }
    if (request.context) { a_.frame_context_ = request.context; }
    a_.frame_cancelling_ = request.cancelling;
    if (!request.cancelling || cleanup) { return true; }
    if (cancel_body.empty()) { return false; }

    // Its pending `defer`s run, then the body ends as a cancelled frame
    DISCARD(TRY(a_.analyze_body(cancel_body)));
    if (!a_.jump_) {
        a_.jump_ = jump{.what = jump::kind::RETURN, .target = {}, .value = a_.void_value()};
    }
    a_.frame_cancelled_ = true;
    return false;
}

auto generators::comptime_await(ref                      operand_ref,
                                bool                     in_place,
                                gsl::span<const inst_id> cancel_body,
                                bool                     cleanup,
                                const source&            src) -> result<operand> {
    auto& ctx{a_.comp_.ctx()};

    // The future lives in compile-time memory, so each poll reaches it where it is
    auto place{TRY(a_.memory_receiver(operand_ref, src))};
    if (!place || !in_place) {
        const auto value{TRY(a_.require_comptime(TRY(a_.resolve_value(operand_ref, src)), src))};
        TRY(drops{a_}.leave_known(operand_ref));
        place = a_.comp_.new_alloc({.type                = a_.type_of(operand{value}),
                                    .contents            = {.whole = value, .parts = {}},
                                    .frame               = a_.frame_,
                                    .runtime_depth       = a_.absolute_runtime_depth(),
                                    .keeps_comptime_type = false});
    }
    // A variable holding a reference awaits what it refers to
    const auto stored{a_.load_comptime(*place)};
    auto&      stored_type{a_.type_of(stored)};
    const bool refers{stored_type.get_kind() == types::type_kind::REFERENCE &&
                      !stored_type.is_constant()};
    auto&      future_type{refers ? *types::pointee_of(stored_type) : stored_type};
    auto&      self_type{ctx.get_reference(types::mut::MUTABLE, future_type)};
    const auto self{refers ? stored : operand{a_.memory_address(*place, self_type)}};

    const auto dyn{future_type.get_data().as_opt<types::dyn_t>()};
    const auto applied{dyn ? stdx::option<impl_instance&>{}
                           : TRY(unwrap{a_}.prelude_impl(future_type, "Future", src))};
    const auto found_output{dyn       ? future_output_of(*dyn, src)
                            : applied ? TRY(unwrap{a_}.associated_type(*applied, "Output", src))
                                      : stdx::none};
    if (!found_output) {
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'{}' isn't a `builtin.Future`, so `.await` can't wait for it at compile "
                        "time",
                        ctx.type_display_name(future_type)));
    }
    auto&       output{*found_output};
    const auto  poll{[&](std::string_view method) -> result<ip::index> {
        const auto cx{a_.frame_context_ ? operand{*a_.frame_context_} : a_.void_value()};
        if (!dyn) {
            return a_.require_comptime(
                TRY(unwrap{a_}.call_impl_method(*applied, method, {self, cx}, src)), src);
        }
        // A `dyn` is polled through its vtable, by the prelude's helper for it
        const auto            helper{TRY(
            a_.comp_.prelude_decl(method == "poll" ? "poll_dyn" : "poll_cancel_dyn", a_.u_, src))};
        std::vector<call_arg> args;
        args.emplace_back(call_arg{.value = operand{a_.interned_type(output)}});
        args.emplace_back(call_arg{.value = self});
        args.emplace_back(call_arg{.value = cx});
        return a_.require_comptime(
            TRY(a_.call_generic(*helper.as<generic_ref>().fn, std::move(args), src, src)), src);
    }};
    auto&       pool{a_.comp_.constants()};
    auto&       resumed{*a_.generating_->resumed};
    const auto& poll_union{resumed.get_data().as<types::union_t>()};
    const auto  pending{TRY(initializers{a_}.union_of(
        resumed, named_field(poll_union.field_names, "pending"), a_.void_value(), src))};
    const auto  ready_payload{[&](ip::index polled) -> stdx::option<ip::index> {
        const auto un{known_as<ip::union_value>(pool, polled)};
        if (!un || un->active_field != "ready") { return stdx::none; }
        return un->payload.empty() ? pool.intern(ip::void_value{}, output) : un->payload.front();
    }};

    // One awaited by value ends with its `.await`, whichever way that goes
    const auto end_future{[&] -> result<void> {
        // Awaiting it released it
        if (!refers) { drops{a_}.settle_known(*place); }
        return refers ? result<void>{} : drops{a_}.drop_known(*place, {}, src);
    }};
    // A pending poll suspends to poll again, or to cancel once the resume says so
    while (!a_.frame_cancelling_ || cleanup) {
        if (const auto got{ready_payload(TRY(poll("poll")))}) {
            TRY(end_future());
            return operand{*got};
        }
        DISCARD(TRY(comptime_suspend(pending, {}, cleanup)));
    }

    // A future that finished anyway gives its output, and one that stopped ends this body
    while (true) {
        const auto stopped{ready_payload(TRY(poll("poll_cancel")))};
        if (!stopped) {
            DISCARD(TRY(comptime_suspend(pending, {}, true)));
            continue;
        }
        TRY(end_future());
        const auto outcome{known_as<ip::union_value>(pool, *stopped)};
        if (outcome && outcome->active_field == "some") {
            return operand{outcome->payload.front()};
        }
        DISCARD(TRY(a_.analyze_body(cancel_body)));
        if (!a_.jump_) {
            a_.jump_ = jump{.what = jump::kind::RETURN, .target = {}, .value = a_.void_value()};
        }
        a_.frame_cancelled_ = true;
        return operand{pool.intern(ip::undefined_value{}, output)};
    }
}

auto generators::ended_frame(generator_info& gen, const source& src) -> result<operand> {
    auto&       resumed{*gen.resumed};
    const auto& un{resumed.get_data().as<types::union_t>()};
    // A generator gives `.none`, and a future is ready with `.none`
    if (!gen.context) {
        return initializers{a_}.union_of(
            resumed, named_field(un.field_names, "none"), a_.void_value(), src);
    }
    const auto ready{named_field(un.field_names, "ready")};
    auto&      option{*un.fields[ready]};
    const auto none{TRY(initializers{a_}.union_of(
        option,
        named_field(option.get_data().as<types::union_t>().field_names, "none"),
        a_.void_value(),
        src))};
    return initializers{a_}.union_of(resumed, ready, none, src);
}

auto generators::finished_frame(generator_info& gen, result<operand> output, const source& src)
    -> result<operand> {
    if (!output) { return output; }
    if (gen.kind != frame_kind::ASYNC || a_.frame_cancelled_) { return ended_frame(gen, src); }
    auto&       resumed{*gen.resumed};
    const auto& un{resumed.get_data().as<types::union_t>()};
    const auto  ready{named_field(un.field_names, "ready")};
    auto&       option{*un.fields[ready]};
    const auto  given{TRY(a_.coerce_to(*output, *gen.yields, src, {}))};
    const auto  some{TRY(initializers{a_}.union_of(
        option,
        named_field(option.get_data().as<types::union_t>().field_names, "some"),
        given,
        src))};
    return initializers{a_}.union_of(resumed, ready, some, src);
}

} // namespace ghoti::sema::analysis
