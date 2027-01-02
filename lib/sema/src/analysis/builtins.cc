#include <algorithm>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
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
#include "ast/id.hh"
#include "atomics.hh"
#include "bounded_bodies.hh"
#include "conformance.hh"
#include "dyn.hh"
#include "entry.hh"
#include "generators.hh"
#include "generics.hh"
#include "gir/checks.hh"
#include "gir/entry.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "init.hh"
#include "math.hh"
#include "module/sema/error.hh"
#include "packed.hh"
#include "reflection.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/nominal.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/peer_type.hh"
#include "sema/std_names.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/int128.hh"
#include "syntax/builtins.hh"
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
#include "types/type.hh"
#include "types/vectors.hh"
#include "vectors.hh"

namespace ghoti::sema::analysis {

namespace {

constexpr std::string_view DEFAULT_COMPILE_ERROR{"compilation aborted by @compileError"};
constexpr std::string_view DEFAULT_ASSERT_FAILURE{"Compile-time assertion failed"};
// The deepest `@setEvalRecursionLimit` goes, since compile-time calls nest on the native stack
constexpr usize MAX_EVAL_RECURSION{1'000};

// The text of a string literal argument, none for any other argument
[[nodiscard]] auto string_literal(const module_t& m, gsl::span<const ref> args, usize index)
    -> stdx::option<std::string_view> {
    if (args.size() <= index) { return stdx::none; }
    const auto inst{as_inst(args[index])};
    if (!inst || m.tag_of(*inst) != tag::str) { return stdx::none; }
    return m.string(m.data_of(*inst).str);
}

} // namespace

namespace {

// Where a math or target builtin's value arguments start, none for a builtin that may take types
[[nodiscard]] auto value_args_from(syntax::builtin_t which) noexcept -> stdx::option<usize> {
    using syntax::builtin_t;
    switch (which) {
    case builtin_t::MUL_ADD:                  return 1UZ;
    case builtin_t::CLZ:
    case builtin_t::CTZ:
    case builtin_t::POP_COUNT:
    case builtin_t::BYTE_SWAP:
    case builtin_t::BIT_REVERSE:
    case builtin_t::SQRT:
    case builtin_t::SIN:
    case builtin_t::COS:
    case builtin_t::TAN:
    case builtin_t::EXP:
    case builtin_t::EXP2:
    case builtin_t::LOG:
    case builtin_t::LOG2:
    case builtin_t::LOG10:
    case builtin_t::FLOOR:
    case builtin_t::CEIL:
    case builtin_t::TRUNC:
    case builtin_t::ABS:
    case builtin_t::MIN:
    case builtin_t::MAX:
    case builtin_t::DIV_TRUNC:
    case builtin_t::DIV_FLOOR:
    case builtin_t::DIV_EXACT:
    case builtin_t::REM:
    case builtin_t::MOD:
    case builtin_t::ADD_WITH_OVERFLOW:
    case builtin_t::SUB_WITH_OVERFLOW:
    case builtin_t::MUL_WITH_OVERFLOW:
    case builtin_t::SHL_WITH_OVERFLOW:
    case builtin_t::TARGET_TRIPLE:
    case builtin_t::TARGET_OS:
    case builtin_t::TARGET_ARCH:
    case builtin_t::TARGET_ABI:
    case builtin_t::TARGET_FAMILY:
    case builtin_t::OPTIMIZE_MODE:
    case builtin_t::RUNTIME_SAFETY:
    case builtin_t::BRANCH_HINT:
    case builtin_t::SET_RUNTIME_SAFETY:
    case builtin_t::TARGET_ENDIAN:
    case builtin_t::TARGET_PTR_BITS:
    case builtin_t::SET_EVAL_RECURSION_LIMIT:
    case builtin_t::SET_EVAL_UNROLL_LIMIT:
    case builtin_t::SET_EVAL_FRAME_LIMIT:
    case builtin_t::RETURN_ADDRESS:
    case builtin_t::SPIN_LOOP_HINT:
    case builtin_t::COMPTIME_ALLOC:
    case builtin_t::COMPTIME_FREE:
    case builtin_t::COMPTIME_SEED:            return 0UZ;
    default:                                  return stdx::none;
    }
}

} // namespace

auto analyzer::reject_type_arguments(syntax::builtin_t    which,
                                     gsl::span<const ref> args,
                                     const source&        src) -> result<void> {
    // Each argument was analyzed before the call, so resolving it again only reads its result
    for (const auto arg : args) {
        const auto value{TRY(resolve(arg, src))};
        const auto known{comptime_value(value)};
        if (!known || !comp_.constants().is_type(*known)) { continue; }
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_USED_AS_VALUE,
            fmt::format("'{}' expects a value, but was given the type '{}'",
                        syntax::builtin_name(which),
                        comp_.ctx().type_display_name(comp_.constants().type_at(*known))));
    }

    return {};
}

auto compile_error_message(const module_t& m, gsl::span<const ref> args) -> std::string {
    return std::string{string_literal(m, args, 0).value_or(DEFAULT_COMPILE_ERROR)};
}

auto analyzer::analyze_builtin(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto  which{static_cast<syntax::builtin_t>(rec.u32_field())};
    const auto  args{rec.refs_field()};
    const auto& src{src_of(inst)};
    using syntax::builtin_t;
    if (const auto first{value_args_from(which)}) {
        TRY(reject_type_arguments(which, args.subspan(std::min(*first, args.size())), src));
    }

    switch (which) {
    case builtin_t::COMPILE_ERROR: return builtin_compile_error(args, src);
    case builtin_t::COMPILE_LOG:   return builtin_compile_log(args, src);
    case builtin_t::SET_EVAL_RECURSION_LIMIT:
        return builtin_limit(args, src, eval_limit::RECURSION);
    case builtin_t::SET_EVAL_UNROLL_LIMIT: return builtin_limit(args, src, eval_limit::UNROLL);
    case builtin_t::SET_EVAL_FRAME_LIMIT:  return builtin_limit(args, src, eval_limit::FRAMES);
    case builtin_t::SIZE_OF:               return builtin_layout(args, src, true);
    case builtin_t::BIT_SIZE_OF:           return builtin_bit_size(args, src);
    case builtin_t::TYPE_NAME:             return builtin_type_name(args, src);
    case builtin_t::EMBED:                 return builtin_embed(args, src);
    case builtin_t::DYN_CAST:         return dyn_objects{*this}.builtin_dyn_cast(inst, args, src);
    case builtin_t::VALUE_TABLE:      return dyn_objects{*this}.builtin_value_table(args, src);
    case builtin_t::TAG_NAME:         return builtin_tag_name(args, src);
    case builtin_t::FIELD:            return builtin_field(args, src);
    case builtin_t::HAS_FIELD:
    case builtin_t::FIELD_TYPE:
    case builtin_t::FIELD_DEFAULT:
    case builtin_t::OFFSET_OF:
    case builtin_t::BIT_OFFSET_OF:    return builtin_field_query(which, args, src);
    case builtin_t::FIELD_PARENT_PTR: return builtin_field_parent_ptr(args, src);
    case builtin_t::TYPE_INFO:        return reflection{*this}.builtin_type_info(args, src);
    case builtin_t::ALIGN_OF:         return builtin_layout(args, src, false);
    case builtin_t::RETURN_ADDRESS:   return builtin_return_address(args, src);
    case builtin_t::COMPTIME_ALLOC:   return builtin_comptime_alloc(args, src);
    case builtin_t::COMPTIME_FREE:    return builtin_comptime_free(args, src);
    case builtin_t::COMPTIME_SEED:    {
        TRY(expect_arity(args, 0, src));
        return operand{
            comp_.constants().intern(comp_.ctx().comptime_seed, comp_.ctx().get_int(64, false))};
    }
    case builtin_t::ENTRY_MAIN:         return entry{*this}.builtin_entry_main(src);
    case builtin_t::ENTRY_TEST_RUNNER:  return entry{*this}.builtin_entry_test_runner(src);
    case builtin_t::TEST_FUNCTIONS:     return entry{*this}.builtin_test_functions(src);
    case builtin_t::EXPORT:             return entry{*this}.builtin_export(args, src);
    case builtin_t::SRC:                return entry{*this}.builtin_src(src);
    case builtin_t::SKIP:               return entry{*this}.builtin_skip(args, src);
    case builtin_t::EXPECT:             return builtin_expect(args, src, false);
    case builtin_t::REQUIRE:            return builtin_expect(args, src, true);
    case builtin_t::FAIL:               return builtin_fail(args, src);
    case builtin_t::ASSERT:             return builtin_assert(args, src, false);
    case builtin_t::VERIFY:             return builtin_assert(args, src, true);
    case builtin_t::TRAP:               return builtin_trap(src);
    case builtin_t::C_VA_START:
    case builtin_t::C_VA_COPY:
    case builtin_t::C_VA_END:
    case builtin_t::C_VA_ARG:           return builtin_c_va(which, args, src);
    case builtin_t::PANIC:              return builtin_panic(args, src);
    case builtin_t::IMPLEMENTS:         return builtin_implements(args, src);
    case builtin_t::INSTANCE_OF:        return builtin_instance_of(args, src);
    case builtin_t::AS:                 return builtin_as(inst, args, src);
    case builtin_t::THIS:               return builtin_this(src);
    case builtin_t::INT:                return builtin_int_type(args, src);
    case builtin_t::CLZ:
    case builtin_t::CTZ:
    case builtin_t::POP_COUNT:
    case builtin_t::BYTE_SWAP:
    case builtin_t::BIT_REVERSE:        return math{*this}.builtin_bit_count(which, args, src);
    case builtin_t::ABS:                return math{*this}.builtin_abs(args, src);
    case builtin_t::MUL_ADD:            return math{*this}.builtin_mul_add(args, src);
    case builtin_t::ATOMIC_LOAD:
    case builtin_t::ATOMIC_STORE:
    case builtin_t::ATOMIC_RMW:
    case builtin_t::CMPXCHG_WEAK:
    case builtin_t::CMPXCHG_STRONG:
    case builtin_t::FENCE:              return atomics{*this}.builtin_atomic(which, args, src);
    case builtin_t::SPIN_LOOP_HINT:     return builtin_spin_loop_hint(args, src);
    case builtin_t::BRANCH_HINT:        return builtin_branch_hint(inst, args, src);
    case builtin_t::RESUME:             return generators{*this}.builtin_resume(args, src);
    case builtin_t::SET_RUNTIME_SAFETY: return builtin_set_runtime_safety(args, src);
    case builtin_t::RUNTIME_SAFETY:
        return operand{comp_.constants().intern(runtime_safety(), builtin(types::type_kind::BOOL))};
    case builtin_t::ADD_WITH_OVERFLOW:
    case builtin_t::SUB_WITH_OVERFLOW:
    case builtin_t::MUL_WITH_OVERFLOW:
    case builtin_t::SHL_WITH_OVERFLOW: return math{*this}.builtin_overflow(which, args, src);
    case builtin_t::MEMCPY:
    case builtin_t::MEMMOVE:
    case builtin_t::MEMSET:            return math{*this}.builtin_mem(which, args, src);
    case builtin_t::MIN:
    case builtin_t::MAX:
    case builtin_t::DIV_TRUNC:
    case builtin_t::DIV_FLOOR:
    case builtin_t::DIV_EXACT:
    case builtin_t::REM:
    case builtin_t::MOD:               return math{*this}.builtin_binary_math(which, args, src);
    case builtin_t::SQRT:
    case builtin_t::SIN:
    case builtin_t::COS:
    case builtin_t::TAN:
    case builtin_t::EXP:
    case builtin_t::EXP2:
    case builtin_t::LOG:
    case builtin_t::LOG2:
    case builtin_t::LOG10:
    case builtin_t::FLOOR:
    case builtin_t::CEIL:
    case builtin_t::TRUNC:             return math{*this}.builtin_float_math(which, args, src);
    case builtin_t::VECTOR:            return builtin_vector_type(args, src);
    case builtin_t::ENUM:              return synthesized{*this}.builtin_enum(inst, args, src);
    case builtin_t::STRUCT:            return synthesized{*this}.builtin_struct(inst, args, src);
    case builtin_t::UNION:             return synthesized{*this}.builtin_union(inst, args, src);
    case builtin_t::TUPLE:             return synthesized{*this}.builtin_tuple(args, src);
    case builtin_t::TARGET_OS:
    case builtin_t::TARGET_ARCH:
    case builtin_t::TARGET_ABI:
    case builtin_t::TARGET_FAMILY:
    case builtin_t::TARGET_ENDIAN:
    case builtin_t::TARGET_TRIPLE:
    case builtin_t::TARGET_PTR_BITS:
    case builtin_t::OPTIMIZE_MODE:     return builtin_target(which, src);
    case builtin_t::FLOAT:             return builtin_float_type(args, src);
    case builtin_t::POINTER:
    case builtin_t::REFERENCE:
    case builtin_t::SLICE:
    case builtin_t::ARRAY:             return builtin_shaped_type(which, args, src);
    case builtin_t::FN:                return builtin_fn_type(args, src);
    case builtin_t::ENUM_LITERAL:     return interned_type(builtin(types::type_kind::ENUM_LITERAL));
    case builtin_t::INT_CAST:
    case builtin_t::TRUNCATE:
    case builtin_t::BIT_CAST:
    case builtin_t::INT_FROM_BOOL:
    case builtin_t::BOOL_FROM_INT:
    case builtin_t::FROM_BACKING_INT:
    case builtin_t::BACKING_INT:
    case builtin_t::INT_FROM_FLOAT:
    case builtin_t::FLOAT_FROM_INT:
    case builtin_t::FLOAT_CAST:
    case builtin_t::PTR_CAST:
    case builtin_t::ALIGN_CAST:
    case builtin_t::PTR_FROM_INT:
    case builtin_t::INT_FROM_PTR:
    case builtin_t::CONST_CAST:
    case builtin_t::VOLATILE_CAST:
    case builtin_t::SLICE_FROM_PTR:
    case builtin_t::SPLAT:            return builtin_cast(inst, which, args);
    case builtin_t::REF_FROM_PTR:
        // AstGen lowers one given a value to a `ref_of`
        TRY(expect_arity(args, 1, src));
        return report_not_a_pointer(src);
    case builtin_t::REDUCE:        return vectors{*this}.builtin_reduce(args, src);
    case builtin_t::SELECT:        return vectors{*this}.builtin_select(args, src);
    case builtin_t::SHUFFLE:       return vectors{*this}.builtin_shuffle(args, src);
    case builtin_t::VECTOR_LOOKUP: return vectors{*this}.builtin_vector_lookup(args, src);
    case builtin_t::MASKED_LOAD:
    case builtin_t::MASKED_STORE:
    case builtin_t::GATHER:
    case builtin_t::SCATTER:       return vectors{*this}.builtin_masked(which, args, src);
    default:                       break;
    }

    UNREACHABLE("AstGen lowers `@call` and `@TypeOf` to instructions of their own");
}

auto analyzer::analyze_type_of(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  count{rec.count()};
    if (count == 0) {
        return comp_.report(
            u_, src, sema::error::ARITY_MISMATCH, "'@TypeOf' expects at least 1 argument, found 0");
    }

    std::vector<sema::peer_operand> peers;
    std::vector<source>             sources;
    for (u32 i{0}; i < count; ++i) {
        const auto body{rec.body_field()};
        auto       value{TRY(unevaluated(body))};
        if (waits_within(value)) {
            value = TRY(in_scratch([&] { return settled(value, src); }));
        }
        TRY(settle_inferred(value, src));

        // A test may still be about a module
        if (const auto module{value.as_opt<module_ref>()}; module && !naming_test_subject_) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("'{}' is a module, which has no type", module->name));
        }

        // A list of values is a tuple of them, as is a pack named as a value
        const auto pack{value.as_opt<pack_ref>()};
        if (pack || is_aggregate_literal(value)) {
            const auto& at{body.empty() ? src : src_of(body.back())};
            peers.emplace_back<sema::peer_operand>(
                {.type =
                     pack ? TRY(initializers{*this}.pack_tuple_type(*pack, at))
                          : TRY(initializers{*this}.literal_type(value.as<anon_init>().inst, at))});
            sources.emplace_back(at);
            continue;
        }

        // A type operand's type is the type itself
        const auto known{comptime_value(value)};
        const auto generic{value.as_opt<generic_ref>()};
        const bool own_instance{generic && fn_ && fn_->owner.get() == generic->fn->owner.get() &&
                                fn_->func == generic->fn->func};
        // Another generic's type is its signature, its comptime and `auto` parts left open
        auto& type{own_instance ? *fn_->type
                   : generic    ? *TRY(comp_.generic_value_type(*generic->fn))
                   : known && comp_.constants().is_type(*known)
                       ? comp_.constants().type_at(*known)
                       : *comp_.ctx().pool.value_type(type_of(value))};
        if (type.is_poison()) { return stdx::err{stop::POISON}; }

        peers.emplace_back<sema::peer_operand>({.type = &type, .is_text = is_known_text(value)});
        sources.emplace_back(body.empty() ? src : src_of(body.back()));
    }

    auto&      ctx{comp_.ctx()};
    const auto peer{sema::peer_type(ctx, peers)};
    if (!peer) {
        return comp_.report(
            u_,
            sources[peer.error().second],
            sema::error::NO_PEER_TYPE,
            fmt::format("'@TypeOf': {}", sema::peer_error_message(ctx, peers, peer.error())));
    }

    return interned_type(**peer);
}

auto analyzer::analyze_probe(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto  which{static_cast<syntax::builtin_t>(rec.u32_field())};
    const auto  lowering{rec.words_field()};
    const auto  body{rec.body_field()};
    const auto& src{src_of(inst)};
    const bool  lists{which == syntax::builtin_t::COMPILE_ERRORS};
    auto&       ctx{comp_.ctx()};
    auto&       code_type{*TRY(comp_.prelude_type("CompileError", u_, src))};
    auto&       answer_type{lists ? ctx.get_slice(types::mut::CONSTANT, false, code_type)
                                  : builtin(types::type_kind::BOOL)};

    // A check holds for every type its stand-ins take, and whether code compiles depends on which
    if (comp_.checking_bounds() && !comp_.in_known_call()) {
        return operand{comp::bounded_bodies{comp_}.unknown_of(answer_type)};
    }

    std::vector<sema::error> found;
    for (const auto code : lowering) { found.emplace_back(static_cast<sema::error>(code)); }
    const auto codes{probe_errors(body, std::move(found))};
    if (!lists) { return operand{comp_.constants().intern(codes.empty(), answer_type)}; }

    std::vector<stdx::option<ip::index>> named;
    for (const auto code : codes) {
        const auto variant{sema::compile_error_variant(code)};
        named.emplace_back(comptime_value(TRY(enum_constant(code_type, variant, src))));
    }
    return operand{comp_.constants().intern(ip::aggregate_value{std::move(named)}, answer_type)};
}

auto analyzer::probe_errors(gsl::span<const inst_id> body, std::vector<sema::error> found)
    -> std::vector<sema::error> {
    const auto warnings{comp_.warning_count()};
    const auto before{comp_.speculate()};
    // The block's stores go ahead and are put back, where a speculation would refuse them
    const auto own{comp_.declaration_scope()};
    const auto probing{comp_.probe_scope()};

    // What the block binds, jumps to and fails at is its own, and gone with it
    auto       bound{values_};
    auto       failed{failed_};
    auto       outer_jump{std::exchange(jump_, {})};
    auto       outer_sites{std::exchange(drop_sites_, {})};
    auto       outer_temps{std::exchange(temps_, {})};
    auto       outer_scopes{std::exchange(temp_scopes_, {})};
    auto       outer_reads{std::exchange(implicit_reads_, {})};
    const auto outer_within{std::exchange(checked_within_, comp_.speculations())};
    const auto restore{gsl::finally([&] {
        implicit_reads_ = std::move(outer_reads);
        checked_within_ = outer_within;
        drop_sites_     = std::move(outer_sites);
        temps_          = std::move(outer_temps);
        temp_scopes_    = std::move(outer_scopes);
        values_         = std::move(bound);
        failed_         = std::move(failed);
        jump_           = std::move(outer_jump);
    })};

    // What the block runs is no part of the function around it
    auto       runs{runs_};
    auto       used{used_globals_};
    auto       outer_checks{comp_.set_aside_checks()};
    const auto reported{comp_.report_count()};
    // The checks below ask which temporaries it made, so they aren't set aside with it
    const auto out{in_scratch([&] { return analyze_body(body); })};
    if (out && comp_.report_count() == reported) { check_definedness(body); }
    if (out && comp_.report_count() == reported) { check_borrows(body, true); }
    comp_.analyze_probed_bodies();
    comp_.finish_checks(std::move(outer_checks));
    runs_         = std::move(runs);
    used_globals_ = std::move(used);

    std::ranges::copy(comp_.errors_since(before), std::back_inserter(found));
    comp_.abandon(before);
    comp_.drop_warnings(warnings);
    // A block that stopped with nothing reported needed something only compile time lacks
    if (!out && found.empty()) { found.emplace_back(sema::error::COMPTIME_EVALUATION_FAILED); }
    return found;
}

auto analyzer::unevaluated(gsl::span<const inst_id> body) -> result<operand> {
    // An operand that never finishes, like `unreachable` or a `return`, is a `noreturn`
    const auto never_yields{[&] -> operand {
        jump_.reset();
        return operand{gir::value{gir::local_id{}, builtin(types::type_kind::NORETURN)}};
    }};
    const auto outer_unevaluated{std::exchange(unevaluated_, true)};
    const auto restore_unevaluated{gsl::finally([&] { unevaluated_ = outer_unevaluated; })};

    // Outside a function, read only the type unless it uses a signature parameter
    if (!gir_fn_ && !binds_runtime_) {
        const auto outer{std::exchange(only_types_, true)};
        const auto restore{gsl::finally([&] { only_types_ = outer; })};
        const auto out{TRY(analyze_body(body))};
        if (!out.yielded) { return never_yields(); }
        return *out.yielded;
    }

    const auto out{TRY(analyze_unemitted(body))};
    if (!out.yielded) { return never_yields(); }
    return *out.yielded;
}

auto analyzer::analyze_unemitted(gsl::span<const inst_id> body) -> result<flow> {
    // What it makes is never emitted, so the statement around it has none of it to drop
    auto       outer_temps{std::exchange(temps_, {})};
    auto       outer_scopes{std::exchange(temp_scopes_, {})};
    const auto restore{gsl::finally([&] {
        temps_       = std::move(outer_temps);
        temp_scopes_ = std::move(outer_scopes);
    })};
    return in_scratch([&] { return analyze_body(body); });
}

namespace {

[[nodiscard]] auto same_contents(const comptime_contents& a, const comptime_contents& b) -> bool {
    return a.whole == b.whole &&
           std::ranges::equal(a.parts, b.parts, [](const auto& x, const auto& y) {
               return x.first == y.first && same_contents(x.second, y.second);
           });
}

} // namespace

auto analyzer::index_unjudged(gsl::span<const inst_id> body) -> stdx::option<types::type&> {
    const auto before{comp_.speculate()};
    auto       outer{std::exchange(jump_, {})};
    const auto end{gsl::finally([&] {
        jump_ = std::move(outer);
        comp_.abandon(before);
    })};
    if (!is_comptime()) {
        const auto out{analyze_unemitted(body)};
        if (!out || !out->yielded) { return stdx::none; }
        return type_of(*out->yielded);
    }

    // What the body stores holds only if it runs, so nothing after it knows those values
    std::vector<comptime_contents> held;
    for (u32 i{alloc_base_}; i < comp_.alloc_count(); ++i) {
        held.emplace_back(comp_.alloc_at({.alloc = i}).contents);
    }
    const auto out{analyze_body(body)};
    for (u32 i{0}; i < held.size(); ++i) {
        auto& alloc{comp_.alloc_at({.alloc = alloc_base_ + i})};
        if (!alloc.type || same_contents(held[i], alloc.contents)) { continue; }
        alloc.contents = {.whole = comp_.constants().intern(ip::undefined_value{}, *alloc.type),
                          .parts = {}};
    }

    // A type the body makes has members of its own to index
    const auto value{jump_ && jump_->what == jump::kind::RETURN ? jump_->value
                     : out                                      ? out->yielded
                                                                : stdx::none};
    const auto known{value ? comptime_value(*value) : stdx::none};
    if (known && comp_.constants().is_type(*known)) {
        comp::bounded_bodies{comp_}.check_members(comp_.constants().type_at(*known), true);
    }
    if (!out || !out->yielded || jump_) { return stdx::none; }
    return type_of(*out->yielded);
}

auto analyzer::unjudged_value(gsl::span<const stdx::option<types::type&>> yielded)
    -> result<operand> {
    stdx::option<types::type&> shared;
    for (const auto type : yielded) {
        if (!type) { continue; }
        // The arms' value is known only by a type they share
        if (shared && !types::is_same_unqualified(*shared, *type)) {
            return stdx::err{stop::POISON};
        }
        shared = type;
    }
    if (!shared || shared->get_kind() == types::type_kind::VOID_) { return void_value(); }
    if (is_comptime() || shared->get_kind() == types::type_kind::TYPE) {
        return operand{comp::bounded_bodies{comp_}.unknown_of(*shared)};
    }
    return bounded_bodies{*this}.opaque_value(*shared);
}

auto analyzer::is_unknown(const operand& op) -> bool {
    if (!comp_.checking_bounds()) { return false; }
    const auto known{comptime_value(op)};
    return known && known_is<ip::undefined_value>(comp_.constants(), *known);
}

auto analyzer::hint_inst_of(gsl::span<const inst_id> body) const -> stdx::option<inst_id> {
    for (usize i{0}; i < body.size(); ++i) {
        const auto inst{body[i]};
        const auto t{mod().tag_of(inst)};
        if (t == tag::implicit_access || t == tag::str) { continue; }

        // A branch written as a block is that block alone, while a nested block statement is
        // followed by the rest of its body and leads nothing
        if (t == tag::block) {
            const bool alone{std::ranges::all_of(
                body.subspan(i + 1), [&](inst_id after) { return ends_arm(mod().tag_of(after)); })};
            if (!alone) { return stdx::none; }
            auto rec{record(inst)};
            rec.skip_str();
            return hint_inst_of(rec.body_field());
        }

        if (t != tag::builtin) { return stdx::none; }
        auto       rec{record(inst)};
        const auto which{static_cast<syntax::builtin_t>(rec.u32_field())};
        return which == syntax::builtin_t::BRANCH_HINT ? stdx::option<inst_id>{inst} : stdx::none;
    }

    return stdx::none;
}

auto analyzer::branch_hint_of(gsl::span<const inst_id> body) const
    -> stdx::option<ast::branch_hint> {
    const auto inst{hint_inst_of(body)};
    if (!inst) { return stdx::none; }
    auto rec{record(*inst)};
    rec.skip_u32();
    const auto args{rec.refs_field()};
    const auto arg{args.empty() ? stdx::none : as_inst(args.front())};
    if (!arg || mod().tag_of(*arg) != tag::implicit_access) { return stdx::none; }
    return ast::branch_hint_from_name(mod().string(mod().data_of(*arg).str));
}

auto analyzer::apply_branch_hints(gir::instruction&        branch,
                                  gsl::span<const inst_id> on_true,
                                  gsl::span<const inst_id> on_false) const -> void {
    static constexpr u32 LIKELY_WEIGHT{2'000};
    static constexpr u32 UNLIKELY_WEIGHT{1};
    const auto           weight_of{[](stdx::option<ast::branch_hint> hint) -> stdx::option<u32> {
        if (hint == ast::branch_hint::LIKELY) { return LIKELY_WEIGHT; }
        if (hint == ast::branch_hint::UNLIKELY || hint == ast::branch_hint::COLD) {
            return UNLIKELY_WEIGHT;
        }
        return stdx::none;
    }};
    const auto           opposite{
        [](u32 weight) { return weight == LIKELY_WEIGHT ? UNLIKELY_WEIGHT : LIKELY_WEIGHT; }};

    const auto true_hint{branch_hint_of(on_true)};
    const auto false_hint{branch_hint_of(on_false)};
    const auto true_weight{weight_of(true_hint)};
    const auto false_weight{weight_of(false_hint)};
    if (true_weight || false_weight) {
        branch.branch_weights.emplace(true_weight.value_or(opposite(*false_weight)),
                                      false_weight.value_or(opposite(*true_weight)));
    }
    branch.unpredictable = true_hint == ast::branch_hint::UNPREDICTABLE ||
                           false_hint == ast::branch_hint::UNPREDICTABLE;
}

auto analyzer::builtin_branch_hint(inst_id inst, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(expect_arity(args, 1, src));
    const auto arg_at{arg_src(src, 0).value_or(src)};
    auto&      hint_type{*TRY(comp_.prelude_type("BranchHint", u_, src))};
    const auto given{TRY(resolve_value(args[0], src))};
    const auto value{[&] -> result<stdx::option<ip::index>> {
        const auto scope{comptime_scope()};
        return comptime_value(
            TRY(coerce_to(given, hint_type, arg_at, {.what = use_site::kind::STORE})));
    }()};
    if (!value && value.error() != stop::RUNTIME) { return stdx::err{value.error()}; }
    const auto variant{value && *value ? variant_name(**value) : stdx::none};
    if (!variant) {
        return comp_.report(u_,
                            arg_at,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("@branchHint requires a compile-time '{}'",
                                        sema::builtin_display_name(*u_.source, "BranchHint")));
    }

    // A hint leads an `if` / `else` branch, a `match` arm or a function body
    if (body_hints_.empty() || body_hints_.back() != inst) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "@branchHint must be the first statement of an 'if'/'else' branch, a "
                            "'match' arm, or a function body");
    }

    const auto hint{ast::branch_hint_from_name(*variant)};
    if (body_hints_.size() == 1 && hint != ast::branch_hint::COLD &&
        hint != ast::branch_hint::NONE) {
        return comp_.report(u_,
                            arg_at,
                            sema::error::TYPE_MISMATCH,
                            "A function body only accepts '@branchHint(.cold)'");
    }

    return void_value();
}

auto analyzer::runtime_safety() const -> bool {
    for (const auto& scope : std::views::reverse(safety_scopes_)) {
        if (scope) { return *scope; }
    }

    return comp_.ctx().runtime_safety;
}

auto analyzer::builtin_set_runtime_safety(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(expect_arity(args, 1, src));

    if (!gir_fn_ || !fn_ || safety_scopes_.empty()) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "@setRuntimeSafety can only be used within a function body");
    }

    const auto arg_at{arg_src(src, 0).value_or(src)};
    const auto given{TRY(resolve_value(args[0], src))};
    const auto known{comptime_value(given)};
    const auto enabled{known ? known_as<bool>(comp_.constants(), *known) : stdx::none};
    if (!enabled) {
        return comp_.report(u_,
                            arg_at,
                            sema::error::TYPE_MISMATCH,
                            "@setRuntimeSafety requires a compile-time 'bool'");
    }

    // The body holding the call is checked as it says from here on, with what it contains
    safety_scopes_.back() = *enabled;
    return void_value();
}

auto analyzer::builtin_compile_error(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    // Inside a function the message names it
    const auto reached{[&](std::string message) {
        comp_.compile_error_prefix() = 0;
        if (fn_ && !u_.source->is_start) {
            const auto name{fmt::format("{}: ", comp_.qualified_name(*fn_))};
            comp_.compile_error_prefix() = name.size();
            message.insert(0, name);
        }
        return comp_.report(u_, src, sema::error::COMPILE_ERROR_REACHED, std::move(message));
    }};

    if (args.empty()) { return reached(std::string{DEFAULT_COMPILE_ERROR}); }
    return reached(TRY(builtin_message("@compileError", args, src)));
}

auto analyzer::builtin_compile_log(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(expect_arity(args, 1, src));
    comp_.report_log(u_, src, TRY(builtin_message("@compileLog", args, src)));
    return void_value();
}

auto analyzer::builtin_message(std::string_view name, gsl::span<const ref> args, const source& src)
    -> result<std::string> {
    if (const auto literal{string_literal(mod(), args, 0)}) { return std::string{*literal}; }

    // A message built from compile-time strings is folded to its text
    const auto message{[&] {
        const auto scope{comptime_scope()};
        return resolve_value(args[0], src);
    }()};
    if (!message && message.error() != stop::RUNTIME) { return stdx::err{message.error()}; }
    const auto known{message ? comptime_value(*message) : stdx::none};
    auto       text{known ? entry{*this}.known_text(*known) : stdx::none};
    if (!text) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("'{}' needs a message known at compile time", name));
    }

    return std::move(*text);
}

auto analyzer::builtin_limit(gsl::span<const ref> args, const source& src, eval_limit which)
    -> result<operand> {
    // A limit scopes over the rest of a block, so a bare declaration has nowhere to hold it
    if (!fn_ && block_depth_ == 0) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("{} can only be used within a block or function scope",
                                        which == eval_limit::RECURSION ? "@setEvalRecursionLimit"
                                        : which == eval_limit::UNROLL  ? "@setEvalUnrollLimit"
                                                                       : "@setEvalFrameLimit"));
    }

    // A limit that isn't a known positive integer leaves the current one
    if (!args.empty()) {
        const auto value{resolve_value(args.front(), src)};
        const auto index{value ? comptime_value(*value) : stdx::none};
        const auto limit{index ? int_of(comp_.constants(), *index) : stdx::none};
        const auto small{limit ? limit->to_i128() : stdx::none};
        if (small && *small > 0) {
            // Each compile-time call nests on the compiler's own stack, which holds about this many
            auto&      limits{comp_.limits()};
            const auto wanted{static_cast<usize>(*small)};
            switch (which) {
            case eval_limit::RECURSION:
                limits.recursion = std::min(wanted, MAX_EVAL_RECURSION);
                break;
            case eval_limit::UNROLL: limits.unroll = wanted; break;
            case eval_limit::FRAMES: limits.frames = wanted; break;
            }
        }
    }

    return void_value();
}

auto analyzer::expect_arity(gsl::span<const ref> args, usize wanted, const source& src)
    -> result<void> {
    if (args.size() == wanted) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::ARITY_MISMATCH,
                        fmt::format("Builtin expects {} arguments, found {}", wanted, args.size()));
}

auto analyzer::expect_arity(gsl::span<const ref> args, usize least, usize most, const source& src)
    -> result<void> {
    if (args.size() >= least && args.size() <= most) { return {}; }
    const auto wanted{most == least + 1 ? fmt::format("{} or {}", least, most)
                                        : fmt::format("{} to {}", least, most)};
    return comp_.report(u_,
                        src,
                        sema::error::ARITY_MISMATCH,
                        fmt::format("Builtin expects {} arguments, found {}", wanted, args.size()));
}

namespace {

// Whether a type holds, by value, what a generic body's check can't size
[[nodiscard]] auto sized_unknown(const types::type& type) -> bool {
    return types::any_held(type, [](const types::type& at) {
        if (at.get_kind() == types::type_kind::STAND_IN) { return true; }
        const auto& data{at.get_data()};
        const auto  arr{data.as_opt<types::array>()};
        const auto  vec{data.as_opt<types::vector>()};
        return (arr && !arr->len.known()) ||
               (vec &&
                (!vec->len.known() || vec->underlying.get_kind() == types::type_kind::STAND_IN));
    });
}

} // namespace

auto analyzer::reject_unsized_pattern(const types::type& type, const source& src) -> result<void> {
    if (!comp::generics::holds_auto(type)) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::ILLEGAL_AUTO_USAGE,
                        fmt::format("'{}' has no size until it is given a value",
                                    comp_.ctx().type_display_name(type)));
}

auto analyzer::is_measurable(types::type& type, const source& src) -> result<bool> {
    if (type.get_kind() == types::type_kind::OPAQUE || sized_unknown(type)) { return false; }
    TRY(fields_ready(type, src));
    return true;
}

auto analyzer::builtin_layout(gsl::span<const ref> args, const source& src, bool size)
    -> result<operand> {
    TRY(expect_arity(args, 1, src));
    auto& type{*TRY(resolve_type(args.front(), src))};
    TRY(reject_unsized_pattern(type, src));
    TRY(layout_ready(type, src));
    if (sized_unknown(type)) {
        return comp_.constants().intern(ip::undefined_value{},
                                        builtin(types::type_kind::COMPTIME_INT));
    }
    const auto  layout{comp_.ctx().target_info.layout};
    const usize bytes{size ? gir::size_of(type, layout) : gir::align_of(type, layout)};
    return intern_int(comp_.constants(),
                      big_int{static_cast<u128>(bytes)},
                      builtin(types::type_kind::COMPTIME_INT));
}

auto analyzer::builtin_bit_size(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(expect_arity(args, 1, src));
    auto& type{*TRY(resolve_type(args.front(), src))};
    TRY(reject_unsized_pattern(type, src));
    TRY(layout_ready(type, src));
    if (sized_unknown(type)) {
        return comp_.constants().intern(ip::undefined_value{},
                                        builtin(types::type_kind::COMPTIME_INT));
    }
    const auto layout{comp_.ctx().target_info.layout};
    const auto ptr_bits{static_cast<u32>(layout.ptr_bytes) * 8};
    const auto kind{type.get_kind()};
    const auto bits{[&] -> u64 {
        if (kind == types::type_kind::INT) { return types::int_width(type); }
        if (kind == types::type_kind::ISIZE || kind == types::type_kind::USIZE) { return ptr_bits; }
        if (kind == types::type_kind::BOOL) { return 1; }
        if (types::is_float(kind)) { return types::float_bits(kind); }
        if (const auto st{type.get_data().as_opt<types::struct_t>()}; st && st->is_bit_packed()) {
            if (const auto n{types::packed_backing_bits(*st, ptr_bits)}) { return *n; }
        }

        if (const auto ut{type.get_data().as_opt<types::union_t>()}; ut && ut->is_bit_packed()) {
            if (const auto n{types::packed_union_backing_bits(*ut, ptr_bits)}) { return *n; }
        }

        return static_cast<u64>(gir::size_of(type, layout)) * 8;
    }()};
    return intern_int(comp_.constants(),
                      big_int{static_cast<u128>(bits)},
                      builtin(types::type_kind::COMPTIME_INT));
}

auto analyzer::builtin_type_name(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(expect_arity(args, 1, src));
    const auto& type{*TRY(resolve_type(args.front(), src))};
    auto&       ctx{comp_.ctx()};
    std::string name{ctx.type_display_name(type)};
    auto& array{ctx.get_array(types::mut::CONSTANT, true, name.size(), ctx.get_int(8, false))};
    return comp_.constants().intern(std::move(name), array);
}

auto analyzer::builtin_embed(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(expect_arity(args, 1, src));
    const auto arg_at{arg_src(src, 0).value_or(src)};
    const auto path{[&] -> result<stdx::option<std::string>> {
        const auto scope{comptime_scope()};
        const auto known{comptime_value(TRY(resolve_value(args.front(), arg_at)))};
        return known ? entry{*this}.known_text(*known) : stdx::none;
    }()};
    if (!path && path.error() != stop::RUNTIME) { return stdx::err{path.error()}; }
    if (!path || !*path) {
        return comp_.report(u_,
                            arg_at,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "@embed argument must be a compile-time string");
    }

    auto&      ctx{comp_.ctx()};
    const auto full{u_.source->make_path_absolute(**path)};
    const auto content{ctx.read_embed_file(full)};
    if (!content) {
        return comp_.report(u_,
                            arg_at,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("failed to read embedded file '{}'", full.string()));
    }
    auto& array{ctx.get_array(types::mut::CONSTANT, true, content->size(), ctx.get_int(8, false))};
    return comp_.constants().intern(std::string{*content}, array);
}

auto analyzer::builtin_tag_name(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(expect_arity(args, 1, src));
    const auto value{TRY(resolve_value(args.front(), src))};
    auto&      ctx{comp_.ctx()};
    auto&      name_type{ctx.get_slice(types::mut::CONSTANT, true, ctx.get_int(8, false))};
    if (const auto literal{value.as_opt<enum_literal>()}) {
        return comp_.constants().intern(literal_name(*literal), name_type);
    }

    auto&      type{type_of(value)};
    const auto tagged{type.get_data().as_opt<types::union_t>()};
    if (type.get_kind() != types::type_kind::ENUM && (!tagged || tagged->is_untagged)) {
        if (type.is_poison()) { return stdx::err{stop::POISON}; }
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("'@tagName' expects an enum or tagged union value; found '{}'",
                        ctx.type_display_name(type)));
    }

    const auto index{comptime_value(value)};
    if (!index) { return runtime_tag_name(value, type, name_type, src); }
    const auto& data{comp_.constants().value_at(*index).data};
    if (const auto un{data.as_opt<ip::union_value>()}) {
        return comp_.constants().intern(std::string{un->active_field}, name_type);
    }

    const auto variant{variant_name(*index)};
    if (!variant) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("'{}' holds a value with no variant name",
                                        comp_.ctx().type_display_name(type)));
    }
    return comp_.constants().intern(std::string{*variant}, name_type);
}

auto analyzer::runtime_tag_name(const operand& value,
                                types::type&   type,
                                types::type&   name_type,
                                const source&  src) -> result<operand> {
    TRY(require_runtime(src));
    TRY(comp_.require_fields(u_, src, type));
    auto&      bool_type{builtin(types::type_kind::BOOL)};
    const auto merge{new_segment()};
    const auto slot{builder_.emit_alloca(name_type)};

    // Each name is tested in turn, storing the one that matches
    const auto name_case{[&](gir::value matches, std::string_view name) {
        const auto body{new_segment()};
        const auto next{new_segment()};
        builder_.emit_cond_goto(std::move(matches), body, next);
        switch_to(body);
        builder_.emit_store(gir::value{slot, name_type}, string_slice(name, name_type));
        emit_goto(merge);
        switch_to(next);
    }};
    const auto equal{[&](const gir::value& lhs, ip::index rhs, types::type& as) {
        return gir::value{
            builder_.emit_binary(gir::instruction_kind::EQ, lhs, constant(rhs, as), bool_type),
            bool_type};
    }};

    auto& pool{comp_.constants()};
    if (const auto en{type.get_data().as_opt<types::enum_t>()}) {
        auto&            underlying{en->underlying};
        const gir::value runtime{TRY(as_runtime(value, src))};
        const gir::value raw{
            builder_.emit_cast(gir::instruction_kind::BIT_CAST, runtime, underlying), underlying};
        const auto& values{comp_.nominal_of(type)->enum_values};
        for (usize i{0}; i < en->variant_names.size(); ++i) {
            name_case(equal(raw, pool.intern(values[i], underlying), underlying),
                      en->variant_names[i]);
        }

        // A non-exhaustive enum may hold a value no variant names
        if (en->non_exhaustive) {
            builder_.emit_store(gir::value{slot, name_type}, string_slice("_", name_type));
            emit_goto(merge);
        } else {
            builder_.emit_unreachable();
        }
    } else {
        const auto& ut{type.get_data().as<types::union_t>()};
        const auto  base{TRY(operand_address(value, src)).address};
        auto&       i32_type{comp_.ctx().get_int(32, true)};
        const auto  tag{active_variant(base)};
        for (usize i{0}; i < ut.field_names.size(); ++i) {
            name_case(equal(tag, pool.intern(static_cast<i64>(i), i32_type), i32_type),
                      ut.field_names[i]);
        }

        builder_.emit_unreachable();
    }

    switch_to(merge);
    return gir::value{builder_.emit_load(gir::value{slot, name_type}, name_type), name_type};
}

auto analyzer::layout_ready(types::type& type, const source& src) -> result<void> {
    TRY(fields_ready(type, src));
    // A frame is laid out from its finished body, so nothing in the body can ask for it
    stdx::option<const types::frame_t&> open;
    DISCARD(types::any_held(
        type,
        [&](const types::type& at) {
            const auto frame{at.get_data().as_opt<types::frame_t>()};
            if (frame && frame->storage->analyzing && !frame->storage->layout) { open = frame; }
            return open.has_value();
        },
        [](const types::type& at, const auto& each) { types::each_stored(at, each); }));
    if (!open) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::CYCLIC_DEPENDENCY,
                        fmt::format("the frame of '{}' has no size until its body is analyzed, "
                                    "which this is a part of",
                                    open->name));
}

auto analyzer::fields_ready(types::type& type, const source& src) -> result<void> {
    types::type_set seen;
    const auto      ready{[&](this const auto& self, types::type& at) -> result<void> {
        if (!seen.insert(&at).second) { return {}; }
        // A type whose fields are still resolving can't be sized, and asking is a cycle
        if (const auto n{comp_.nominal_of(at)}; n && n->state == nominal_state::FIELDS_RESOLVING) {
            return comp_.report(
                u_,
                src,
                sema::error::CYCLIC_DEPENDENCY,
                fmt::format("the layout of '{}' depends on itself", at.to_string()));
        }
        TRY(comp_.require_fields(u_, src, at));
        TRY(type_checks{*this}.check_sized(at, "measured", src));
        if (at.get_kind() == types::type_kind::DYN) {
            return comp_.report(
                u_,
                src,
                sema::error::ILLEGAL_UNSIZED_TYPE,
                fmt::format("`{}` can't be measured, as only the object behind it has a size",
                            comp_.ctx().type_display_name(at)));
        }

        // Every by-value part of an aggregate must be sized too
        if (const auto st{at.get_data().as_opt<types::struct_t>()}) {
            for (const auto field : st->fields) { TRY(self(*field)); }
        } else if (const auto ut{at.get_data().as_opt<types::union_t>()}) {
            for (const auto field : ut->fields) { TRY(self(*field)); }
        } else if (const auto arr{at.get_data().as_opt<types::array>()}) {
            TRY(self(arr->underlying));
        }
        return {};
    }};
    return ready(type);
}

auto analyzer::builtin_as(inst_id inst, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    // `@as(x)` converts to the type it is used as
    TRY(expect_arity(args, 1, 2, src));
    if (args.size() == 1) { return cast_ref{inst}; }
    return as_to(*TRY(resolve_type(args[0], src)), args[1], src);
}

auto analyzer::as_to(types::type& target, ref value_ref, const source& src) -> result<operand> {
    auto value{TRY(resolve_value(value_ref, src))};
    TRY(reject_runtime_to_comptime(value, target, src));

    // A vector takes its lanes from a list, an array or another vector
    if (types::is_vector(target)) {
        return coerce_to(value, target, src, {.what = use_site::kind::STORE});
    }

    // Bools and enums convert to and from integers through builtins that say how
    {
        const auto& from{type_of(value)};
        const auto  mismatch{[&](std::string_view message) {
            return comp_.report(u_, src, sema::error::TYPE_MISMATCH, std::string{message});
        }};
        if (from.get_kind() == types::type_kind::BOOL && types::is_numeric(target.get_kind())) {
            return mismatch("`@as` cannot convert from `bool`; use `@intFromBool` instead");
        }
        if (from.get_kind() == types::type_kind::ENUM && is_int_like(target)) {
            return mismatch(
                "`@as` cannot convert an enum to an integer; use `@backingInt` instead");
        }
        if (target.get_kind() == types::type_kind::ENUM && is_int_like(from)) {
            return mismatch(
                "`@as` cannot convert an integer to an enum; use `@fromBackingInt` instead");
        }
    }

    // An inferred cast or literal takes `@as`'s type first, then is cast like a typed value
    if (is_untyped_literal(value)) {
        value = TRY(coerce_to(value, target, src, {.what = use_site::kind::STORE}));
    }

    const auto& from{type_of(value)};
    if (from.is_poison() || target.is_poison()) { return stdx::err{stop::POISON}; }
    if (target.get_kind() == types::type_kind::BOOL && types::is_numeric(from.get_kind())) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "`@as` cannot convert to `bool`; use `@boolFromInt` instead");
    }

    // Outside numbers it converts only as a value is implicitly converted
    if (!types::is_numeric(from.get_kind()) || !types::is_numeric(target.get_kind())) {
        return coerce_to(value, target, src, {.what = use_site::kind::STORE});
    }

    // A negative untyped integer that the same-width signed type holds wraps into unsigned
    if (const auto index{comptime_value(value)};
        index && from.get_kind() == types::type_kind::COMPTIME_INT &&
        types::is_unsigned_integer(target) && domain_of(target).bits < 127) {
        const auto exact{int_of(comp_.constants(), *index)};
        const auto small{exact ? exact->to_i128() : stdx::none};
        const i128 span{i128{1} << domain_of(target).bits};
        if (small && *small < 0 && *small >= -(span / 2)) {
            return operand{intern_int(comp_.constants(), big_int{*small + span}, target)};
        }
    }

    // A known typed number widens exactly into an untyped one
    if (const auto index{comptime_value(value)}; index &&
                                                 types::is_comptime_numeric(target.get_kind()) &&
                                                 !types::is_comptime_numeric(from.get_kind())) {
        auto&      pool{comp_.constants()};
        const auto data{pool.value_at(*index).data};
        if (target.get_kind() == types::type_kind::COMPTIME_FLOAT &&
            types::is_float(from.get_kind())) {
            if (const auto f{data.as_opt<f128>()}) { return operand{pool.intern(*f, target)}; }
        }

        if (target.get_kind() == types::type_kind::COMPTIME_INT &&
            types::is_integer(from.get_kind())) {
            if (const auto exact{int_of(pool, *index)}) {
                return operand{intern_int(pool, *exact, target)};
            }
        }
    }

    // A known operand converts as a value, which also checks it fits
    if (types::is_comptime_numeric(from.get_kind()) || is_comptime()) {
        return coerce_to(value, target, src, {.what = use_site::kind::STORE});
    }

    // A range counter converts to any integer that holds every value it takes
    if (const auto slot{value.as_opt<slot_value>()};
        slot && slot->range && types::is_integer(target.get_kind())) {
        return coerce_to(value, target, src, {.what = use_site::kind::STORE});
    }

    // A known value may narrow when it fits, and is still cast where it is used
    if (!types::is_same_unqualified(from, target) && !types::is_implicit_widenable(from, target)) {
        if (!comptime_value(value)) {
            return comp_.report(u_, src, sema::error::TYPE_MISMATCH, narrowing_as(from, target));
        }

        // A runtime one narrows through the builtin that says how
        DISCARD(TRY(coerce_to(value, target, src, {.what = use_site::kind::STORE})));
    }

    // Emit the cast even the value is already of the target type
    const auto operand{TRY(as_runtime(value, src))};
    return gir::value{builder_.emit_cast(gir::instruction_kind::WIDEN_CAST, operand, target),
                      target};
}

auto analyzer::narrowing_as(const types::type& from, const types::type& target) -> std::string {
    const auto& ctx{comp_.ctx()};
    const auto  from_name{ctx.type_display_name(from)};
    const auto  target_name{ctx.type_display_name(target)};
    const bool  to_float{types::is_float(target.get_kind())};
    const bool  from_float{types::is_float(from.get_kind())};
    if (to_float && !from_float) {
        return fmt::format("`@as` cannot convert '{}' to '{}' exactly; use `@floatFromInt` instead",
                           from_name,
                           target_name);
    }

    if (from_float && !to_float) {
        return "`@as` cannot convert a float to an integer; use `@intFromFloat` instead";
    }

    return fmt::format("`@as` cannot narrow '{}' to '{}'; use `{}`",
                       from_name,
                       target_name,
                       to_float ? "@floatCast" : "@intCast");
}

auto analyzer::builtin_this(const source& src) -> result<operand> {
    // The type whose namespace holds the declaration being analyzed
    if (self_type_) { return interned_type(*self_type_); }
    if (scope_ && scope_->type->get_kind() != types::type_kind::INTERFACE) {
        return interned_type(*scope_->type);
    }
    const auto decl{fn_ ? stdx::option<decl_id>{fn_->decl} : declaring_};
    const auto owner{decl ? mod().decl_at(*decl).owner : stdx::none};
    if (!owner) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "@This() may only be used inside of structs, unions, and enums");
    }
    const auto kind{[&] {
        switch (mod().tag_of(*owner)) {
        case tag::union_decl: return types::type_kind::UNION;
        case tag::enum_decl:  return types::type_kind::ENUM;
        default:
            return (record(*owner).u32_field() & flags::AGG_OPAQUE) != 0 ? types::type_kind::OPAQUE
                                                                         : types::type_kind::STRUCT;
        }
    }()};
    // An impl's members see its target through their impl, but an interface has no one type
    if (mod().tag_of(*owner) == tag::interface_decl) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "@This() in an interface names a type only inside a method");
    }
    // Only a name lookup probing every candidate reads a parameterized impl's member outside it
    if (mod().tag_of(*owner) == tag::impl_decl) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "@This() in an impl names its target only where the impl applies");
    }

    // A member runs inside a comptime call of its own, but its type was declared outside it
    if (const auto existing{comp_.existing_nominal(u_, *owner)}) {
        return interned_type(*existing->type);
    }

    return interned_type(*comp_.declare_nominal(u_, *owner, kind).type);
}

auto analyzer::builtin_c_va(syntax::builtin_t which, gsl::span<const ref> args, const source& src)
    -> result<operand> {
    const auto  name{syntax::builtin_name(which)};
    const auto& ctx{comp_.ctx()};
    const auto  lists{which == syntax::builtin_t::C_VA_COPY ? 2UZ : 1UZ};
    const auto  wanted{which == syntax::builtin_t::C_VA_ARG ? 2UZ : lists};
    TRY(expect_arity(args, wanted, src));

    // Every va builtin addresses the target's `va_list` storage through a pointer
    const auto&             storage{*TRY(comp_.prelude_type("VaList", u_, src))};
    std::vector<gir::value> values;
    for (usize i{0}; i < lists; ++i) {
        const auto list{TRY(resolve_value(args[i], src))};
        auto&      list_type{type_of(list)};
        const auto pointer{list_type.get_data().as_opt<types::pointer>()};
        if (!pointer || list_type.is_constant() ||
            !types::is_same_unqualified(pointer->underlying, storage)) {
            return comp_.report(u_,
                                arg_src(src, i).value_or(src),
                                sema::error::TYPE_MISMATCH,
                                fmt::format("'{}' expects a '^mut builtin.VaList'; found '{}'",
                                            name,
                                            ctx.type_display_name(list_type)));
        }
        values.emplace_back(TRY(as_runtime(list, src)));
    }

    auto& result_type{which == syntax::builtin_t::C_VA_ARG ? *TRY(resolve_type(args[1], src))
                                                           : builtin(types::type_kind::VOID_)};
    // A top-level statement is checked outside any function
    if (which == syntax::builtin_t::C_VA_START &&
        (!fn_ || !fn_->type->get_data().as<types::function>().is_variadic)) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "'@cVaStart' can only be used inside a C-variadic `fn(..., ...)`");
    }

    TRY(require_runtime(src));
    const auto result{builder_.emit_builtin_call(name, std::move(values), result_type)};
    if (!result) { return void_value(); }
    return gir::value{*result, result_type};
}

auto analyzer::builtin_trap(const source& src) -> result<operand> {
    TRY(require_runtime(src));
    auto& noreturn_type{builtin(types::type_kind::NORETURN)};
    DISCARD(builder_.emit_builtin_call("@trap", {}, noreturn_type));
    builder_.emit_unreachable();
    return void_value();
}

auto analyzer::static_assert_failed(gsl::span<const ref> args, const source& src, bool verify)
    -> result<operand> {
    const auto text{known_message(args, 1, src)};
    return comp_.report(u_,
                        src,
                        sema::error::STATIC_ASSERTION_FAILED,
                        fmt::format("{} failed at compile time{}",
                                    verify ? "@verify" : "@assert",
                                    text ? fmt::format(": {}", *text) : std::string{}));
}

auto analyzer::builtin_assert(gsl::span<const ref> args, const source& src, bool verify)
    -> result<operand> {
    if (args.empty() || args.size() > 2) {
        return comp_.report(u_,
                            src,
                            sema::error::ARITY_MISMATCH,
                            fmt::format("Builtin expects 1 or 2 arguments, found {}", args.size()));
    }

    if (!is_comptime()) { return runtime_assert(args, src, verify); }
    const auto cond{TRY(resolve_value(args.front(), src))};
    if (TRY(known_bool(cond, src))) { return void_value(); }

    // Outside a call the condition is folded where it is written, which makes it static
    if (!comp_.in_comptime_call()) { return static_assert_failed(args, src, verify); }

    return comp_.report(u_,
                        src,
                        sema::error::COMPTIME_EVALUATION_FAILED,
                        known_message(args, 1, src).value_or(std::string{DEFAULT_ASSERT_FAILURE}));
}

auto analyzer::field_name_of(ref name_ref, const source& src) -> result<std::string_view> {
    // The name is a compile-time string, read like `object.name`
    auto name_value{TRY(resolve_value(name_ref, src))};
    if (!comptime_value(name_value) && !is_comptime()) {
        // A runtime name, such as a call's result, may still fold
        auto folded{[&] {
            const auto scope{comptime_scope()};
            return reevaluate(name_ref, src);
        }()};
        if (folded) { name_value = std::move(*folded); }
    }

    const auto known{comptime_value(name_value)};
    const auto name{known ? known_as<std::string>(comp_.constants(), *known) : stdx::none};
    if (!name) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "'@field' needs a field name known at compile time");
    }

    return comp_.lasting_name(*name);
}

auto analyzer::builtin_field(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(expect_arity(args, 2, src));

    // `@field` reads a field through a pointer without checking it for null
    const auto field_name{TRY(field_name_of(args[1], src))};

    // The field of a compile-time variable is read alone, as others may not be set yet
    const auto object{as_inst(args[0])};
    const bool loads{object && is_comptime() && mod().tag_of(*object) == tag::load};
    const auto held{loads ? TRY(resolve(mod().data_of(*object).un.operand, src)) : operand{}};
    const auto variable{held.as_opt<comptime_place>()};
    const bool of_struct{variable && type_of(held).get_kind() == types::type_kind::STRUCT};
    // One that a flattened field brings in is found through that field
    if (of_struct && !TRY(promoted_hop(type_of(held), field_name, src))) {
        const auto field{TRY(comptime_field_place(*variable, field_name, src))};
        const auto at{field.as_opt<comptime_place>()};
        return at ? load_comptime(*at) : field;
    }
    return field_value(args[0], field_name, src, false);
}

auto analyzer::field_name_arg(ref arg, const source& src) -> result<stdx::option<std::string>> {
    const auto given{[&] -> result<operand> {
        const auto scope{comptime_scope()};
        return resolve_value(arg, src);
    }()};
    if (!given && given.error() != stop::RUNTIME) { return stdx::err{given.error()}; }
    const auto known{given ? comptime_value(*given) : stdx::none};
    if (!known || comp_.constants().is_type(*known)) { return stdx::option<std::string>{}; }
    const auto text{known_as<std::string>(comp_.constants(), *known)};
    return text ? stdx::option<std::string>{*text} : stdx::none;
}

auto analyzer::builtin_field_query(syntax::builtin_t    which,
                                   gsl::span<const ref> args,
                                   const source&        src) -> result<operand> {
    using syntax::builtin_t;
    const auto prefix{syntax::builtin_name(which)};
    TRY(expect_arity(args, 2, src));
    const auto name_at{arg_src(src, 1).value_or(src)};
    auto&      pool{comp_.constants()};

    // `@hasField` asks of any type, reading no value
    if (which == builtin_t::HAS_FIELD) {
        const auto owner{TRY(resolve_value(args[0], src))};
        const auto owner_index{comptime_value(owner)};
        if (!owner_index || !pool.is_type(*owner_index)) {
            return comp_.report(u_,
                                arg_src(src, 0).value_or(src),
                                sema::error::TYPE_MISMATCH,
                                "@hasField: the first argument must be a type");
        }

        const auto name{TRY(field_name_arg(args[1], src))};
        if (!name) {
            return comp_.report(u_,
                                name_at,
                                sema::error::TYPE_MISMATCH,
                                "@hasField: the field name must be a compile-time-known string");
        }

        auto& type{pool.type_at(*owner_index)};
        if (comp_.nominal_of(type)) { TRY(comp_.require_fields(u_, src, type)); }
        const bool has{types::find_aggregate_field(type, *name).has_value() ||
                       TRY(promoted_hop(type, *name, src)).has_value()};
        return operand{pool.intern(has, builtin(types::type_kind::BOOL))};
    }

    auto&      asked{*TRY(resolve_type(args[0], src))};
    const auto name{TRY(field_name_arg(args[1], src))};
    if (comp_.nominal_of(asked)) { TRY(comp_.require_fields(u_, src, asked)); }
    const auto layout{comp_.ctx().target_info.layout};
    // Where field `index` of a struct or union that isn't bit-packed starts, in bytes
    const auto byte_offset{[&](types::type& owner, usize index) -> usize {
        if (const auto st{owner.get_data().as_opt<types::struct_t>()}) {
            return gir::struct_field_offset(*st, index, layout);
        }
        // Every field of a union starts where its payload does, after any tag kept apart
        const auto& un{owner.get_data().as<types::union_t>()};
        if (un.is_untagged) { return 0; }
        const auto laid{gir::union_layout_of(un, layout)};
        const auto tag{laid.tag.as_opt<gir::separate_tag>()};
        return tag ? tag->payload_offset : 0;
    }};

    // A name a `@[flatten]` field brings in is asked of the type that declares it
    gsl::not_null<types::type*> owner{&asked};
    usize                       outer_bytes{0};
    while (name) {
        const auto hop{TRY(promoted_hop(*owner, *name, src))};
        if (!hop) { break; }
        outer_bytes += byte_offset(*owner, *hop);
        owner = &packed{*this}.field_type_at(*owner, *hop);
    }
    auto&      type{*owner};
    const auto field{name ? types::find_aggregate_field(type, *name) : stdx::none};
    if (!field) {
        return comp_.report(u_,
                            name_at,
                            sema::error::FIELD_NOT_FOUND,
                            fmt::format("{}: unknown field (the name must be a compile-time-known "
                                        "string)",
                                        prefix));
    }

    if (which == builtin_t::FIELD_TYPE) { return interned_type(field->field_type); }
    if (which == builtin_t::OFFSET_OF || which == builtin_t::BIT_OFFSET_OF) {
        TRY(layout_ready(asked, src));
        const auto ptr_bits{static_cast<u32>(layout.ptr_bytes) * 8};
        const bool in_bits{which == builtin_t::BIT_OFFSET_OF};
        // A bit-packed field starts at a bit of its backing integer, which only bits can say
        const auto packed_at{[&] -> stdx::option<u64> {
            const auto st{type.get_data().as_opt<types::struct_t>()};
            if (!st || !st->is_bit_packed()) { return stdx::none; }
            return types::packed_field_offset(*st, field->index, ptr_bits);
        }()};
        if (packed_at && !in_bits) {
            return comp_.report(u_,
                                name_at,
                                sema::error::ILLEGAL_PACKED_FIELD_ADDRESS,
                                fmt::format("@offsetOf: '{}' is a field of a bit-packed struct, "
                                            "which starts at a bit and not a byte; use "
                                            "'@bitOffsetOf'",
                                            *name));
        }

        const auto bytes{[&] { return outer_bytes + byte_offset(type, field->index); }};
        // A bit-packed field reached through flattened ones starts that far into the last of them
        const u128 at{packed_at ? u128{outer_bytes} * 8 + *packed_at
                                : u128{bytes()} * (in_bits ? 8 : 1)};
        return intern_int(pool, big_int{at}, builtin(types::type_kind::COMPTIME_INT));
    }

    // `@fieldDefault` is the field's own default, of the field's type
    const auto defaults{type.get_data().is<types::struct_t>()
                            ? TRY(initializers{*this}.field_defaults(type))
                            : std::vector<default_source>{}};
    if (field->index >= defaults.size() || !defaults[field->index].present()) {
        return comp_.report(u_,
                            name_at,
                            sema::error::FIELD_HAS_NO_DEFAULT,
                            "@fieldDefault: field has no default value");
    }

    return initializers{*this}.field_default(type, field->index, defaults[field->index], src);
}

auto analyzer::builtin_field_parent_ptr(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(expect_arity(args, 3, src));
    auto&      ctx{comp_.ctx()};
    auto&      parent{*TRY(resolve_type(args[0], src))};
    const auto display{[&](const types::type& t) { return ctx.type_display_name(t); }};
    if (!parent.get_data().is<types::struct_t>()) {
        return comp_.report(
            u_,
            arg_src(src, 0).value_or(src),
            sema::error::TYPE_MISMATCH,
            fmt::format("'@fieldParentPtr' expects a struct type; found '{}'", display(parent)));
    }

    const auto name_at{arg_src(src, 1).value_or(src)};
    const auto name{string_literal(mod(), args, 1)};
    if (!name) {
        return comp_.report(u_,
                            name_at,
                            sema::error::TYPE_MISMATCH,
                            "'@fieldParentPtr' expects a string-literal field name");
    }

    if (comp_.nominal_of(parent)) { TRY(comp_.require_fields(u_, src, parent)); }
    const auto field{types::find_aggregate_field(parent, *name)};
    if (!field) {
        return comp_.report(u_,
                            name_at,
                            sema::error::UNKNOWN_FIELD,
                            fmt::format("'{}' is not a field of the given struct", *name));
    }

    const auto  ptr{TRY(resolve_value(args[2], src))};
    const auto& ptr_type{type_of(ptr)};
    if (ptr_type.get_kind() != types::type_kind::POINTER) {
        return comp_.report(u_,
                            arg_src(src, 2).value_or(src),
                            sema::error::TYPE_MISMATCH,
                            fmt::format("'@fieldParentPtr' expects a field pointer; found '{}'",
                                        display(ptr_type)));
    }

    auto& result_type{ctx.get_pointer(
        ptr_type.is_constant() ? types::mut::CONSTANT : types::mut::MUTABLE, parent)};

    // A compile-time address of the field names its parent by its path, one step shorter
    if (const auto known{comptime_value(ptr)}) {
        auto&      pool{comp_.constants()};
        const auto memory{known_as<ip::memory_value>(pool, *known)};
        if (memory && !memory->path.empty() && memory->path.back() == field->index) {
            auto parent_address{*memory};
            parent_address.path.pop_back();
            return operand{pool.intern(std::move(parent_address), result_type)};
        }
    }

    // The parent's address is the field's minus its offset
    TRY(require_runtime(src));
    std::vector<gir::value> call_args;
    call_args.emplace_back(TRY(as_runtime(ptr, src)));
    call_args.emplace_back(usize_constant(field->index));
    const auto result{
        builder_.emit_builtin_call("@fieldParentPtr", std::move(call_args), result_type)};
    return operand{gir::value{*result, result_type}};
}

auto analyzer::builtin_return_address(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(expect_arity(args, 0, src));
    if (!fn_) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_RETURN_ADDRESS_USAGE,
                            "@returnAddress() may only be used inside of a function");
    }
    auto& usize_type{builtin(types::type_kind::USIZE)};
    // A compile-time call has no code to return to, but a call only tried there has
    if (is_comptime()) {
        if (comp_.speculating()) { return comp_.needs_runtime(u_, src); }
        comp_.note_differs_at_runtime();
        return comp_.constants().intern(u64{0}, usize_type);
    }
    const auto result{builder_.emit_builtin_call("@returnAddress", {}, usize_type)};
    return gir::value{*result, usize_type};
}

auto analyzer::builtin_spin_loop_hint(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(expect_arity(args, 0, src));
    // Compile-time code has no other thread to wait for
    if (is_comptime()) { return void_value(); }
    DISCARD(builder_.emit_builtin_call("@spinLoopHint", {}, builtin(types::type_kind::VOID_)));
    return void_value();
}

auto analyzer::builtin_name_source(const source& src) -> source {
    // A check is located at the builtin's name, not its call
    const auto callee{src.as_opt<ast::node_id>().and_then([&](ast::node_id id) {
        return u_.source->ast.get_as_opt<ast::call_expr>(id).transform(
            [](const ast::call_expr& call) { return source{call.function}; });
    })};
    return callee.value_or(src);
}

auto analyzer::builtin_name_location(const source& src) -> source_location {
    return comp_.location_of(u_, builtin_name_source(src)).one_based();
}

auto analyzer::builtin_expect(gsl::span<const ref> args, const source& src, bool require)
    -> result<operand> {
    TRY(expect_arity(args, 1, 2, src));

    if (is_comptime()) { return entry{*this}.comptime_expect(args, src, require); }

    auto&      ctx{comp_.ctx()};
    const auto cond{TRY(resolve_value(args.front(), src))};
    auto       checked{TRY(condition(cond, src))};
    const auto text{string_literal(mod(), args, 1)};
    if (args.size() > 1 && !text) { return expect_with_message(checked, args[1], src, require); }
    auto&      text_type{ctx.get_slice(types::mut::CONSTANT, false, ctx.get_int(8, false))};
    const auto message{constant(
        comp_.constants().intern(std::string{text.value_or(std::string_view{})}, text_type),
        text_type)};

    const auto pass{new_segment()};
    const auto fail{new_segment()};
    builder_.emit_cond_goto(checked, pass, fail);
    switch_to(fail);
    TRY(require ? fail_test(message, src) : fail_expectation(message, pass, src));
    switch_to(pass);
    if (require) { return void_value(); }
    return checked;
}

auto analyzer::fail_expectation(const gir::value& message, gir::segment_id pass, const source& src)
    -> result<void> {
    set_test_flag(gir::TEST_FAILED, true);
    TRY(call_test_handler("expect_handler", message, src));
    emit_goto(pass);
    return {};
}

auto analyzer::call_test_handler(std::string_view  name,
                                 const gir::value& message,
                                 const source&     src) -> result<void> {
    if (const auto whole{entry{*this}.tracked_location()}) {
        return call_handler(name, message, *whole, src);
    }
    return call_handler(name, message, builtin_name_location(src), src);
}

auto analyzer::set_test_flag(std::string_view flag, bool held) -> void {
    auto& bool_type{builtin(types::type_kind::BOOL)};
    gir::store_flag(builder_, flag, constant(comp_.constants().intern(held, bool_type), bool_type));
}

auto analyzer::leave_test() -> void {
    // The test's own result folds in the failed flag, so a skip passes and a require fails
    if (fn_ && fn_->is_test) {
        auto& bool_type{builtin(types::type_kind::BOOL)};
        builder_.emit_return(constant(comp_.constants().intern(true, bool_type), bool_type));
        return;
    }

    set_test_flag(gir::TEST_ABORTED, true);
    if (generating_) {
        generators{*this}.finish_generator();
    } else {
        // The value is filled in once the return type is known
        builder_.emit_return();
    }
}

auto analyzer::builtin_fail(gsl::span<const ref> args, const source& src) -> result<operand> {
    if (args.size() > 1) {
        return comp_.report(
            u_,
            src,
            sema::error::ARITY_MISMATCH,
            fmt::format("'@fail' expects at most 1 argument, found {}", args.size()));
    }

    auto&      ctx{comp_.ctx()};
    auto&      pool{comp_.constants()};
    auto&      text_type{ctx.get_slice(types::mut::CONSTANT, false, ctx.get_int(8, false))};
    gir::value message{constant(pool.intern(std::string{}, text_type), text_type)};
    stdx::option<operand> given;
    if (!args.empty()) { given.emplace(TRY(resolve_value(args.front(), src))); }

    // At compile time the test fails as a failed `@require` does
    if (is_comptime()) {
        const auto text{given ? comptime_value(*given) : stdx::none};
        const auto known_message{text ? entry{*this}.known_text(*text) : stdx::none};
        return comp_.report(u_,
                            src,
                            sema::error::STATIC_ASSERTION_FAILED,
                            known_message.value_or("Compile-time test failure"));
    }

    if (given) { message = TRY(message_text(*given, "@fail", src)); }
    TRY(fail_test(message, src));
    return void_value();
}

auto analyzer::fail_test(const gir::value& message, const source& src) -> result<void> {
    set_test_flag(gir::TEST_FAILED, true);
    TRY(call_test_handler("require_handler", message, src));
    leave_test();
    return {};
}

auto analyzer::runtime_assert(gsl::span<const ref> args, const source& src, bool verify)
    -> result<operand> {
    auto&      ctx{comp_.ctx()};
    const auto cond{TRY(resolve_value(args.front(), src))};

    // A condition known to hold needs no check, one known to fail never runs
    if (const auto known{speculated_value(args.front(), src)}) {
        const auto held{known_as<bool>(comp_.constants(), *known)};
        if (held && *held) { return void_value(); }
        // An arm a known condition skips never runs it
        if (held && untaken_ > 0) { return void_value(); }
        if (held) { return static_assert_failed(args, src, verify); }
    }

    if (!verify && !runtime_safety()) { return void_value(); }
    const auto text{string_literal(mod(), args, 1)};
    if (args.size() > 1 && !text) { return assert_with_message(cond, args[1], src, verify); }

    const auto checked{TRY(condition(cond, src))};
    auto&      text_type{ctx.get_slice(types::mut::CONSTANT, false, ctx.get_int(8, false))};
    const auto message{
        text.value_or(verify ? gir::checks::VERIFICATION_FAILED : gir::checks::ASSERTION_FAILED)};
    const auto pass{new_segment()};
    const auto fail{new_segment()};
    builder_.emit_cond_goto(checked, pass, fail);
    switch_to(fail);
    TRY(fail_assertion(
        constant(comp_.constants().intern(std::string{message}, text_type), text_type),
        pass,
        src,
        verify));
    switch_to(pass);
    return void_value();
}

auto analyzer::fail_assertion(const gir::value& message,
                              gir::segment_id   pass,
                              const source&     src,
                              bool              verify) -> result<void> {
    const auto at{builtin_name_location(src)};
    if (verify) { return emit_panic(message, at, src); }
    TRY(call_handler("assert_handler", message, at, src));
    emit_goto(pass);
    return {};
}

auto analyzer::assert_with_message(const operand& cond, ref message, const source& src, bool verify)
    -> result<operand> {
    const auto checked{TRY(condition(cond, src))};
    const auto failed{TRY(failure_branch(checked, message, verify ? "@verify" : "@assert", src))};
    if (failed.message) { TRY(fail_assertion(*failed.message, failed.pass, src, verify)); }

    switch_to(failed.pass);
    return void_value();
}

auto analyzer::expect_with_message(gir::value checked, ref message, const source& src, bool require)
    -> result<operand> {
    const auto failed{TRY(failure_branch(checked, message, require ? "@require" : "@expect", src))};
    if (failed.message) {
        if (require) {
            TRY(fail_test(*failed.message, src));
        } else {
            TRY(fail_expectation(*failed.message, failed.pass, src));
        }
    }

    switch_to(failed.pass);
    if (require) { return void_value(); }
    return checked;
}

auto analyzer::failure_branch(gir::value       checked,
                              ref              message,
                              std::string_view builtin_name,
                              const source&    src) -> result<failure_path> {
    const auto pass{new_segment()};
    const auto fail{new_segment()};
    builder_.emit_cond_goto(std::move(checked), pass, fail);
    switch_to(fail);

    const auto branch{runtime_branch()};
    const auto given{TRY(message_operand(message, src))};
    if (!given || terminated()) { return failure_path{.pass = pass, .message = stdx::none}; }
    return failure_path{.pass = pass, .message = TRY(message_text(*given, builtin_name, src))};
}

auto analyzer::message_operand(ref r, const source& src) -> result<stdx::option<operand>> {
    const auto inst{as_inst(r)};
    if (!inst || mod().tag_of(*inst) != tag::deferred) {
        return stdx::option<operand>{TRY(resolve_value(r, src))};
    }

    auto       rec{record(*inst)};
    const auto out{TRY(analyze_body(rec.body_field()))};
    if (jump_) { return stdx::option<operand>{}; }
    return out.yielded;
}

auto analyzer::message_text(const operand& op, std::string_view builtin_name, const source& src)
    -> result<gir::value> {
    auto&      ctx{comp_.ctx()};
    auto&      text_type{ctx.get_slice(types::mut::CONSTANT, false, ctx.get_int(8, false))};
    const auto text{TRY(coerce(op, text_type, src))};
    if (!text) {
        const auto& found{type_of(op)};
        if (found.is_poison()) { return stdx::err{stop::POISON}; }
        return comp_.report(u_,
                            src,
                            sema::error::MESSAGE_NOT_TEXT,
                            fmt::format("'{}' expects a '[]u8' message; found '{}'",
                                        builtin_name,
                                        ctx.type_display_name(found)));
    }
    return as_runtime(*text, src);
}

auto analyzer::known_message(gsl::span<const ref> args, usize index, const source& src)
    -> stdx::option<std::string> {
    if (const auto literal{string_literal(mod(), args, index)}) { return std::string{*literal}; }
    if (args.size() <= index) { return stdx::none; }

    // A message that can't be folded is left out, so nothing folding it records is kept
    const auto before{comp_.speculate()};
    const auto folded{[&] {
        const auto scope{comptime_scope()};
        return message_operand(args[index], src);
    }()};
    comp_.abandon(before);
    jump_.reset();
    if (!folded || !*folded) { return stdx::none; }
    const auto known{comptime_value(**folded)};
    return known ? entry{*this}.known_text(*known) : stdx::none;
}

auto analyzer::descriptor(gsl::span<const ref> args,
                          std::string_view     builtin_name,
                          std::string_view     info_name,
                          const source&        src) -> result<ip::index> {
    auto&      info{*TRY(comp_.prelude_type(info_name, u_, src))};
    const auto first{args.empty() ? stdx::option<operand>{}
                                  : stdx::option<operand>{TRY(resolve(args.front(), src))}};

    // One `.{ ... }` or descriptor value is the whole descriptor, anything else its fields in order
    const bool whole{
        args.size() == 1 && first &&
        (first->as_opt<anon_init>() || types::is_same_unqualified(type_of(*first), info))};
    if (!whole) { return positional_descriptor(args, first, builtin_name, info, src); }

    // An untyped `.{ ... }` descriptor is built at compile time, even in a runtime body
    const auto typed{[&] {
        const auto scope{comptime_scope()};
        return coerce_to(*first, info, src, {.what = use_site::kind::STORE});
    }()};
    if (!typed && typed.error() != stop::RUNTIME) { return stdx::err{typed.error()}; }
    const auto known{typed ? comptime_value(*typed) : stdx::option<ip::index>{}};
    if (!known) {
        return comp_.report(
            u_,
            src,
            sema::error::COMPTIME_EVALUATION_FAILED,
            fmt::format("'{}' expects a compile-time-known descriptor argument", builtin_name));
    }

    return *known;
}

auto analyzer::positional_descriptor(gsl::span<const ref>  args,
                                     stdx::option<operand> first,
                                     std::string_view      builtin_name,
                                     types::type&          info,
                                     const source&         src) -> result<ip::index> {
    TRY(comp_.require_fields(u_, src, info));
    const auto& st{info.get_data().as<types::struct_t>()};
    const auto  defaults{TRY(initializers{*this}.field_defaults(info))};
    const auto  fields{st.field_names.size()};

    // Trailing fields with defaults may be left out
    usize least{fields};
    while (least > 0 && defaults[least - 1].present()) { --least; }
    if (args.size() < least || args.size() > fields) {
        const auto count{least == fields ? fmt::format("{}", fields)
                                         : fmt::format("{} to {}", least, fields)};
        return comp_.report(u_,
                            src,
                            sema::error::ARITY_MISMATCH,
                            fmt::format("'{}' takes a descriptor or its {} fields ({}) as "
                                        "arguments, not {}",
                                        builtin_name,
                                        count,
                                        fmt::join(st.field_names, ", "),
                                        args.size()));
    }

    std::vector<stdx::option<ip::index>> elements(fields);
    for (usize i{0}; i < fields; ++i) {
        const auto at{i < args.size() ? arg_src(src, i).value_or(src) : src};
        const auto typed{[&] -> result<operand> {
            const auto scope{comptime_scope()};
            if (i >= args.size()) {
                return initializers{*this}.field_default(info, i, defaults[i], src);
            }
            const auto value{i == 0 ? *first : TRY(resolve(args[i], at))};
            return coerce_to(value, st.type_at(i), at, {.what = use_site::kind::STORE});
        }()};
        if (!typed && typed.error() != stop::RUNTIME) { return stdx::err{typed.error()}; }
        elements[i] = typed ? comptime_value(*typed) : stdx::none;
        if (!elements[i]) {
            return comp_.report(u_,
                                at,
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                fmt::format("'{}' expects a compile-time-known '{}'",
                                            builtin_name,
                                            st.field_names[i]));
        }
    }

    return comp_.constants().intern(ip::aggregate_value{std::move(elements)}, info);
}

auto analyzer::builtin_int_type(gsl::span<const ref> args, const source& src) -> result<operand> {
    const auto  desc{TRY(descriptor(args, "@Int", "IntInfo", src))};
    const auto& pool{comp_.constants()};
    const auto  bits_field{TRY(comptime_field(desc, "bits", src))};
    const auto  sign_field{TRY(comptime_field(desc, "signedness", src))};
    const auto  bits_index{comptime_value(bits_field)};
    const auto  sign_index{comptime_value(sign_field)};
    const auto  bits{bits_index ? int_of(pool, *bits_index) : stdx::none};
    const auto  sign{sign_index ? variant_name(*sign_index) : stdx::none};
    const bool  open{is_unknown(bits_field) || is_unknown(sign_field)};
    if (open) { return comp::bounded_bodies{comp_}.dependent_type("@Int(_)"); }
    if (!bits || !sign) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "`@Int` needs its descriptor's `bits` and `signedness` set");
    }

    const bool is_signed{*sign == "signed"};
    const auto width{bits->to_u128()};
    if (!width || *width > 65'535 || (is_signed && *width == 0)) {
        return comp_.report(
            u_,
            src,
            sema::error::LITERAL_OUT_OF_RANGE,
            fmt::format("'@Int' has no {} {}-bit integer type; widths are {}..65535",
                        *sign,
                        bits->to_string(),
                        is_signed ? 1 : 0));
    }

    return interned_type(comp_.ctx().get_int(static_cast<u16>(*width), is_signed));
}

auto analyzer::builtin_float_type(gsl::span<const ref> args, const source& src) -> result<operand> {
    const auto desc{TRY(descriptor(args, "@Float", "FloatInfo", src))};
    const auto bits_field{TRY(comptime_field(desc, "bits", src))};
    const auto bits_index{comptime_value(bits_field)};
    const auto bits{bits_index ? int_of(comp_.constants(), *bits_index) : stdx::none};
    if (is_unknown(bits_field)) { return comp::bounded_bodies{comp_}.dependent_type("@Float(_)"); }
    if (!bits) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "`@Float` needs its descriptor's `bits` set");
    }

    const auto width{bits->to_u128().value_or(0)};
    const auto kind{[&] -> stdx::option<types::type_kind> {
        switch (static_cast<u64>(width)) {
        case 16:  return types::type_kind::F16;
        case 32:  return types::type_kind::F32;
        case 64:  return types::type_kind::F64;
        case 80:  return types::type_kind::F80;
        case 128: return types::type_kind::F128;
        default:  return stdx::none;
        }
    }()};
    if (!kind || width > 128) {
        return comp_.report(
            u_,
            src,
            sema::error::LITERAL_OUT_OF_RANGE,
            fmt::format("'@Float' has no {}-bit floating-point type", bits->to_string()));
    }

    return interned_type(builtin(*kind));
}

auto analyzer::builtin_shaped_type(syntax::builtin_t    which,
                                   gsl::span<const ref> args,
                                   const source&        src) -> result<operand> {
    using syntax::builtin_t;
    const auto name{syntax::builtin_name(which)};
    const auto info{which == builtin_t::SLICE   ? "SliceInfo"
                    : which == builtin_t::ARRAY ? "ArrayInfo"
                                                : "PointerInfo"};
    const auto desc{TRY(descriptor(args, name, info, src))};
    auto&      ctx{comp_.ctx()};
    auto&      pool{comp_.constants()};
    const auto missing{[&](std::string_view field) -> stdx::err<stop> {
        return comp_.report(
            u_,
            src,
            sema::error::COMPTIME_EVALUATION_FAILED,
            fmt::format(
                "'{}': descriptor is missing a compile-time-known '{}' field", name, field));
    }};
    const auto flag{[&](std::string_view field) -> result<bool> {
        const auto known{TRY(synthesized{*this}.known_field(desc, field, src))};
        const auto value{known ? known_as<bool>(pool, *known) : stdx::none};
        if (!value) { return missing(field); }
        return *value;
    }};

    const auto child_index{TRY(synthesized{*this}.known_field(desc, "child", src))};
    if (!child_index || !pool.is_type(*child_index)) { return missing("child"); }
    auto& child{pool.type_at(*child_index)};
    // An array's mutability is its path's, so only a view's descriptor says `is_mut`
    const bool is_mut{which != builtin_t::ARRAY && TRY(flag("is_mut"))};
    auto       mods{is_mut ? types::mut::MUTABLE : types::mut::CONSTANT};
    if (TRY(flag("is_volatile"))) { mods |= types::mut::VOLATILE; }

    // An `alignment` that holds a value is an `align(n)`, which a reference can't take
    const auto alignment{[&] -> result<stdx::option<types::alignment>> {
        const auto known{TRY(synthesized{*this}.known_field(desc, "alignment", src))};
        const auto held{known ? option_payload(pool, *known) : stdx::none};
        if (!held) { return stdx::none; }
        const auto value{int_of(pool, *held)};
        if (which == builtin_t::REFERENCE) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("'{}': a reference has no `align(n)`, so its "
                                            "alignment must be empty",
                                            name));
        }
        return stdx::option<types::alignment>{
            TRY(type_checks{*this}.checked_alignment(value, src))};
    }};
    switch (which) {
    case builtin_t::POINTER: return interned_type(ctx.get_pointer(mods, child, TRY(alignment())));
    case builtin_t::REFERENCE:
        TRY(alignment());
        return interned_type(ctx.get_reference(mods, child));
    case builtin_t::SLICE: {
        const bool sentinel{TRY(flag("sentinel"))};
        if (sentinel) { TRY(type_checks{*this}.check_sentinel_element(child, src)); }
        return interned_type(ctx.get_slice(mods, sentinel, child, TRY(alignment())));
    }
    default: break;
    }

    const auto len_index{TRY(synthesized{*this}.known_field(desc, "len", src))};
    const auto length{len_index ? type_checks{*this}.length_of(*len_index) : stdx::none};
    if (!length) { return missing("len"); }
    const bool sentinel{TRY(flag("sentinel"))};
    if (sentinel) { TRY(type_checks{*this}.check_sentinel_element(child, src)); }
    return interned_type(ctx.get_array(mods, sentinel, *length, child));
}

auto analyzer::builtin_fn_type(gsl::span<const ref> args, const source& src) -> result<operand> {
    const auto desc{TRY(descriptor(args, "@Fn", "FnInfo", src))};
    auto&      ctx{comp_.ctx()};
    auto&      pool{comp_.constants()};
    const auto fail{[&](sema::error code, std::string message) -> stdx::err<stop> {
        return comp_.report(u_, src, code, std::move(message));
    }};
    const auto missing{[&](std::string_view field) {
        return fail(
            sema::error::COMPTIME_EVALUATION_FAILED,
            fmt::format("'@Fn': descriptor is missing a compile-time-known '{}' field", field));
    }};
    const auto flag{[&](std::string_view field) -> result<bool> {
        const auto known{TRY(synthesized{*this}.known_field(desc, field, src))};
        const auto value{known ? known_as<bool>(pool, *known) : stdx::none};
        if (!value) { return missing(field); }
        return *value;
    }};

    const auto params_index{TRY(synthesized{*this}.known_field(desc, "params", src))};
    const auto params{params_index ? known_as<ip::aggregate_value>(pool, *params_index)
                                   : stdx::none};
    if (!params) { return missing("params"); }
    const std::vector<stdx::option<ip::index>> elements{params->elements};
    const auto ret_index{TRY(synthesized{*this}.known_field(desc, "return_type", src))};
    if (!ret_index || !pool.is_type(*ret_index)) { return missing("return_type"); }
    auto&      ret{pool.type_at(*ret_index)};
    const bool variadic{TRY(flag("variadic"))};
    const bool has_self{TRY(flag("has_self"))};
    const bool erased{TRY(flag("erased"))};
    const auto conv_index{TRY(synthesized{*this}.known_field(desc, "callconv", src))};
    const auto conv_name{conv_index ? variant_name(*conv_index) : stdx::none};
    if (!conv_name) { return missing("callconv"); }
    const auto conv{ast::calling_convention_from_name(*conv_name)};
    if (!conv) {
        return fail(sema::error::TYPE_MISMATCH,
                    fmt::format("'@Fn': unknown calling convention '{}'", *conv_name));
    }

    if (erased && has_self) {
        return fail(sema::error::TYPE_MISMATCH,
                    "'@Fn': a method-shaped (`has_self`) type is never erased; set "
                    "`.erased = false`");
    }

    if (erased && *conv != ast::calling_convention::AUTO) {
        return fail(sema::error::CALLCONV_REQUIRES_EXTERN_FN,
                    "`callconv(...)` only applies to an `extern fn(...)` type; a `dyn Fn(...)` has "
                    "ghoti's own calling convention");
    }

    const auto param_types{ctx.pool.get_many_unsafe(elements.size())};
    for (usize i{0}; i < elements.size(); ++i) {
        if (!elements[i] || !pool.is_type(*elements[i])) {
            return fail(sema::error::COMPTIME_EVALUATION_FAILED,
                        "'@Fn': every element of 'params' must be a compile-time-known type");
        }

        param_types[i] = &pool.type_at(*elements[i]);
    }

    return interned_type(
        ctx.get_function_like(param_types, ret, has_self, variadic, *conv, erased));
}

auto analyzer::builtin_target(syntax::builtin_t which, const source& src) -> result<operand> {
    auto&      ctx{comp_.ctx()};
    auto&      pool{comp_.constants()};
    const auto facts{ctx.target_info.facts};
    if (which == syntax::builtin_t::TARGET_PTR_BITS) {
        return operand{intern_int(
            pool, big_int{u128{facts.ptr_bits}}, builtin(types::type_kind::COMPTIME_INT))};
    }

    if (which == syntax::builtin_t::TARGET_TRIPLE) {
        auto& text{ctx.get_slice(types::mut::CONSTANT, true, ctx.get_int(8, false))};
        return operand{pool.intern(ctx.target_info.triple, text)};
    }

    const auto [enum_name, member]{[&] -> std::pair<std::string_view, std::string_view> {
        switch (which) {
        case syntax::builtin_t::TARGET_OS:     return {"Os", facts.os};
        case syntax::builtin_t::TARGET_ARCH:   return {"Arch", facts.arch};
        case syntax::builtin_t::TARGET_ABI:    return {"Abi", facts.abi};
        case syntax::builtin_t::TARGET_ENDIAN: return {"Endian", facts.endian};
        case syntax::builtin_t::OPTIMIZE_MODE:
            return {"OptimizeMode", sema::optimize_mode_name(ctx.build_mode)};
        default: return {"Family", facts.family};
        }
    }()};

    auto&       enum_type{*TRY(comp_.prelude_type(enum_name, u_, src))};
    const auto& en{enum_type.get_data().as<types::enum_t>()};
    const bool  listed{std::ranges::contains(en.variant_names, member)};
    if (!listed) {
        return comp_.report(
            u_,
            src,
            sema::error::UNSUPPORTED_TARGET,
            fmt::format(
                "The target's {} '{}' isn't one `builtin.{}` lists", enum_name, member, enum_name));
    }

    return enum_constant(enum_type, member, src);
}

auto analyzer::builtin_vector_type(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    auto&       ctx{comp_.ctx()};
    const auto& pool{comp_.constants()};
    const auto  arg_src{[&](usize i) {
        return i < args.size()
                   ? as_inst(args[i]).transform([&](inst_id a) { return src_of(a); }).value_or(src)
                   : src;
    }};
    const auto  unknown{[&](usize arg, std::string_view what) -> result<operand> {
        return comp_.report(u_,
                            arg_src(arg),
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("'@Vector' needs a compile-time-known {}", what));
    }};

    // `@Vector(auto, auto)` takes the lanes of what it is given
    if (reads_pattern_ && args.size() == 2) {
        const auto lanes{TRY(resolve(args[0], src))};
        const auto of{TRY(resolve(args[1], src))};
        const auto is_auto{[&](const operand& op) {
            const auto known{comptime_value(op)};
            return known && pool.is_type(*known) &&
                   comp::generics::holds_auto(pool.type_at(*known));
        }};
        // A count is a bare `auto`, where a lane may be any pattern
        const auto lanes_type{comptime_value(lanes)};
        const bool any_count{lanes_type && pool.is_type(*lanes_type) &&
                             pool.type_at(*lanes_type).get_kind() == types::type_kind::AUTO &&
                             !pool.type_at(*lanes_type).get_data().is<types::ctor_pattern>()};
        if (any_count || is_auto(of)) {
            const auto count{any_count ? types::element_count::any()
                                       : TRY(type_checks{*this}.array_length(args[0], arg_src(0)))};
            return interned_type(
                ctx.get_vector(types::mut::CONSTANT, count, *TRY(denoted_type(of, arg_src(1)))));
        }
    }

    stdx::option<big_int>      len;
    stdx::option<types::type&> lane;
    const auto                 desc{TRY(descriptor(args, "@Vector", "VectorInfo", src))};
    const auto                 len_index{TRY(synthesized{*this}.known_field(desc, "len", src))};
    const auto                 child_index{TRY(synthesized{*this}.known_field(desc, "child", src))};
    const auto length{len_index ? type_checks{*this}.length_of(*len_index) : stdx::none};
    const bool open{length && !length->known()};
    if (len_index) { len = int_of(pool, *len_index); }
    if (!len && !open) { return unknown(0, "lane count"); }
    if (!child_index || !pool.is_type(*child_index)) { return unknown(1, "lane type"); }
    lane.emplace(pool.type_at(*child_index));

    const auto count{open ? stdx::none : len->to_i128()};
    if (!open && (!count || *count < 1 || *count > i128{types::MAX_VECTOR_LEN})) {
        const auto shown{count ? std::clamp<i128>(*count, 0, i128{types::MAX_VECTOR_LEN} + 1)
                               : i128{0}};
        return comp_.report(u_,
                            arg_src(0),
                            sema::error::TYPE_MISMATCH,
                            fmt::format("'@Vector' has {} lanes; it needs 1..{}",
                                        static_cast<i64>(shown),
                                        types::MAX_VECTOR_LEN));
    }

    auto&      lane_type{ctx.as_lane(*lane)};
    const bool bounded{lane_type.get_kind() == types::type_kind::STAND_IN};
    if (const auto why{bounded ? stdx::none : types::vector_lane_rejection(lane_type)}) {
        return comp_.report(u_,
                            arg_src(args.size() == 1 ? 0 : 1),
                            sema::error::TYPE_MISMATCH,
                            fmt::format("'{}' can't be a '@Vector' lane: {}",
                                        ctx.type_display_name(lane_type),
                                        *why));
    }

    return interned_type(
        ctx.get_vector(types::mut::CONSTANT,
                       open ? *length : types::element_count{static_cast<usize>(*count)},
                       lane_type));
}

auto analyzer::builtin_panic(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(expect_arity(args, 0, 1, src));
    if (is_comptime()) {
        const auto text{known_message(args, 0, src)};
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("Reached `@panic` while evaluating at compile time{}",
                                        text ? fmt::format(": {}", *text) : std::string{}));
    }

    if (args.empty()) {
        TRY(emit_panic(gir::checks::PANIC, src));
        return void_value();
    }
    if (const auto text{string_literal(mod(), args, 0)}) {
        TRY(emit_panic(*text, src));
        return void_value();
    }

    // A message known at compile time is a constant, any other is passed on as it is
    const auto given{TRY(resolve_value(args.front(), src))};
    const auto known{comptime_value(given)};
    if (const auto text{known ? entry{*this}.known_text(*known) : stdx::none}) {
        TRY(emit_panic(*text, src));
        return void_value();
    }

    const auto message{TRY(message_text(given, "@panic", src))};
    TRY(emit_panic(message, comp_.location_of(u_, src).one_based(), src));
    return void_value();
}

auto analyzer::builtin_implements(gsl::span<const ref> args, const source& src) -> result<operand> {
    TRY(expect_arity(args, 2, src));
    // A value stands for its type, as `@TypeOf(value)` would
    const auto subject{TRY(resolve_value(args[0], src))};
    const auto known{comptime_value(subject)};
    auto&      target{known && comp_.constants().is_type(*known) ? comp_.constants().type_at(*known)
                                                                 : type_of(subject)};
    auto&      iface{*TRY(resolve_type(args[1], src))};
    auto&      bool_type{builtin(types::type_kind::BOOL)};
    // An interface, one with associated types pinned, or `!I` asking about a negative impl
    if (!types::is_bound_kind(iface.get_kind())) {
        return operand{comp_.constants().intern(false, bool_type)};
    }

    const bool found{dyn_meets(target, iface) ||
                     TRY(comp::conformance{comp_}.implements(target, iface))};
    return operand{comp_.constants().intern(found, bool_type)};
}

auto analyzer::builtin_instance_of(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(expect_arity(args, 2, src));
    const auto  subject{TRY(resolve_value(args[0], src))};
    const auto  known{comptime_value(subject)};
    const auto& target{known && comp_.constants().is_type(*known)
                           ? comp_.constants().type_at(*known)
                           : type_of(subject)};

    // The constructor arrives as itself, or as a compile-time value through a `comptime` parameter
    const auto                ctor_operand{TRY(resolve_value(args[1], src))};
    stdx::option<generic_fn&> ctor;
    if (const auto g{ctor_operand.as_opt<generic_ref>()}) { ctor = *g->fn; }
    if (const auto value{comptime_value(ctor_operand)}; !ctor && value) {
        ctor = comp_.known_generic(*value);
    }
    const auto returns_type{[&](generic_fn& g) -> result<bool> {
        const auto& signature{TRY(comp_.generic_value_type(g))->get_data()};
        const auto  fn{signature.as_opt<types::function>()};
        return fn && fn->return_type.get_kind() == types::type_kind::TYPE;
    }};
    if (!ctor || !TRY(returns_type(*ctor))) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "'@instanceOf' takes a type constructor: a function of `comptime` "
                            "parameters returning `type`");
    }

    const auto n{comp_.nominal_of(target)};
    const bool made{n && n->creator && n->creator->owner.get() == ctor->owner.get() &&
                    n->creator->decl == ctor->decl};
    return operand{comp_.constants().intern(made, builtin(types::type_kind::BOOL))};
}

} // namespace ghoti::sema::analysis
