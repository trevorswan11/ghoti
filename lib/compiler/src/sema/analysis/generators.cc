#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/gir/builder.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/split.hh"
#include "compiler/ip/pool.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/instance.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"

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
[[nodiscard]] auto holds_frame(const sema::type& type, const sema::type& frame) -> bool {
    if (&type == &frame) { return true; }
    if (const auto settled{type.get_data().as_opt<sema::types::frame_t>()}) {
        const auto layout{settled->storage->layout};
        return layout && holds_frame(*layout, frame);
    }
    if (const auto st{type.get_data().as_opt<sema::types::struct_t>()}) {
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (holds_frame(st->type_at(i), frame)) { return true; }
        }
        return false;
    }
    if (const auto arr{type.get_data().as_opt<sema::types::array>()}) {
        return holds_frame(arr->underlying, frame);
    }
    return false;
}

// `.none` of `option`, built where `b` emits since an aggregate constant is no operand
[[nodiscard]] auto emit_none(gir::builder& b, sema::type& option) -> gir::value {
    const auto& ut{option.get_data().as<sema::types::union_t>()};
    const auto  slot{b.emit_alloca(option)};
    DISCARD(b.emit_set_union_tag(gir::value{slot, option},
                                 static_cast<u32>(named_field(ut.field_names, "none"))));
    return gir::value{b.emit_load(slot, option), option};
}

} // namespace

auto analyzer::generator_type(sema::type& frame, sema::type& yields, const source& src)
    -> result<gsl::not_null<sema::type*>> {
    const auto ctor{TRY(comp_.prelude_decl("Generator", u_, src))};
    const auto generic{ctor.as_opt<generic_ref>()};
    ASSERT(generic, "`builtin.Generator` is a generic function");
    std::vector<call_arg> args;
    args.emplace_back(call_arg{.value = operand{interned_type(frame)}});
    args.emplace_back(call_arg{.value = operand{interned_type(yields)}});
    const auto made{TRY(call_generic(*generic->fn, std::move(args), src, src))};
    const auto index{comptime_value(made)};
    ASSERT(index && comp_.constants().is_type(*index), "`builtin.Generator(F, T)` is a type");
    auto& type{comp_.constants().type_at(*index)};
    TRY(comp_.require_fields(u_, src, type));
    return &type;
}

auto compilation::make_generator(analyzer&        sig,
                                 const unit&      u,
                                 std::string_view name,
                                 sema::type&      yields,
                                 const source&    src) -> result<gsl::not_null<generator_info*>> {
    const auto kind{yields.get_kind()};
    if (kind == sema::type_kind::AUTO) {
        return report(u,
                      src,
                      sema::error::TYPE_MISMATCH,
                      "A `gen fn` names the type it yields, which its body can't infer");
    }
    if (kind == sema::type_kind::VOID_ || kind == sema::type_kind::NORETURN ||
        !sema::is_value_type(kind) || sema::is_comptime_numeric(kind) ||
        sema::holds_type_values(yields)) {
        return report(u,
                      src,
                      sema::error::TYPE_MISMATCH,
                      fmt::format("A `gen fn` yields values at runtime, which '{}' has none of",
                                  ctx_.type_display_name(yields)));
    }

    auto& frame{ctx_.make_frame(name)};
    auto& option{*TRY(sig.option_type(yields, src))};
    auto& made{*TRY(sig.generator_type(frame, yields, src))};
    auto& info{*arena_.make<generator_info>(generator_info{
        .yields = &yields,
        .option = &option,
        .frame  = &frame,
        .type   = &made,
        .resume_symbol =
            fmt::format("{}.resume.{}", name, frame.get_data().as<sema::types::frame_t>().id),
    })};
    generators_.emplace(&frame, &info);
    return &info;
}

auto compilation::generator_of(const sema::type& frame) const -> stdx::option<generator_info&> {
    if (const auto found{generators_.find(&frame)}; found != generators_.end()) {
        return *found->second;
    }
    return stdx::none;
}

auto compilation::settle_on_demand(instance& fn) -> void {
    auto& gen{*fn.generator};
    gen.frame->get_data().as<sema::types::frame_t>().storage->on_demand = [this, &fn] {
        auto& frame{*fn.generator->frame};
        if (!fn.analyzed) { DISCARD(analyze_body(fn)); }
        if (sema::frame_layout(frame)) { return; }

        // Measured while its own body is analyzed, or after that failed: it's empty, and wrong
        if (fn.analyzed && !fn.generator->failed) {
            DISCARD(report(*fn.owner,
                           fn.owner->uir->src_of(fn.func),
                           sema::error::TYPE_MISMATCH,
                           fmt::format("'{}' needs its own size while its body is analyzed",
                                       fn.source_name.empty() ? fn.symbol : fn.source_name)));
        }
        sema::settle_frame(frame, ctx_.get_tuple({}, true));
    };
}

auto compilation::analyze_generator(instance& fn, gir::function& constructor) -> result<void> {
    auto&       gen{*fn.generator};
    const auto& src{fn.owner->uir->src_of(fn.func)};
    // A closure's environment is an argument like any other, kept in the frame first
    std::vector<gsl::not_null<sema::type*>> arguments;
    if (fn.env) {
        arguments.emplace_back(fn.type->get_data().as<sema::types::function>().params[0]);
    }
    arguments.insert(arguments.end(), fn.params.begin(), fn.params.end());

    auto& address{ctx_.get_pointer(sema::types::mut::MUTABLE, ctx_.get_int(8, false))};
    auto& boolean{ctx_.get_builtin_resolved_type(sema::type_kind::BOOL)};
    // A function type keeps its parameter list, so the list lives in the pool
    auto call_params{ctx_.pool.get_many_unsafe(2)};
    call_params[0] = &address;
    call_params[1] = &boolean;
    auto& resume_type{
        ctx_.get_function(call_params, *gen.option, false, ast::calling_convention::AUTO, false)};

    // The body suspends at each `yield`, and is split into what `@resume` calls
    auto body_params{ctx_.pool.get_many_unsafe(2 + arguments.size())};
    body_params[0] = &address;
    body_params[1] = &boolean;
    for (usize i{0}; i < arguments.size(); ++i) { body_params[2 + i] = arguments[i]; }
    auto& body_type{
        ctx_.get_function(body_params, *gen.option, false, ast::calling_convention::AUTO, false)};
    gir::function body{arena_, constants(), fmt::format("{}.body", fn.symbol), body_type};
    {
        analyzer a{*this, *fn.owner, fn, body};
        a.generate(gen);
        if (const auto analyzed{a.analyze_function()}; !analyzed) {
            gen.failed = true;
            return stdx::err{analyzed.error()};
        }
    }

    auto& resume{gir_.add_function(gen.resume_symbol, resume_type)};
    resume.set_calling_conv(ast::calling_convention::AUTO);
    resume.set_source_file(fn.owner->source->path.string());
    DISCARD(resume.add_param("frame", address));
    DISCARD(resume.add_param("cancelling", boolean));
    auto&      option{*gen.option};
    const auto split{
        gir::split(body, resume, ctx_, [&](gir::builder& b) { return emit_none(b, option); })};
    if (holds_frame(split.layout, *gen.frame)) {
        gen.failed = true;
        return report(*fn.owner,
                      src,
                      sema::error::TYPE_MISMATCH,
                      fmt::format("'{}' keeps a generator of its own across a `yield`, so its "
                                  "frame would hold itself",
                                  fn.source_name.empty() ? fn.symbol : fn.source_name));
    }
    // Measured while the body was analyzed, it already reported why and settled as empty
    if (gen.frame->get_data().as<sema::types::frame_t>().storage->layout) {
        return stdx::err{stop::POISON};
    }
    sema::settle_frame(*gen.frame, split.layout);

    // A call starts the frame at state 0 with the arguments in their fields
    gir::builder b{constructor, constructor.add_segment()};
    auto&        made{*gen.type};
    const auto   slot{b.emit_alloca(made)};
    DISCARD(b.emit_store(slot, gir::value{constants().intern(ip::zero_value{}, made), made}));
    const auto& fields{made.get_data().as<sema::types::struct_t>()};
    auto&       usize_type{ctx_.get_builtin_resolved_type(sema::type_kind::USIZE)};
    const auto  frame_at{b.emit_get_element_ptr(
        gir::value{slot, made},
        {gir::value{constants().intern(u64{named_field(fields.field_names, "frame")}, usize_type),
                    usize_type}},
        *gen.frame)};
    for (usize i{0}; i < arguments.size(); ++i) {
        auto&      type{*arguments[i]};
        const auto name{fn.env && i == 0 ? std::string{"env"} : fmt::format("arg.{}", i)};
        const auto param{constructor.add_param(name, type).id};
        const auto field{b.emit_get_element_ptr(
            gir::value{frame_at, split.layout},
            {gir::value{constants().intern(u64{split.param_fields[i]}, usize_type), usize_type}},
            type)};
        DISCARD(b.emit_store(field, gir::value{param, type}));
    }
    DISCARD(b.emit_return(gir::value{b.emit_load(slot, made), made}));
    return {};
}

auto analyzer::finish_generator() -> void {
    auto&       ctx{comp_.ctx()};
    auto&       state_type{ctx.get_int(32, false)};
    const auto& frame{*gir_fn_->get_params().front()};
    const auto  state{builder_.emit_cast(gir::instruction_kind::PTR_CAST,
                                         gir::value{frame.id, frame.type},
                                         ctx.get_pointer(sema::types::mut::MUTABLE, state_type))};
    DISCARD(builder_.emit_store(
        state,
        constant(comp_.constants().intern(u64{gir::FRAME_FINISHED}, state_type), state_type)));

    DISCARD(builder_.emit_return(emit_none(builder_, *generating_->option)));
}

auto analyzer::analyze_gen_yield(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  operand_ref{*rec.ref_field()};
    const auto  cancel_body{rec.body_field()};
    if (!generating_) {
        return comp_.report(
            u_, src, sema::error::NOT_IMPLEMENTED, "This `gen fn` is not implemented yet");
    }
    if (is_comptime()) {
        return comp_.report(
            u_, src, sema::error::COMPTIME_EVALUATION_FAILED, "A generator runs only at runtime");
    }

    auto&       gen{*generating_};
    const auto  value{TRY(resolve_value(operand_ref, src))};
    const auto  yielded{TRY(coerce_to(value, *gen.yields, src, {}))};
    const auto& ut{gen.option->get_data().as<sema::types::union_t>()};
    const auto  some{TRY(as_runtime(
        TRY(union_of(*gen.option, named_field(ut.field_names, "some"), yielded, src)), src))};

    const auto resume{new_segment()};
    const auto cancel{new_segment()};
    DISCARD(builder_.emit_suspend(some, resume, cancel));

    // Dropping the generator here runs the defers pending at this `yield`, then it's finished
    switch_to(cancel);
    DISCARD(TRY(analyze_body(cancel_body)));
    if (!terminated()) { finish_generator(); }

    switch_to(resume);
    return void_value();
}

auto analyzer::builtin_resume(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(expect_arity(args, 2, src));
    const auto frame{TRY(resolve_value(args[0], src))};
    const auto pointee{sema::pointee_of(type_of(frame))};
    const auto gen{pointee ? comp_.generator_of(*pointee) : stdx::none};
    if (!gen) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("`@resume` takes the address of a generator's frame, not "
                                        "'{}'",
                                        comp_.ctx().type_display_name(type_of(frame))));
    }
    TRY(require_runtime(src));

    auto&      ctx{comp_.ctx()};
    auto&      boolean{builtin(sema::type_kind::BOOL)};
    const auto cancelling{
        TRY(as_runtime(TRY(coerce_to(TRY(resolve_value(args[1], src)),
                                     boolean,
                                     src,
                                     {.what = use_site::kind::ARGUMENT, .arg_index = 2})),
                       src))};
    auto&      address{ctx.get_pointer(sema::types::mut::MUTABLE, ctx.get_int(8, false))};
    const auto at{
        builder_.emit_cast(gir::instruction_kind::PTR_CAST, TRY(as_runtime(frame, src)), address)};
    const auto resumed{builder_.emit_call(
        gen->resume_symbol, {gir::value{at, address}, cancelling}, *gen->option)};
    ASSERT(resumed, "a resume gives an `Option`");
    return operand{gir::value{*resumed, *gen->option}};
}

} // namespace ghoti::sema::analysis
