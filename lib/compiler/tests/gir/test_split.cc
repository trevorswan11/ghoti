#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/codegen/target.hh"
#include "compiler/gir/builder.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/layout.hh"
#include "compiler/gir/module.hh"
#include "compiler/gir/split.hh"
#include "compiler/gir/verifier.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/frame_types.hh"
#include "compiler/target/layout.hh"
#include "compiler/types/aggregates.hh"
#include "compiler/types/ownership.hh"
#include "compiler/types/type.hh"
#include "helpers/analysis.hh"
#include "helpers/codegen.hh"
#include "helpers/common.hh"
#include "helpers/gir.hh"

namespace ghoti::tests {

namespace {

using gir::instruction_kind;
using gir::local_id;
using gir::value;

// Builds bodies with suspends in a module of their own, and splits them into another
struct split_fixture {
    explicit split_fixture(sema::context& context)
        : ctx{context}, i32{ctx.get_int(32, true)},
          boolean{ctx.get_builtin_resolved_type(types::type_kind::BOOL)},
          address{ctx.get_pointer(types::mut::MUTABLE, ctx.get_int(8, false))} {}

    // A body taking the frame, the cancelling flag, then `params`, and returning an `i32`
    auto make_body(gir::module_t& mod, std::initializer_list<types::type*> params)
        -> gir::function& {
        // A function type keeps its parameter list, so the list lives in the pool
        auto types{ctx.pool.get_many_unsafe(2 + params.size())};
        types[0] = &address;
        types[1] = &boolean;
        for (usize i{0}; const auto param : params) { types[2 + i++] = param; }
        auto& fn{mod.add_function(
            "body", ctx.get_function(types, i32, false, ast::calling_convention::C, false))};
        DISCARD(fn.add_param("frame", address));
        DISCARD(fn.add_param("cancelling", boolean));
        for (usize i{0}; i < params.size(); ++i) {
            DISCARD(fn.add_param(fmt::format("p{}", i), *types[i + 2]));
        }
        return fn;
    }

    auto make_out(gir::module_t& mod) -> gir::function& {
        auto types{ctx.pool.get_many_unsafe(2)};
        types[0] = &address;
        types[1] = &boolean;
        auto& fn{mod.add_function(
            "resume", ctx.get_function(types, i32, false, ast::calling_convention::C, false))};
        DISCARD(fn.add_param("frame", address));
        DISCARD(fn.add_param("cancelling", boolean));
        return fn;
    }

    [[nodiscard]] auto number(i64 n) -> value { return value::constant(ctx.pool.intern(), n, i32); }
    [[nodiscard]] auto param(usize i) -> value {
        return value{local_id::make_param(i), i == 1 ? boolean : i == 0 ? address : i32};
    }
    [[nodiscard]] auto local(local_id id) -> value { return value{id, i32}; }

    sema::context& ctx;
    types::type&   i32;
    types::type&   boolean;
    types::type&   address;
};

// `n` stored in a slot, `n + 1` kept in a temporary, then one suspend: resuming gives the sum
auto build_one_suspend(split_fixture& f, gir::function& fn) -> void {
    auto&        start{fn.add_segment()};
    auto&        resumed{fn.add_segment()};
    auto&        cancelled{fn.add_segment()};
    gir::builder b{fn, start};
    const auto   slot{b.emit_alloca(f.i32)};
    DISCARD(b.emit_store(slot, f.param(2)));
    const auto kept{b.emit_binary(instruction_kind::ADD, f.param(2), f.number(1), f.i32)};
    DISCARD(b.emit_binary(instruction_kind::MUL, f.param(2), f.number(3), f.i32));
    DISCARD(b.emit_suspend(f.number(-1), resumed.get_id(), cancelled.get_id()));

    b.set_segment(resumed);
    const auto loaded{b.emit_load(slot, f.i32)};
    const auto sum{b.emit_binary(instruction_kind::ADD, f.local(loaded), f.local(kept), f.i32)};
    DISCARD(b.emit_return(f.local(sum)));

    b.set_segment(cancelled);
    DISCARD(b.emit_return(f.number(-2)));
}

// A loop counting a slot up to `n`, suspending once per step; the end adds `n * 10`
auto build_counting_loop(split_fixture& f, gir::function& fn) -> void {
    auto&        start{fn.add_segment()};
    auto&        head{fn.add_segment()};
    auto&        step{fn.add_segment()};
    auto&        done{fn.add_segment()};
    auto&        cancelled{fn.add_segment()};
    gir::builder b{fn, start};
    const auto   counter{b.emit_alloca(f.i32)};
    DISCARD(b.emit_store(counter, f.number(0)));
    const auto base{b.emit_binary(instruction_kind::MUL, f.param(2), f.number(10), f.i32)};
    DISCARD(b.emit_goto(head.get_id()));

    b.set_segment(head);
    const auto at{b.emit_load(counter, f.i32)};
    const auto more{b.emit_binary(instruction_kind::LT, f.local(at), f.param(2), f.boolean)};
    DISCARD(b.emit_cond_goto(value{more, f.boolean}, step.get_id(), done.get_id()));

    b.set_segment(step);
    const auto next{b.emit_binary(instruction_kind::ADD, f.local(at), f.number(1), f.i32)};
    DISCARD(b.emit_store(counter, f.local(next)));
    DISCARD(b.emit_suspend(f.number(-1), head.get_id(), cancelled.get_id()));

    b.set_segment(done);
    const auto last{b.emit_load(counter, f.i32)};
    const auto total{b.emit_binary(instruction_kind::ADD, f.local(base), f.local(last), f.i32)};
    DISCARD(b.emit_return(f.local(total)));

    b.set_segment(cancelled);
    DISCARD(b.emit_return(f.number(-2)));
}

[[nodiscard]] auto count_of(const gir::function& fn, instruction_kind kind) -> usize {
    usize count{0};
    for (const auto seg : fn.get_segments()) {
        for (const auto inst : seg->get_instructions()) { count += inst->kind == kind ? 1 : 0; }
    }
    return count;
}

} // namespace

TEST_CASE("the split keeps only what lives across a suspend") {
    auto          program{helpers::analyze_source("")};
    auto&         ctx{*program->ctx};
    auto&         root{program->out->gir->get_ast_module()};
    split_fixture f{ctx};
    gir::module_t bodies{root, ctx.arena, ctx.pool.intern()};
    gir::module_t split_mod{root, ctx.arena, ctx.pool.intern()};
    auto&         body{f.make_body(bodies, {&f.i32})};
    build_one_suspend(f, body);

    auto&      out{f.make_out(split_mod)};
    const auto frame{gir::split(body, out, sema::context_frame_types{ctx})};
    CHECK(frame.resume_points == 1);
    CHECK(frame.param_fields == std::vector<u32>{1});

    // The state, the parameter, the slot and `n + 1`, but not `n * 3`
    const auto tuple{types::tuple_of(frame.layout)};
    REQUIRE(tuple);
    CHECK(tuple->fields.size() == 4);
    CHECK(tuple->is_c_abi);

    CHECK(count_of(out, instruction_kind::SUSPEND) == 0);
    CHECK(count_of(out, instruction_kind::ALLOCA) == 0);
    CHECK(gir::format_violations(gir::verify(split_mod)).empty());
    CHECK_FALSE(gir::format_violations(gir::verify(bodies)).empty());
}

TEST_CASE("the verifier rejects a suspend the split didn't rewrite") {
    auto          program{helpers::analyze_source("")};
    auto&         ctx{*program->ctx};
    auto&         root{program->out->gir->get_ast_module()};
    split_fixture f{ctx};
    gir::module_t bodies{root, ctx.arena, ctx.pool.intern()};
    build_one_suspend(f, f.make_body(bodies, {&f.i32}));
    CHECK(gir::format_violations(gir::verify(bodies))
              .contains("a suspend that `split` didn't rewrite"));
}

TEST_CASE("a slot whose address escapes is kept even when no load follows a suspend") {
    auto          program{helpers::analyze_source("")};
    auto&         ctx{*program->ctx};
    auto&         root{program->out->gir->get_ast_module()};
    split_fixture f{ctx};
    gir::module_t bodies{root, ctx.arena, ctx.pool.intern()};
    gir::module_t split_mod{root, ctx.arena, ctx.pool.intern()};
    auto&         body{f.make_body(bodies, {})};

    auto&        start{body.add_segment()};
    auto&        resumed{body.add_segment()};
    gir::builder b{body, start};
    const auto   slot{b.emit_alloca(f.i32)};
    DISCARD(b.emit_cast(instruction_kind::INT_FROM_PTR,
                        value{slot, f.i32},
                        ctx.get_builtin_resolved_type(types::type_kind::USIZE)));
    const auto unused{b.emit_alloca(f.i32)};
    DISCARD(b.emit_store(unused, f.number(4)));
    DISCARD(b.emit_suspend(f.number(-1), resumed.get_id(), resumed.get_id()));
    b.set_segment(resumed);
    DISCARD(b.emit_return(f.number(0)));

    const auto frame{gir::split(body, f.make_out(split_mod), sema::context_frame_types{ctx})};
    CHECK(UNWRAP(types::tuple_of(frame.layout)).fields.size() == 2);
    CHECK(gir::format_violations(gir::verify(split_mod)).empty());
}

TEST_CASE("an address into a slot that outlives a suspend keeps the slot and the address") {
    auto          program{helpers::analyze_source("")};
    auto&         ctx{*program->ctx};
    auto&         root{program->out->gir->get_ast_module()};
    split_fixture f{ctx};
    gir::module_t bodies{root, ctx.arena, ctx.pool.intern()};
    gir::module_t split_mod{root, ctx.arena, ctx.pool.intern()};
    auto&         body{f.make_body(bodies, {})};

    auto&        start{body.add_segment()};
    auto&        resumed{body.add_segment()};
    auto&        cancelled{body.add_segment()};
    gir::builder b{body, start};
    const auto   slot{b.emit_alloca(f.i32)};
    const auto   address{b.emit_cast(instruction_kind::PTR_CAST, value{slot, f.i32}, f.address)};
    DISCARD(b.emit_suspend(f.number(-1), resumed.get_id(), cancelled.get_id()));
    b.set_segment(resumed);
    DISCARD(b.emit_store(value{address, f.i32}, f.number(7)));
    DISCARD(b.emit_return(f.local(b.emit_load(slot, f.i32))));
    b.set_segment(cancelled);
    DISCARD(b.emit_return(f.number(0)));

    // The state, the slot, and the address as any pointer
    const auto frame{gir::split(body, f.make_out(split_mod), sema::context_frame_types{ctx})};
    const auto tuple{UNWRAP(types::tuple_of(frame.layout))};
    REQUIRE(tuple.fields.size() == 3);
    CHECK(tuple.fields[1].get() == &f.i32);
    CHECK(tuple.fields[2].get() == &f.address);
    CHECK(gir::format_violations(gir::verify(split_mod)).empty());
}

TEST_CASE("a suspend dumps its value and both targets") {
    auto          program{helpers::analyze_source("")};
    auto&         ctx{*program->ctx};
    split_fixture f{ctx};
    gir::module_t bodies{program->out->gir->get_ast_module(), ctx.arena, ctx.pool.intern()};
    auto&         body{f.make_body(bodies, {&f.i32})};
    build_one_suspend(f, body);
    CHECK(helpers::dump_gir(body).contains("suspend -1, resume seg 1, cancel seg 2"));
}

TEST_CASE("a frame measures as the layout its split settled on") {
    auto          program{helpers::analyze_source("")};
    auto&         ctx{*program->ctx};
    auto&         root{program->out->gir->get_ast_module()};
    split_fixture f{ctx};
    gir::module_t bodies{root, ctx.arena, ctx.pool.intern()};
    gir::module_t split_mod{root, ctx.arena, ctx.pool.intern()};
    auto&         body{f.make_body(bodies, {&f.i32})};
    build_one_suspend(f, body);
    const auto frame{gir::split(body, f.make_out(split_mod), sema::context_frame_types{ctx})};

    auto& made{ctx.make_frame("count")};
    CHECK_FALSE(types::frame_layout(made));
    CHECK(made.to_string() == "@Frame(count)");
    CHECK(&made != &ctx.make_frame("count"));
    types::settle_frame(made, frame.layout);

    const auto layout{target::type_layout::resolve(ctx.target_opts.triple_str)};
    CHECK(gir::size_of(made, layout) == 16);
    CHECK(gir::align_of(made, layout) == 4);
    CHECK(gir::size_of(made, layout) == gir::size_of(frame.layout, layout));
}

TEST_CASE("a split body runs to the end over several calls, and cancels at a suspend") {
    constexpr std::string_view program{R"(
        const Frame = extern struct { state: u32, n: i32, rest: [8]u64 };
        extern const resume_body: extern fn(frame: ^mut Frame, cancelling: bool): i32;

        pub const main = fn(): i32 {
            let mut f: Frame = .{ .state = 0, .n = 5, .rest = undefined };
            let mut calls: i32 = 0;
            let mut result: i32 = -1;
            while (result == -1) {
                result = resume_body(^mut f, false);
                calls += 1;
            }

            let mut g: Frame = .{ .state = 0, .n = 5, .rest = undefined };
            _ = resume_body(^mut g, false);
            let cancelled = resume_body(^mut g, true);
            return result + calls + (if (cancelled == -2) 100 else 0);
        };
    )"};

    // 5 * 10 + 5 after 6 calls, and the cancelled run's -2
    CHECK(helpers::compile_and_run_edited(program, [](gir::module_t& mod, sema::context& ctx) {
              split_fixture f{ctx};
              gir::module_t bodies{mod.get_ast_module(), ctx.arena, ctx.pool.intern()};
              auto&         body{f.make_body(bodies, {&f.i32})};
              build_counting_loop(f, body);
              for (const auto fn : mod.get_functions()) {
                  if (fn->get_name() != "resume_body") { continue; }
                  fn->set_linkage(gir::linkage::INTERNAL);
                  const auto frame{gir::split(body, *fn, sema::context_frame_types{ctx})};
                  CHECK(frame.resume_points == 1);
                  CHECK(UNWRAP(types::tuple_of(frame.layout)).fields.size() == 4);
              }
              CHECK(gir::format_violations(gir::verify(mod)).empty());
          }) == 161);
}

TEST_CASE("what two branches keep across their suspends shares one space") {
    auto          program{helpers::analyze_source("")};
    auto&         ctx{*program->ctx};
    auto&         root{program->out->gir->get_ast_module()};
    split_fixture f{ctx};
    gir::module_t bodies{root, ctx.arena, ctx.pool.intern()};
    gir::module_t split_mod{root, ctx.arena, ctx.pool.intern()};
    auto&         body{f.make_body(bodies, {&f.i32})};
    auto&         bytes{ctx.get_array(types::mut::MUTABLE, false, 5, ctx.get_int(8, false))};

    // The left branch keeps a temporary, and the right a 5-byte slot
    auto&        start{body.add_segment()};
    auto&        left{body.add_segment()};
    auto&        left_resumed{body.add_segment()};
    auto&        right{body.add_segment()};
    auto&        right_resumed{body.add_segment()};
    auto&        cancelled{body.add_segment()};
    gir::builder b{body, start};
    const auto   positive{b.emit_binary(instruction_kind::GT, f.param(2), f.number(0), f.boolean)};
    DISCARD(b.emit_cond_goto(value{positive, f.boolean}, left.get_id(), right.get_id()));

    b.set_segment(left);
    const auto doubled{b.emit_binary(instruction_kind::MUL, f.param(2), f.number(2), f.i32)};
    DISCARD(b.emit_suspend(f.number(-1), left_resumed.get_id(), cancelled.get_id()));
    b.set_segment(left_resumed);
    DISCARD(b.emit_return(f.local(doubled)));

    b.set_segment(right);
    const auto slot{b.emit_alloca(bytes)};
    DISCARD(b.emit_suspend(f.number(-1), right_resumed.get_id(), cancelled.get_id()));
    b.set_segment(right_resumed);
    DISCARD(b.emit_load(slot, bytes));
    DISCARD(b.emit_return(f.number(3)));

    b.set_segment(cancelled);
    DISCARD(b.emit_return(f.number(-2)));

    const auto layout{target::type_layout::resolve(ctx.target_opts.triple_str)};
    const auto measure{[&](const types::type& type) -> stdx::option<gir::measured> {
        return gir::measured{.size  = gir::size_of(type, layout),
                             .align = gir::align_of(type, layout)};
    }};

    // Unmeasured, each keeps a field of its own
    gir::module_t apart_mod{root, ctx.arena, ctx.pool.intern()};
    const auto    apart{gir::split(body, f.make_out(apart_mod), sema::context_frame_types{ctx})};
    CHECK(UNWRAP(types::tuple_of(apart.layout)).fields.size() == 4);

    // Measured, they share a space laid out as the `i32` padded to 8 bytes
    const auto frame{
        gir::split(body, f.make_out(split_mod), sema::context_frame_types{ctx}, {}, measure)};
    const auto tuple{UNWRAP(types::tuple_of(frame.layout))};
    REQUIRE(tuple.fields.size() == 3);
    const auto space{UNWRAP(types::tuple_of(*tuple.fields[2]))};
    REQUIRE(space.fields.size() == 2);
    CHECK(space.fields[0].get() == &f.i32);
    CHECK(gir::size_of(*tuple.fields[2], layout) == 8);
    CHECK(gir::size_of(frame.layout, layout) == 16);
    CHECK(gir::format_violations(gir::verify(split_mod)).empty());
}

TEST_CASE("what lives together across a suspend keeps a space each") {
    auto          program{helpers::analyze_source("")};
    auto&         ctx{*program->ctx};
    auto&         root{program->out->gir->get_ast_module()};
    split_fixture f{ctx};
    gir::module_t bodies{root, ctx.arena, ctx.pool.intern()};
    gir::module_t split_mod{root, ctx.arena, ctx.pool.intern()};
    auto&         body{f.make_body(bodies, {&f.i32})};
    build_one_suspend(f, body);

    const auto layout{target::type_layout::resolve(ctx.target_opts.triple_str)};
    const auto measure{[&](const types::type& type) -> stdx::option<gir::measured> {
        return gir::measured{.size  = gir::size_of(type, layout),
                             .align = gir::align_of(type, layout)};
    }};
    const auto frame{
        gir::split(body, f.make_out(split_mod), sema::context_frame_types{ctx}, {}, measure)};
    CHECK(UNWRAP(types::tuple_of(frame.layout)).fields.size() == 4);
    CHECK(gir::format_violations(gir::verify(split_mod)).empty());
}

} // namespace ghoti::tests
