#include <algorithm>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/ip/pool.hh"
#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/compilation.hh"
#include "compiler/sema/analysis/helpers.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/fixes.hh"
#include "compiler/sema/type.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/syntax/builtins.hh"

namespace ghoti::sema::analysis {

namespace {

enum class status : u8 {
    DEFINED,
    UNDEFINED,
    MAYBE, // undefined on some paths here and defined on others
};

struct binding_state {
    status is{status::DEFINED};
    // The store or move that last left the binding undefined
    stdx::option<inst_id> cause{};
    // Whether its value was handed on, so even a borrow of it is a use of nothing
    bool moved{false};
    // The fields every path here has written, by leaf, while it is not yet defined
    u64 written{0};

    [[nodiscard]] auto operator==(const binding_state&) const noexcept -> bool = default;
};

// What a load of a whole local is for
enum class load_use : u8 {
    READ,
    NONE,  // `_ = x`, or a `for` that borrows its elements
    LEAVE, // `return x` or `break :label x`, after which the binding is out of reach
    WRITE, // a `for` that captures its elements by `&mut`, or a memory builtin's destination
};

// A defined binding has written every field
[[nodiscard]] constexpr auto written_on(const binding_state& s) noexcept -> u64 {
    return s.is == status::DEFINED ? ~u64{0} : s.written;
}

// The fields through which a leaf of a struct is reached, outermost first
using field_path = std::vector<std::string_view>;

// A field the tracking doesn't look inside, and whether it is an array, whose `len` is static
struct leaf_field {
    field_path path;
    bool       array{false};
};

// The most leaves a struct's fields are tracked by, one bit each
constexpr usize MAX_LEAVES{64};

using bindings = std::vector<binding_state>;
// None where no path arrives, as after a `return`
using flow_state = stdx::option<bindings>;
using pending = ankerl::unordered_dense::map<inst_id, flow_state>;

[[nodiscard]] auto same(const flow_state& a, const flow_state& b) -> bool {
    if (!a || !b) { return !a && !b; }
    return *a == *b;
}

[[nodiscard]] auto join(flow_state a, const flow_state& b) -> flow_state {
    if (!a) { return b; }
    if (!b) { return a; }
    for (usize i{0}; i < a->size(); ++i) {
        auto&       mine{(*a)[i]};
        const auto& theirs{(*b)[i]};
        if (mine == theirs) { continue; }
        const auto& why{mine.is == status::DEFINED ? theirs : mine};
        const bool  undefined{mine.is == status::UNDEFINED && theirs.is == status::UNDEFINED};
        mine = {.is      = undefined ? status::UNDEFINED : status::MAYBE,
                .cause   = why.cause,
                .moved   = why.moved,
                .written = written_on(mine) & written_on(theirs)};
    }
    return a;
}

[[nodiscard]] auto same_node(const source& a, const source& b) -> bool {
    const auto x{a.as_opt<ast::node_id>()};
    const auto y{b.as_opt<ast::node_id>()};
    return x && y && x->get_index() == y->get_index();
}

// A use of a tracked binding that reads none of its value
[[nodiscard]] constexpr auto uses_place_only(tag t) noexcept -> bool {
    switch (t) {
    case tag::field_val:
    case tag::field_ptr:
    case tag::elem_val:
    case tag::elem_ptr:
    case tag::slice:
    case tag::ref_of:
    case tag::address_of:
    case tag::discard:
    case tag::for_iter:   return true;
    default:              return false;
    }
}

// Whether a value is built from its operands, as a call's is and what a `match` tests isn't
[[nodiscard]] constexpr auto builds_value(tag t) noexcept -> bool {
    switch (t) {
    case tag::match:
    case tag::block:
    case tag::block_comptime:
    case tag::condbr:
    case tag::condbr_comptime:
    case tag::unwrap_branch:
    case tag::eval_branch:
    case tag::loop:
    case tag::for_iter:
    case tag::bool_and:
    case tag::bool_or:
    case tag::closure:
    case tag::deferred:        return false;
    default:                   return true;
    }
}

// Declarations nested in a body, which run as bodies of their own or not at all
[[nodiscard]] constexpr auto is_nested_declaration(tag t) noexcept -> bool {
    switch (t) {
    case tag::func:
    case tag::struct_decl:
    case tag::union_decl:
    case tag::enum_decl:
    case tag::interface_decl:
    case tag::impl_decl:
    case tag::type_of:        return true;
    default:                  return false;
    }
}

template <typename OnRef, typename OnBody>
auto each_field(gsl::span<const field> schema,
                record_reader&         rec,
                const OnRef&           on_ref,
                const OnBody&          on_body) -> void {
    for (const auto& f : schema) {
        switch (f.kind) {
        case field_kind::REF:
            if (const auto r{rec.ref_field()}) { on_ref(*r); }
            break;
        case field_kind::U32:   rec.skip_u32(); break;
        case field_kind::DECL:  DISCARD(rec.decl_field()); break;
        case field_kind::INDEX: rec.skip_index(); break;
        case field_kind::INST:  DISCARD(rec.inst_field()); break;
        case field_kind::STR:   rec.skip_str(); break;
        case field_kind::BODY:  on_body(rec.body_field()); break;
        case field_kind::REFS:
            for (const auto r : rec.refs_field()) { on_ref(r); }
            break;
        case field_kind::WORDS: DISCARD(rec.words_field()); break;
        case field_kind::LIST:
            for (u32 i{0}, count{rec.count()}; i < count; ++i) {
                each_field(f.items, rec, on_ref, on_body);
            }
            break;
        }
    }
}

} // namespace

// Walks a function's analyzed body in order, tracking which locals hold a value
class definedness {
  public:
    // `evaluated` says the body ran at compile time, where Sema followed one path of it
    definedness(analyzer& a, bool evaluated) noexcept
        : a_{a}, mod_{a.mod()}, marked_{a.comp_.ctx().move_only_types}, evaluated_{evaluated},
          comptime_depth_{evaluated ? 1U : 0U} {}

    auto run(gsl::span<const inst_id> body) -> void {
        collect(body);
        if (tracked_.empty() && !copies_matter_) { return; }
        DISCARD(walk(body, bindings(tracked_.size())));
    }

  private:
    template <typename OnRef, typename OnBody>
    auto each_operand(inst_id inst, const OnRef& on_ref, const OnBody& on_body) const -> void {
        const auto  t{mod_.tag_of(inst)};
        const auto& d{mod_.data_of(inst)};
        switch (payload_of(t)) {
        case payload_kind::NONE:
        case payload_kind::INT:
        case payload_kind::STR:  return;
        case payload_kind::UN:   on_ref(d.un.operand); return;
        case payload_kind::BIN:
            on_ref(d.bin.lhs);
            on_ref(d.bin.rhs);
            return;
        case payload_kind::PL: {
            record_reader rec{mod_, d.pl.extra};
            each_field(schema_of(t), rec, on_ref, on_body);
            return;
        }
        }
    }

    [[nodiscard]] auto is_undefined(ref value) const -> bool {
        if (value == to_ref(well_known::undefined)) { return true; }
        const auto inst{as_inst(value)};
        const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
        if (held == a_.values_.end()) { return false; }
        const auto known{a_.comptime_value(held->second)};
        return known && known_is<ip::undefined_value>(a_.comp_.constants(), *known);
    }

    // A value an evaluated body computed holds for the path it took, unless `forced` to be known
    [[nodiscard]] auto known_condition(ref cond, bool forced = false) const -> stdx::option<bool> {
        if (cond == to_ref(well_known::bool_true)) { return true; }
        if (cond == to_ref(well_known::bool_false)) { return false; }
        const auto inst{as_inst(cond)};
        const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
        if (held == a_.values_.end() || (evaluated_ && !forced)) { return stdx::none; }
        const auto known{a_.comptime_value(held->second)};
        if (!known) { return stdx::none; }
        if (const auto value{known_as<bool>(a_.comp_.constants(), *known)}) { return *value; }
        return stdx::none;
    }

    [[nodiscard]] auto tracked(ref r) const -> stdx::option<usize> {
        const auto inst{as_inst(r)};
        if (!inst) { return stdx::none; }
        if (const auto it{tracked_.find(*inst)}; it != tracked_.end()) { return it->second; }
        return stdx::none;
    }

    // The type of the value an instruction made, or of what a binding holds
    [[nodiscard]] auto type_held(ref r) const -> stdx::option<const sema::type&> {
        const auto inst{as_inst(r)};
        const auto held{inst ? a_.values_.find(*inst) : a_.values_.end()};
        if (held == a_.values_.end()) { return stdx::none; }
        if (const auto slot{held->second.as_opt<place>()}) { return *slot->pointee; }
        if (const auto slot{held->second.as_opt<slot_value>()}) { return *slot->type; }
        if (const auto value{held->second.as_opt<gir::value>()}) { return value->type; }
        if (const auto memory{held->second.as_opt<comptime_place>()};
            memory && memory->path.empty()) {
            return a_.comp_.alloc_at(*memory).type;
        }
        const auto  known{held->second.as_opt<ip::index>()};
        const auto& pool{a_.comp_.constants()};
        if (known && !pool.is_type(*known)) { return pool.value_at(*known).type; }
        return stdx::none;
    }

    [[nodiscard]] auto move_only(ref r) -> bool {
        const auto type{type_held(r)};
        if (!type) { return false; }
        const auto [known, fresh]{copyable_.try_emplace(type.get(), false)};
        if (fresh) { known->second = !sema::is_move_only(marked_, *type); }
        copies_matter_ = copies_matter_ || !known->second;
        return !known->second;
    }

    // An immutable binding, which every use names directly
    [[nodiscard]] auto names_value(ref r) const -> bool {
        const auto inst{as_inst(r)};
        if (!inst) { return false; }
        const auto t{mod_.tag_of(*inst)};
        return t == tag::let_value || t == tag::param || t == tag::bind;
    }

    [[nodiscard]] auto declared_undefined(inst_id let) const -> bool {
        auto rec{a_.record(let)};
        rec.skip_str().skip_ref();
        const auto init{rec.ref_field()};
        return init && is_undefined(*init);
    }

    // Finds the locals a store or a move leaves undefined, which are the only ones worth tracking
    auto collect(gsl::span<const inst_id> body) -> void {
        for (const auto inst : body) {
            const auto t{mod_.tag_of(inst)};
            if (is_nested_declaration(t)) { continue; }
            if (t == tag::store) {
                const auto& d{mod_.data_of(inst)};
                const auto  target{as_inst(d.bin.lhs)};
                if (target && mod_.tag_of(*target) == tag::alloc_mut && is_undefined(d.bin.rhs)) {
                    track(*target);
                }
            }

            if (t == tag::move) { track(*as_inst(mod_.data_of(inst).un.operand)); }
            if (t == tag::ret_value || t == tag::ret) {
                note_returned(mod_.data_of(inst).un.operand);
            }

            if (t == tag::let_value && declared_undefined(inst)) { track(inst); }

            // A move-only binding may be handed on by a `return` or a `break`, which moves it
            const auto operand{t == tag::load ? mod_.data_of(inst).un.operand : ref{}};
            const bool reads_part{t == tag::load || t == tag::field_val || t == tag::elem_val ||
                                  t == tag::deref};
            if (reads_part && move_only(inst_ref(inst)) && tracks_alloc(operand)) {
                track(*as_inst(operand));
            }
            each_operand(
                inst,
                [&](ref r) {
                    if (names_value(r) && move_only(r)) { track(*as_inst(r)); }
                },
                [&](gsl::span<const inst_id> nested) { collect(nested); });
        }
    }

    // What a `return` hands on: its value, and each value that one is built from
    auto note_returned(ref value) -> void {
        const auto inst{as_inst(value)};
        if (!inst || names_value(value) || !returned_.insert(*inst).second) { return; }
        // What a `match` or an `if` tests isn't part of what its arms yield
        if (!builds_value(mod_.tag_of(*inst))) { return; }
        each_operand(*inst, [&](ref part) { note_returned(part); }, [](auto) {});
    }

    [[nodiscard]] auto tracks_alloc(ref r) const -> bool {
        const auto inst{as_inst(r)};
        return inst && mod_.tag_of(*inst) == tag::alloc_mut;
    }

    auto track(inst_id binding) -> void {
        if (tracked_.try_emplace(binding, tracked_.size()).second) { order_.emplace_back(binding); }
    }

    [[nodiscard]] auto walk(gsl::span<const inst_id> body, flow_state state) -> flow_state {
        for (usize i{0}; i < body.size() && state; ++i) {
            const auto inst{body[i]};
            const auto t{mod_.tag_of(inst)};
            rest_ = body.subspan(i + 1);
            if (t == tag::str) { continue; }
            if (t == tag::yield) {
                check_uses(inst, *state);
                return state;
            }

            // Sema stops at what nothing reaches, such as code after a call that never returns
            if (!evaluated_ && !a_.values_.contains(inst)) { return stdx::none; }
            state =
                step(inst, std::move(*state), t == tag::load ? use_of(body, i) : load_use::READ);
            if (a_.path_ends_.contains(inst) || never_returns(inst)) { return stdx::none; }
        }
        if (state) { settle_part(stdx::none, *state); }
        pending_part_.reset();
        return state;
    }

    // What becomes of the value `body[at]` loads, which decides whether the load reads it at all
    [[nodiscard]] auto use_of(gsl::span<const inst_id> body, usize at) const -> load_use {
        const auto loaded{inst_ref(body[at])};
        const auto rest{body.subspan(at + 1)};
        if (!rest.empty() && mod_.tag_of(rest.front()) == tag::discard &&
            mod_.data_of(rest.front()).un.operand == loaded) {
            return load_use::NONE;
        }
        if (!rest.empty() && leaves_with(rest.front(), loaded)) { return load_use::LEAVE; }

        // A memory builtin such as `@memset` fills the buffer it is given first
        if (!rest.empty() && mod_.tag_of(rest.front()) == tag::mem_view &&
            mod_.data_of(rest.front()).un.operand == loaded) {
            const bool destination{mod_.data_of(rest.front()).un.aux >= MEM_VIEW_BUILTIN};
            return destination ? load_use::WRITE : load_use::READ;
        }

        // A `for` names what it iterates just before it, and its captures say how it takes it
        const auto loop{
            std::ranges::find(rest, tag::for_iter, [&](inst_id i) { return mod_.tag_of(i); })};
        if (loop == rest.end()) { return load_use::READ; }
        auto rec{a_.record(*loop)};
        rec.skip_str().skip_u32();
        const auto iterables{rec.refs_field()};
        const auto slot{std::ranges::find(iterables, loaded)};
        if (slot == iterables.end()) { return load_use::READ; }

        using enum ast::type_modifier::modifier;
        for (const auto inst : rec.body_field()) {
            if (mod_.tag_of(inst) != tag::bind) { break; }
            auto bound{a_.record(inst)};
            bound.skip_str();
            if (bound.u32_field() != static_cast<u32>(slot - iterables.begin())) { continue; }
            switch (static_cast<ast::type_modifier::modifier>(bound.u32_field())) {
            case MUT_REF:
            case MUT_PTR: return load_use::WRITE;
            case REF:
            case PTR:     return load_use::NONE;
            default:      return load_use::READ;
            }
        }
        return load_use::READ;
    }

    // A builtin that ends the path it is on, which an evaluated body leaves no other trace of
    [[nodiscard]] auto never_returns(inst_id inst) const -> bool {
        if (!evaluated_ || mod_.tag_of(inst) != tag::builtin) { return false; }
        const auto which{static_cast<syntax::builtin_t>(a_.record(inst).u32_field())};
        return which == syntax::builtin_t::PANIC || which == syntax::builtin_t::TRAP ||
               which == syntax::builtin_t::COMPILE_ERROR || which == syntax::builtin_t::FAIL;
    }

    // Whether the value `made` is only lent: compared with `==`, or borrowed for a `&T` parameter
    [[nodiscard]] auto only_lent(ref made) const -> bool {
        for (const auto next : rest_.first(std::min<usize>(rest_.size(), 4))) {
            const auto  t{mod_.tag_of(next)};
            const auto& d{mod_.data_of(next)};
            const bool  compares{t >= tag::cmp_eq && t <= tag::cmp_ge};
            if (compares && (d.bin.lhs == made || d.bin.rhs == made)) { return true; }
            const bool calls{t == tag::call || t == tag::field_call};
            if (calls && a_.borrowed_args_.contains(analyzer::borrowed_key(next, made))) {
                return true;
            }
        }
        return false;
    }

    // Whether `inst` is the `return` or `break` that carries `value` out
    [[nodiscard]] auto leaves_with(inst_id inst, ref value) const -> bool {
        const auto  t{mod_.tag_of(inst)};
        const auto& d{mod_.data_of(inst)};
        if (t == tag::ret_value || t == tag::ret) { return d.un.operand == value; }
        return t == tag::break_to && d.bin.rhs == value;
    }

    [[nodiscard]] auto step(inst_id inst, bindings state, load_use use) -> flow_state {
        const auto  t{mod_.tag_of(inst)};
        const auto& d{mod_.data_of(inst)};
        if (is_nested_declaration(t)) { return state; }
        check_uses(inst, state);

        switch (t) {
        // A declaration a loop runs again makes a new binding, whatever became of the last one
        case tag::alloc_mut:
        case tag::bind:
            if (const auto binding{tracked(inst_ref(inst))}) { state[*binding] = {}; }
            return state;
        case tag::let_value:
            if (const auto binding{tracked(inst_ref(inst))}) {
                state[*binding] = declared_undefined(inst)
                                      ? binding_state{.is = status::UNDEFINED, .cause = inst}
                                      : binding_state{};
            }
            return state;
        case tag::move:
            state[*tracked(d.un.operand)] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
            return state;
        case tag::load: {
            const auto binding{tracked(d.un.operand)};
            const bool reads{use == load_use::READ || use == load_use::LEAVE};
            if (const auto place{binding ? stdx::none : field_place_of(d.un.operand)}) {
                if (reads) { read_field(*place, inst, state); }
                if (use == load_use::WRITE) { write_field(*place, state); }
            }
            if (binding && reads) { read(*binding, inst, state); }
            if (binding && use == load_use::WRITE) { fill(*binding, state); }
            if (!reads || !move_only(inst_ref(inst)) || only_lent(inst_ref(inst))) { return state; }

            // Leaving with a whole binding hands it on, and any other read would copy it
            if (binding && (use == load_use::LEAVE || returned_.contains(inst))) {
                state[*binding] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
            } else {
                copy(inst, d.un.operand, inst_ref(inst));
            }
            return state;
        }
        case tag::store:
            if (const auto binding{tracked(d.bin.lhs)}) {
                state[*binding] = is_undefined(d.bin.rhs)
                                      ? binding_state{.is = status::UNDEFINED, .cause = inst}
                                      : binding_state{};
            } else if (const auto place{field_place_of(d.bin.lhs)};
                       place && !is_undefined(d.bin.rhs)) {
                write_field(*place, state);
            }
            return state;
        case tag::ref_of:
        case tag::address_of: {
            auto       rec{a_.record(inst)};
            const auto target{*rec.ref_field()};
            const auto binding{tracked(target)};
            const bool writable{(rec.u32_field() & (flags::MUT | flags::LENIENT)) != 0};
            if (binding && writable) { fill(*binding, state); }
            if (const auto place{binding || !writable ? stdx::none : field_place_of(target)}) {
                write_field(*place, state);
            }
            return state;
        }
        case tag::slice: {
            auto       rec{a_.record(inst)};
            const auto target{*rec.ref_field()};
            if (const auto binding{tracked(target)}) { fill(*binding, state); }
            if (const auto place{field_place_of(target)}) { write_field(*place, state); }
            return state;
        }
        case tag::asm_expr: {
            auto rec{a_.record(inst)};
            rec.skip_str().skip_ref();
            for (u32 i{0}, count{rec.count()}; i < count; ++i) {
                rec.skip_str();
                if (const auto binding{tracked(*rec.ref_field())}) { state[*binding] = {}; }
            }
            return state;
        }
        case tag::closure:    return capture(inst, std::move(state));
        case tag::field_call: return call_method(inst, std::move(state));
        case tag::break_to:
            leave(breaks_, *as_inst(d.bin.lhs), std::move(state));
            return stdx::none;
        case tag::repeat:
            leave(repeats_, *as_inst(d.un.operand), std::move(state));
            return stdx::none;
        case tag::ret:
        case tag::ret_residual:
        case tag::unreachable:    return stdx::none;
        case tag::block:
        case tag::block_comptime: {
            auto rec{a_.record(inst)};
            rec.skip_str();
            comptime_depth_ += t == tag::block_comptime ? 1 : 0;
            auto out{walk(rec.body_field(), std::move(state))};
            comptime_depth_ -= t == tag::block_comptime ? 1 : 0;
            return join(std::move(out), take(breaks_, inst));
        }
        case tag::condbr:
        case tag::condbr_comptime: {
            auto       rec{a_.record(inst)};
            const auto known{known_condition(*rec.ref_field(), t == tag::condbr_comptime)};
            const auto then_body{rec.body_field()};
            const auto else_body{rec.body_field()};
            auto       out{known == false ? flow_state{} : walk(then_body, state)};
            return join(std::move(out), known == true ? flow_state{} : walk(else_body, state));
        }
        case tag::unwrap_branch: {
            auto rec{a_.record(inst)};
            rec.skip_ref();
            auto out{walk(rec.body_field(), state)};
            return join(std::move(out), walk(rec.body_field(), state));
        }
        case tag::eval_branch: {
            auto       rec{a_.record(inst)};
            const auto comptime_body{rec.body_field()};
            const auto runtime_body{rec.body_field()};
            return walk(comptime_depth_ > 0 ? comptime_body : runtime_body, std::move(state));
        }
        case tag::loop:     return loop(inst, std::move(state));
        case tag::for_iter: return for_loop(inst, std::move(state));
        case tag::match:    return match(inst, std::move(state));
        default:            break;
        }

        // Any other body an instruction holds may run or not, such as the right side of an `and`
        flow_state out{state};
        each_operand(
            inst,
            [](ref) {},
            [&](gsl::span<const inst_id> nested) {
                out = join(std::move(out), walk(nested, state));
            });
        return out;
    }

    // Reports the operands that name a moved binding, or read an immutable one that holds nothing
    auto check_uses(inst_id inst, bindings& state) -> void {
        settle_part(inst, state);
        const auto t{mod_.tag_of(inst)};
        const auto assigned{t == tag::store ? tracked(mod_.data_of(inst).bin.lhs) : stdx::none};
        each_operand(
            inst,
            [&](ref r) {
                const auto binding{tracked(r)};
                if (!binding || binding == assigned || state[*binding].is == status::DEFINED) {
                    return;
                }
                if (state[*binding].moved) { return use_after_move(*binding, inst, state); }

                // A `let mut` is read through a load, and what else names it only borrows it
                const bool by_value{mod_.tag_of(*as_inst(r)) != tag::alloc_mut &&
                                    !uses_place_only(t) && t != tag::field_call};
                if (by_value) { read(*binding, inst, state); }
            },
            [](auto) {});
        check_copies(inst, state);
    }

    // A by-value use of a move-only binding that isn't a `move` hands it on or copies it
    auto check_copies(inst_id inst, bindings& state) -> void {
        const auto t{mod_.tag_of(inst)};
        if (t >= tag::cmp_eq && t <= tag::cmp_ge) { return; }
        if (t == tag::field_val || t == tag::elem_val) {
            if (!only_lent(inst_ref(inst))) { check_part_copy(inst); }
            return;
        }
        // `*p` read by value copies what `p` points at, which stays where it is
        const bool reads_through{t == tag::deref &&
                                 (mod_.data_of(inst).un.aux & flags::DEREF_PLACE) == 0};
        if (reads_through && move_only(inst_ref(inst)) && !only_lent(inst_ref(inst))) {
            return copy(inst, ref{}, inst_ref(inst));
        }
        if (t == tag::move || (uses_place_only(t) && t != tag::for_iter)) { return; }
        if (t == tag::closure) { return check_capture_copies(inst); }
        if (t == tag::for_iter) { return check_iterated_copies(inst); }
        const auto assigned{t == tag::store ? mod_.data_of(inst).bin.lhs : ref{}};
        const auto receiver{t == tag::field_call ? *a_.record(inst).ref_field() : ref{}};
        each_operand(
            inst,
            [&](ref r) {
                if (!names_value(r) || r == assigned || !move_only(r)) { return; }
                // A hidden binding a destructuring made is taken apart once, piece by piece
                if (is_hidden(a_.record(*as_inst(r)).str_field())) { return; }
                if (r == receiver && !takes_by_value(inst)) { return; }
                if (a_.borrowed_args_.contains(analyzer::borrowed_key(inst, r))) { return; }
                if (leaves_with(inst, r) || returned_.contains(inst)) {
                    // A value handed on twice, as in `return .{ x, x }`, is copied the second time
                    const auto binding{*tracked(r)};
                    if (state[binding].moved && state[binding].cause == inst) {
                        return copy(inst, r, r);
                    }
                    state[binding] = {.is = status::UNDEFINED, .cause = inst, .moved = true};
                    return;
                }
                copy(inst, r, r);
            },
            [](auto) {});
    }

    // A field or an element read by value out of a binding, which copies it where it stays
    auto check_part_copy(inst_id inst) -> void {
        if (!move_only(inst_ref(inst))) { return; }
        const auto object_of{[&](inst_id part) {
            return mod_.tag_of(part) == tag::elem_val ? mod_.data_of(part).bin.lhs
                                                      : *a_.record(part).ref_field();
        }};

        // The innermost read of a chain is the one reported
        auto from{object_of(inst)};
        if (const auto inner{as_inst(from)}; inner && reported_.contains(*inner)) { return; }
        while (const auto part{as_inst(from)}) {
            const auto t{mod_.tag_of(*part)};
            if (t != tag::field_val && t != tag::elem_val && t != tag::field_ptr) { break; }
            from = object_of(*part);
        }
        // A hidden binding a destructuring made is taken apart once, piece by piece
        const bool written{as_inst(from) && !is_hidden(a_.record(*as_inst(from)).str_field())};
        if (written && (names_value(from) || tracks_alloc(from))) {
            pending_part_.emplace(inst, from);
        }
    }

    // Leaving with a part of a binding hands the whole binding on, and any other use copies it
    auto settle_part(stdx::option<inst_id> next, bindings& state) -> void {
        if (!pending_part_) { return; }
        const auto [part, root]{*std::exchange(pending_part_, stdx::none)};
        const auto binding{tracked(root)};
        const bool leaves{returned_.contains(part) || (next && leaves_with(*next, inst_ref(part)))};
        if (binding && leaves) {
            state[*binding] = {.is = status::UNDEFINED, .cause = part, .moved = true};
            return;
        }
        copy(part, ref{}, inst_ref(part));
    }

    // A `for` that takes its items by value copies each one out of the binding it walks
    auto check_iterated_copies(inst_id inst) -> void {
        using enum ast::type_modifier::modifier;
        auto rec{a_.record(inst)};
        rec.skip_str().skip_u32();
        const auto iterables{rec.refs_field()};
        for (const auto bound : rec.body_field()) {
            if (mod_.tag_of(bound) != tag::bind) { break; }
            auto how{a_.record(bound)};
            how.skip_str();
            const auto slot{how.u32_field()};
            const auto by{static_cast<ast::type_modifier::modifier>(how.u32_field())};
            const bool borrows{by == REF || by == MUT_REF || by == PTR || by == MUT_PTR};
            if (borrows || slot >= iterables.size()) { continue; }
            const auto walked{iterables[slot]};
            if (names_value(walked) && move_only(walked)) { copy(inst, walked, walked); }
        }
    }

    // A closure copies what it captures by value, and only borrows the rest
    auto check_capture_copies(inst_id inst) -> void {
        auto rec{a_.record(inst)};
        rec.skip_ref();
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto captured{*rec.ref_field()};
            const auto how{rec.u32_field()};
            rec.skip_str();
            const bool borrows{(how & (flags::CAPTURE_BY_REF | flags::CAPTURE_SHARED)) != 0};
            if (!borrows && names_value(captured) && move_only(captured)) {
                copy(inst, captured, captured, capture_fixes(inst, captured));
            }
        }
    }

    // The two ways out of copying `captured` into a closure: give it away, or lend it
    [[nodiscard]] auto capture_fixes(inst_id closure, ref captured) const
        -> std::vector<diagnostic_fix> {
        const auto  func{as_inst(*a_.record(closure).ref_field())};
        const auto  node{func ? mod_.src_of(*func).as_opt<ast::node_id>() : stdx::none};
        const auto& tree{a_.u_.source->ast};
        const auto  fn{node ? tree.get_as_opt<ast::function_expr>(*node) : stdx::none};
        if (!fn || !fn->body) { return {}; }

        const auto name{a_.record(*as_inst(captured)).str_field()};
        const auto listed{std::ranges::find_if(fn->captures, [&](const auto& entry) {
            return tree.get_as<ast::identifier_expr>(entry.name).name == name;
        })};
        const auto edit{[&](const std::string& entry) {
            return listed != fn->captures.end() ? sema::copy_capture_edit(tree, *listed, entry)
                                                : sema::add_capture_edit(tree, *fn, entry);
        }};
        return {
            {.title = fmt::format("Move '{0}' into the closure with 'move {0}'", name),
             .edits = {edit(fmt::format("move {}", name))}},
            {.title = fmt::format("Borrow '{0}' with '&{0}'", name),
             .edits = {edit(fmt::format("&{}", name))}},
        };
    }

    [[nodiscard]] static auto is_hidden(std::string_view name) -> bool {
        return name.empty() || name.starts_with("__ghoti");
    }

    [[nodiscard]] auto takes_by_value(inst_id call) const -> bool {
        const auto how{a_.receiver_uses_.find(call)};
        return how != a_.receiver_uses_.end() && how->second == ast::type_modifier::modifier::VALUE;
    }

    // Reports a copy of the move-only value `value`, read from `from`, at `at`
    auto copy(inst_id at, ref from, ref value, std::vector<diagnostic_fix> fixes = {}) -> void {
        // The prelude is what hands values on for the rest, as `std.mem.replace` does
        if (a_.comp_.is_prelude_source(a_.u_) || !reported_.insert(at).second) { return; }
        auto&       ctx{a_.comp_.ctx()};
        const auto& type{*type_held(value)};
        const auto  shown{ctx.type_display_name(type)};
        const auto  path{sema::move_only_path(marked_, type)};
        const auto  root{sema::move_only_root(marked_, type)};
        const auto  why{path.empty() || !root ? std::string{}
                                              : fmt::format(", since it holds a '{}' in `{}`",
                                                            ctx.type_display_name(*root),
                                                            path)};

        const auto source_inst{as_inst(from)};
        const bool whole{source_inst && (names_value(from) || tracks_alloc(from))};
        const auto message{
            whole ? fmt::format("'{0}' is copied here, but '{1}' is move-only{2}; hand it over "
                                "with `move {0}`, or pass a reference to it",
                                a_.record(*source_inst).str_field(),
                                shown,
                                why)
                  : fmt::format("This copies a '{}' out of where it is, but it is move-only{}; "
                                "take it with `std.mem.replace`, or use it through a reference",
                                shown,
                                why)};

        // A copy inside a generic is the mistake of whoever made the instance with this type
        const auto made{a_.fn_ ? a_.fn_->made_at : stdx::none};
        if (made && made->u.get() != &a_.u_) {
            DISCARD(a_.comp_.report(
                *made->u,
                made->src,
                sema::error::MOVE_ONLY_COPY,
                message,
                a_.comp_.located_note(a_.u_, mod_.src_of(at), "the copy is made here")));
            return;
        }
        DISCARD(a_.comp_.report(a_.u_,
                                mod_.src_of(at),
                                sema::error::MOVE_ONLY_COPY,
                                message,
                                stdx::none,
                                std::move(fixes)));
    }

    [[nodiscard]] auto name_of(usize binding) const -> std::string_view {
        return a_.record(order_[binding]).str_field();
    }

    auto use_after_move(usize binding, inst_id at, bindings& state) -> void {
        const auto held{state[binding]};
        state[binding] = {};
        const auto name{name_of(binding)};
        const auto move_src{mod_.src_of(*held.cause)};

        // A `return` that hands the binding on succeeded where its `errdefer`s would have run
        const auto deferred{mod_.defer_holding(at)};
        const bool on_failure{deferred &&
                              deferred->get_kind() == ast::node_kind::ERRDEFER_STATEMENT};
        if (on_failure && returned_.contains(*held.cause)) { return; }

        // A pending `defer` runs after the move, against a binding that holds nothing
        if (deferred) {
            if (!reported_.insert(*held.cause).second) { return; }
            const auto note{fmt::format("this still uses '{}' when it runs", name)};
            DISCARD(a_.comp_.report(
                a_.u_,
                move_src,
                sema::error::MOVE_UNDER_DEFER,
                fmt::format("'{0}' is moved while a `defer` that uses it is pending; move '{0}' "
                            "before the `defer`, or drop the `defer`",
                            name),
                a_.comp_.located_note(a_.u_, source{*deferred}, note)));
            return;
        }

        if (!reported_.insert(at).second) { return; }
        const auto message{held.is == status::UNDEFINED
                               ? fmt::format("'{}' is used here after it was moved", name)
                               : fmt::format("'{}' is used here, but some paths to this use "
                                             "moved it",
                                             name)};
        DISCARD(a_.comp_.report(
            a_.u_,
            mod_.src_of(at),
            sema::error::READ_OF_UNDEFINED,
            message,
            a_.comp_.located_note(a_.u_, move_src, fmt::format("'{}' is moved here", name))));
    }

    // A field of a tracked binding, reached through a chain of field places
    struct field_place {
        usize      binding;
        field_path path;
    };

    [[nodiscard]] auto field_place_of(ref r) const -> stdx::option<field_place> {
        field_path path;
        auto       at{r};
        for (auto inst{as_inst(at)}; inst && mod_.tag_of(*inst) == tag::field_ptr;
             inst = as_inst(at)) {
            auto rec{a_.record(*inst)};
            at = *rec.ref_field();
            path.emplace_back(rec.str_field());
        }
        const auto binding{tracked(at)};
        if (path.empty() || !binding) { return stdx::none; }
        std::ranges::reverse(path);
        return field_place{.binding = *binding, .path = std::move(path)};
    }

    // Each leaf field of a struct binding, none for one that isn't a struct or has too many
    [[nodiscard]] auto leaves_of(usize binding) -> const std::vector<leaf_field>& {
        const auto [found, fresh]{leaves_.try_emplace(binding)};
        if (!fresh) { return found->second; }
        const auto type{type_held(inst_ref(order_[binding]))};
        field_path at;
        if (!type || !type->get_data().is<sema::types::struct_t>() ||
            !collect_leaves(*type, at, found->second)) {
            found->second.clear();
        }
        return found->second;
    }

    [[nodiscard]] static auto
    collect_leaves(const sema::type& type, field_path& at, std::vector<leaf_field>& out) -> bool {
        const auto st{type.get_data().as_opt<sema::types::struct_t>()};
        if (!st || st->fields.empty() || st->field_names.size() != st->fields.size()) {
            out.emplace_back<leaf_field>({at, type.get_data().is<sema::types::array>()});
            return out.size() <= MAX_LEAVES;
        }
        for (usize i{0}; i < st->fields.size(); ++i) {
            if (!st->fields[i]) { return false; }
            at.emplace_back(st->field_names[i]);
            if (!collect_leaves(*st->fields[i], at, out)) { return false; }
            at.pop_back();
        }
        return true;
    }

    // The leaves at or under `path`, and with `partly` also the leaf `path` is a part of
    [[nodiscard]] auto leaves_at(usize binding, const field_path& path, bool partly) -> u64 {
        const auto& leaves{leaves_of(binding)};
        u64         mask{0};
        for (usize i{0}; i < leaves.size(); ++i) {
            const auto& leaf{leaves[i].path};
            // A read past an array field reaches its static `len` or `ptr`, not its value
            if (partly && leaves[i].array && path.size() > leaf.size()) { continue; }
            const auto shared{std::min(leaf.size(), path.size())};
            const bool along{std::ranges::equal(leaf | std::views::take(shared),
                                                path | std::views::take(shared))};
            if (along && (partly || path.size() <= leaf.size())) { mask |= u64{1} << i; }
        }
        return mask;
    }

    [[nodiscard]] auto all_leaves(usize binding) -> u64 {
        const auto count{leaves_of(binding).size()};
        return count >= MAX_LEAVES ? ~u64{0} : (u64{1} << count) - 1;
    }

    // A write to a field defines it, and the binding once every field is
    auto write_field(const field_place& place, bindings& state) -> void {
        auto& held{state[place.binding]};
        if (held.is == status::DEFINED || held.moved || leaves_of(place.binding).empty()) {
            return;
        }
        held.written |= leaves_at(place.binding, place.path, false);
        if ((held.written & all_leaves(place.binding)) == all_leaves(place.binding)) { held = {}; }
    }

    [[nodiscard]] static auto spelled(const field_path& path) -> std::string {
        std::string out;
        for (const auto part : path) { out += fmt::format(".{}", part); }
        return out;
    }

    // The fields of a binding that some path here leaves unwritten, as `.a`, `.b.c`
    [[nodiscard]] auto missing_fields(usize binding, u64 written) -> std::string {
        constexpr usize          SHOWN{3};
        const auto&              leaves{leaves_of(binding)};
        std::vector<std::string> names;
        for (usize i{0}; i < leaves.size(); ++i) {
            if ((written & (u64{1} << i)) == 0) {
                names.emplace_back(fmt::format("`{}`", spelled(leaves[i].path)));
            }
        }
        const auto more{names.size() > SHOWN ? names.size() - SHOWN : 0};
        names.resize(std::min(names.size(), SHOWN));
        auto out{fmt::format("{}", fmt::join(names, ", "))};
        if (more != 0) { out += fmt::format(" and {} more", more); }
        return out;
    }

    // A by-value read of a field needs that field written on every path to it
    auto read_field(const field_place& place, inst_id at, bindings& state) -> void {
        const auto held{state[place.binding]};
        if (held.is == status::DEFINED || held.moved) { return; }
        // Only a struct's own fields are tracked, not an array's `len` or a method
        const auto needed{leaves_at(place.binding, place.path, true)};
        if (needed == 0 || (needed & ~held.written) == 0) { return; }
        if (!reported_.insert(at).second) { return; }

        const auto name{fmt::format("{}{}", name_of(place.binding), spelled(place.path))};
        const auto message{held.is == status::UNDEFINED
                               ? fmt::format("'{}' is read here, but it holds no value yet", name)
                               : fmt::format("'{}' is read here, but some paths to this read "
                                             "leave it without a value",
                                             name)};
        DISCARD(a_.comp_.report(a_.u_,
                                mod_.src_of(at),
                                sema::error::READ_OF_UNDEFINED,
                                message,
                                undefined_note(place.binding, held)));
    }

    [[nodiscard]] auto undefined_note(usize binding, const binding_state& held) const
        -> diagnostic_note {
        const auto name{name_of(binding)};
        const bool at_declaration{
            mod_.tag_of(*held.cause) == tag::let_value ||
            same_node(mod_.src_of(*held.cause), mod_.src_of(order_[binding]))};
        const auto note{fmt::format(
            "'{}' is {} `undefined` here", name, at_declaration ? "declared" : "set to")};
        return a_.comp_.located_note(a_.u_, mod_.src_of(*held.cause), note);
    }

    auto read(usize binding, inst_id at, bindings& state) -> void {
        const auto held{state[binding]};
        if (held.is == status::DEFINED) { return; }
        if (held.moved) { return use_after_move(binding, at, state); }
        state[binding] = {};
        if (!reported_.insert(at).second) { return; }

        DISCARD(a_.comp_.report(a_.u_,
                                mod_.src_of(at),
                                sema::error::READ_OF_UNDEFINED,
                                whole_read_message(binding, held),
                                undefined_note(binding, held)));
    }

    // Names the fields still missing when some of a binding's fields were written
    [[nodiscard]] auto whole_read_message(usize binding, const binding_state& held) -> std::string {
        const auto name{name_of(binding)};
        const bool every_path{held.is == status::UNDEFINED};
        if (held.written == 0) {
            return every_path ? fmt::format("'{}' is read here, but it holds no value yet", name)
                              : fmt::format("'{}' is read here, but some paths to this read "
                                            "leave it without a value",
                                            name);
        }
        return fmt::format("'{}' is read here, but not every path to it writes {}",
                           name,
                           missing_fields(binding, held.written));
    }

    // A mutable borrow may write the whole binding, which nothing here can see
    static auto fill(usize binding, bindings& state) -> void { state[binding] = {}; }

    [[nodiscard]] auto capture(inst_id inst, bindings state) const -> flow_state {
        auto rec{a_.record(inst)};
        rec.skip_ref();
        for (u32 i{0}, count{rec.count()}; i < count; ++i) {
            const auto binding{tracked(*rec.ref_field())};
            const auto how{rec.u32_field()};
            rec.skip_str();
            const bool writable{(how & flags::CAPTURE_BY_REF) != 0 &&
                                (how & flags::CAPTURE_SHARED) == 0};
            if (binding && writable) { fill(*binding, state); }
        }
        return state;
    }

    [[nodiscard]] auto call_method(inst_id inst, bindings state) -> flow_state {
        using enum ast::type_modifier::modifier;
        auto       rec{a_.record(inst)};
        const auto receiver{*rec.ref_field()};
        const auto binding{tracked(receiver)};
        const auto how{a_.receiver_uses_.find(inst)};
        if (how == a_.receiver_uses_.end()) { return state; }
        if (!binding) { return call_field_method(inst, receiver, how->second, std::move(state)); }
        // A call inside a returned value has already handed its receiver on
        if (state[*binding].cause == inst) { return state; }
        switch (how->second) {
        case VALUE:    read(*binding, inst, state); break;
        case MUT_REF:
        case MUT_PTR:
        case POLY_REF:
        case POLY_PTR: fill(*binding, state); break;
        default:       break;
        }
        return state;
    }

    // A method called on a field reads that field, or writes it through `&mut self`
    [[nodiscard]] auto
    call_field_method(inst_id inst, ref receiver, ast::type_modifier::modifier how, bindings state)
        -> flow_state {
        using enum ast::type_modifier::modifier;
        const auto place{field_place_of(receiver)};
        if (!place) { return state; }
        switch (how) {
        case VALUE:    read_field(*place, inst, state); break;
        case MUT_REF:
        case MUT_PTR:
        case POLY_REF:
        case POLY_PTR: write_field(*place, state); break;
        default:       break;
        }
        return state;
    }

    static auto leave(pending& jumps, inst_id target, bindings state) -> void {
        auto& arrived{jumps[target]};
        arrived = join(std::move(arrived), flow_state{std::move(state)});
    }

    [[nodiscard]] static auto take(pending& jumps, inst_id target) -> flow_state {
        const auto it{jumps.find(target)};
        if (it == jumps.end()) { return stdx::none; }
        auto arrived{std::move(it->second)};
        jumps.erase(it);
        return arrived;
    }

    // Whether a loop's condition is known to hold, so only a `break` leaves it
    [[nodiscard]] auto never_exits(gsl::span<const inst_id> cond) const -> bool {
        if (cond.empty() || mod_.tag_of(cond.back()) != tag::yield) { return false; }
        return known_condition(mod_.data_of(cond.back()).un.operand) == true;
    }

    [[nodiscard]] auto loop(inst_id inst, bindings entry) -> flow_state {
        auto rec{a_.record(inst)};
        rec.skip_str();
        const auto loop_flags{rec.u32_field()};
        const auto cond{rec.body_field()};
        const auto body{rec.body_field()};
        const auto cont{rec.body_field()};
        const auto else_body{rec.body_field()};
        const bool has_cond{(loop_flags & flags::HAS_COND) != 0};
        const bool do_while{(loop_flags & flags::DO_WHILE) != 0};

        const flow_state in{std::move(entry)};
        flow_state       head{in};
        flow_state       tested;
        // Each binding's state at the head changes at most twice before it settles
        for (usize round{0}; round < 2 * tracked_.size() + 2; ++round) {
            auto state{head};
            if (has_cond && !do_while) { tested = state = walk(cond, std::move(state)); }
            state = walk(body, std::move(state));
            state = walk(cont, join(std::move(state), take(repeats_, inst)));
            if (has_cond && do_while) { tested = state = walk(cond, std::move(state)); }

            auto next{join(in, state)};
            if (same(next, head)) { break; }
            head = std::move(next);
        }

        const bool exits{has_cond && !never_exits(cond)};
        auto       out{exits ? walk(else_body, tested) : flow_state{}};
        return join(std::move(out), take(breaks_, inst));
    }

    [[nodiscard]] auto for_loop(inst_id inst, bindings entry) -> flow_state {
        auto rec{a_.record(inst)};
        rec.skip_str().skip_u32().skip_refs();
        const auto body{rec.body_field()};
        const auto else_body{rec.body_field()};

        const flow_state in{std::move(entry)};
        flow_state       head{in};
        for (usize round{0}; round < 2 * tracked_.size() + 2; ++round) {
            auto next{join(in, join(walk(body, head), take(repeats_, inst)))};
            if (same(next, head)) { break; }
            head = std::move(next);
        }

        return join(walk(else_body, head), take(breaks_, inst));
    }

    [[nodiscard]] auto match(inst_id inst, bindings state) -> flow_state {
        auto rec{a_.record(inst)};
        rec.skip_ref().skip_u32();
        for (u32 i{0}, count{rec.count()}; i < count; ++i) { rec.skip_ref().skip_str(); }
        rec.skip_index();

        const auto arms{rec.count()};
        if (arms == 0) { return state; }
        flow_state out;
        for (u32 i{0}; i < arms; ++i) {
            rec.skip_refs().skip_body();
            auto guarded{walk(rec.body_field(), state)};
            out = join(std::move(out), walk(rec.body_field(), std::move(guarded)));
        }
        return out;
    }

  private:
    analyzer&       a_;
    const module_t& mod_;
    // The types declared `@[move_only]`, none of which means no copy needs checking
    const sema::move_only_set& marked_;
    bool                       evaluated_;
    // Each tracked `let mut` or `let`, and its index in a path's bindings
    ankerl::unordered_dense::map<inst_id, usize> tracked_;
    std::vector<inst_id>                         order_;
    pending                                      breaks_;
    pending                                      repeats_;
    ankerl::unordered_dense::set<inst_id>        reported_;
    // The instructions that build a value some `return` hands on
    ankerl::unordered_dense::set<inst_id> returned_;
    // Whether each type met so far can be copied, and whether any of them can't
    ankerl::unordered_dense::map<const sema::type*, bool> copyable_;
    bool                                                  copies_matter_{false};
    // What follows the instruction being stepped in its body
    gsl::span<const inst_id> rest_;
    // Each struct binding's leaf fields, whose bits a binding's `written` mask holds
    ankerl::unordered_dense::map<usize, std::vector<leaf_field>> leaves_;
    // A by-value read of a move-only part and the binding it reads, until its use is seen
    stdx::option<std::pair<inst_id, ref>>        pending_part_;
    u32                                          comptime_depth_;
};

auto analyzer::check_definedness(gsl::span<const inst_id> body, bool evaluated) -> void {
    definedness{*this, evaluated}.run(body);
}

auto analyzer::explain_failed_eval(gsl::span<const inst_id> body, stop why) -> stop {
    if (why != stop::RUNTIME) { return why; }
    const auto reported{comp_.report_count()};
    check_definedness(body, true);
    return comp_.report_count() == reported ? why : stop::POISON;
}

} // namespace ghoti::sema::analysis
