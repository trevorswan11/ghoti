#include "gir/verifier.hh"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/module.hh"
#include "types/callables.hh"
#include "types/conversions.hh"
#include "types/names.hh"
#include "types/type.hh"

namespace ghoti::gir {

namespace {

using types::signature_of;

[[nodiscard]] auto is_bool_like(const types::type& t) -> bool {
    if (t.get_kind() == types::type_kind::BOOL) { return true; }
    const auto vec{t.get_data().as_opt<types::vector>()};
    return vec && vec->underlying.get_kind() == types::type_kind::BOOL;
}

[[nodiscard]] auto is_comparison(instruction_kind kind) -> bool {
    switch (kind) {
    case instruction_kind::EQ:
    case instruction_kind::NE:
    case instruction_kind::LT:
    case instruction_kind::LE:
    case instruction_kind::GT:
    case instruction_kind::GE: return true;
    default:                   return false;
    }
}

[[nodiscard]] auto is_binary(instruction_kind kind) -> bool {
    switch (kind) {
    case instruction_kind::ADD:
    case instruction_kind::SUB:
    case instruction_kind::MUL:
    case instruction_kind::DIV:
    case instruction_kind::MOD:
    case instruction_kind::AND:
    case instruction_kind::OR:
    case instruction_kind::XOR:
    case instruction_kind::SHL:
    case instruction_kind::SHR: return true;
    default:                    return is_comparison(kind);
    }
}

[[nodiscard]] auto is_union_op(instruction_kind kind) -> bool {
    return kind == instruction_kind::UNION_TAG || kind == instruction_kind::SET_UNION_TAG ||
           kind == instruction_kind::UNION_PAYLOAD_PTR;
}

[[nodiscard]] auto is_unary_or_cast(instruction_kind kind) -> bool {
    switch (kind) {
    case instruction_kind::NEG:
    case instruction_kind::NOT:
    case instruction_kind::BITNOT:
    case instruction_kind::WIDEN_CAST:
    case instruction_kind::INT_CAST:
    case instruction_kind::TRUNC_CAST:
    case instruction_kind::BIT_CAST:
    case instruction_kind::PTR_CAST:
    case instruction_kind::INT_FROM_PTR:
    case instruction_kind::PTR_FROM_INT:
    case instruction_kind::ADDRESS_OF:
    case instruction_kind::DEREF:
    case instruction_kind::LOAD:         return true;
    default:                             return false;
    }
}

// Where a local is defined: its segment and the instruction's position there
struct definition {
    usize segment;
    usize index;
};

using functions_by_name =
    ankerl::unordered_dense::map<std::string_view, gsl::not_null<const function*>>;

class function_verifier {
  public:
    function_verifier(const module_t&                                       mod,
                      const function&                                       fn,
                      const functions_by_name&                              functions,
                      const ankerl::unordered_dense::set<std::string_view>& symbols,
                      std::vector<violation>&                               out)
        : mod_{mod}, fn_{fn}, functions_{functions}, symbols_{symbols}, out_{out} {}

    auto run() -> void {
        if (fn_.get_segments().empty()) { return; }
        reachable_ = fn_.reachable_segments();
        for (const auto& param : fn_.get_params()) { params_.insert(param->id.get_index()); }

        check_control_flow();
        collect_definitions();
        compute_dominators();
        for (usize s{0}; s < fn_.get_segments().size(); ++s) {
            if (!reachable(s)) { continue; }
            const auto& instructions{fn_.get_segments()[s]->get_instructions()};
            for (usize i{0}; i < instructions.size(); ++i) {
                check_instruction(s, i, *instructions[i]);
            }
        }
    }

  private:
    [[nodiscard]] auto reachable(usize s) const -> bool {
        return s < reachable_.size() && reachable_[s];
    }

    auto fail(usize s, usize i, const instruction& inst, std::string message) -> void {
        out_.emplace_back(violation{
            .function = std::string{fn_.get_name()},
            .message  = fmt::format("segment {}, instruction {} ({}): {}",
                                    s,
                                    i,
                                    instruction_kind_name(inst.kind),
                                    message),
        });
    }

    auto fail_function(std::string message) -> void {
        out_.emplace_back(
            violation{.function = std::string{fn_.get_name()}, .message = std::move(message)});
    }

    [[nodiscard]] auto segment_exists(stdx::option<segment_id> id) const -> bool {
        return id && std::to_underlying(*id) < fn_.get_segments().size();
    }

    [[nodiscard]] auto successors(usize s) const -> std::vector<usize> {
        const auto& seg{*fn_.get_segments()[s]};
        const auto  term{seg.get_terminator_opt()};
        if (!term) { return {}; }

        std::vector<usize> next;
        for (const auto id : {term->target_segment, term->true_segment, term->false_segment}) {
            if (segment_exists(id)) { next.emplace_back(std::to_underlying(*id)); }
        }
        return next;
    }

    // Every reachable segment ends in its only terminator, and every branch lands on a segment
    auto check_control_flow() -> void {
        const auto& segments{fn_.get_segments()};
        for (usize s{0}; s < segments.size(); ++s) {
            if (!reachable(s)) { continue; }
            const auto& instructions{segments[s]->get_instructions()};
            if (instructions.empty() || !instructions.back()->is_terminator()) {
                fail_function(fmt::format("segment {} has no terminator", s));
            }

            for (usize i{0}; i + 1 < instructions.size(); ++i) {
                if (instructions[i]->is_terminator()) {
                    fail(s, i, *instructions[i], "a terminator before the end of its segment");
                }
            }
            if (instructions.empty()) { continue; }

            const auto& term{*instructions.back()};
            const auto  last{instructions.size() - 1};
            switch (term.kind) {
            case instruction_kind::GOTO:
                if (!segment_exists(term.target_segment)) {
                    fail(s, last, term, "branches to a segment that doesn't exist");
                }
                break;
            case instruction_kind::COND_GOTO:
                if (!segment_exists(term.true_segment) || !segment_exists(term.false_segment)) {
                    fail(s, last, term, "branches to a segment that doesn't exist");
                }
                break;
            case instruction_kind::SUSPEND:
                fail(s, last, term, "a suspend that `split` didn't rewrite");
                break;
            default: break;
            }
        }
    }

    // Each instruction result defines its local once. A store's result names what it writes
    auto collect_definitions() -> void {
        const auto& segments{fn_.get_segments()};
        for (usize s{0}; s < segments.size(); ++s) {
            if (!reachable(s)) { continue; }
            const auto& instructions{segments[s]->get_instructions()};
            for (usize i{0}; i < instructions.size(); ++i) {
                const auto& inst{*instructions[i]};
                if (!inst.result || inst.kind == instruction_kind::STORE) { continue; }
                if (!defs_.emplace(*inst.result, definition{.segment = s, .index = i}).second) {
                    fail(s, i, inst, fmt::format("redefines local %{}", inst.result->get_index()));
                }
            }
        }
    }

    // The immediate dominators of the reachable segments (Cooper, Harvey and Kennedy)
    auto compute_dominators() -> void {
        const auto                           count{fn_.get_segments().size()};
        std::vector<usize>                   order;
        std::vector<bool>                    seen(count, false);
        std::vector<std::pair<usize, usize>> stack{{0, 0}};
        seen[0] = true;
        while (!stack.empty()) {
            auto& [s, next]{stack.back()};
            const auto succ{successors(s)};
            if (next < succ.size()) {
                const auto to{succ[next++]};
                if (!seen[to]) {
                    seen[to] = true;
                    stack.emplace_back(to, 0);
                }
                continue;
            }
            order.emplace_back(s);
            stack.pop_back();
        }

        // `order` is a postorder, so its reverse visits a segment's dominators first
        rpo_index_.assign(count, stdx::none);
        for (usize k{0}; k < order.size(); ++k) { rpo_index_[order[k]] = order.size() - 1 - k; }
        std::vector<std::vector<usize>> preds(count);
        for (const auto s : order) {
            for (const auto to : successors(s)) { preds[to].emplace_back(s); }
        }

        idom_.assign(count, stdx::none);
        idom_[0] = 0;
        bool changed{true};
        while (changed) {
            changed = false;
            for (auto it{order.rbegin()}; it != order.rend(); ++it) {
                const auto s{*it};
                if (s == 0) { continue; }
                stdx::opt_size dom;
                for (const auto p : preds[s]) {
                    if (!idom_[p]) { continue; }
                    dom = dom ? intersect(p, *dom) : p;
                }
                if (dom != idom_[s]) {
                    idom_[s] = dom;
                    changed  = true;
                }
            }
        }
    }

    [[nodiscard]] auto intersect(usize a, usize b) const -> usize {
        while (a != b) {
            while (*rpo_index_[a] > *rpo_index_[b]) { a = *idom_[a]; }
            while (*rpo_index_[b] > *rpo_index_[a]) { b = *idom_[b]; }
        }
        return a;
    }

    [[nodiscard]] auto dominates(usize a, usize b) const -> bool {
        if (!idom_[b]) { return false; }
        while (b != a) {
            if (b == 0) { return false; }
            b = *idom_[b];
        }
        return true;
    }

    auto check_local_use(usize s, usize i, const instruction& inst, local_id id) -> void {
        if (id.is_param()) {
            if (!params_.contains(id.get_index())) {
                fail(s,
                     i,
                     inst,
                     fmt::format("uses parameter %{}, which the function lacks", id.get_index()));
            }
            return;
        }
        if (id.is_result()) {
            if (fn_.get_result_slot() != id) {
                fail(s, i, inst, "uses a result slot the function doesn't have");
            }
            return;
        }

        const auto def{defs_.find(id)};
        if (def == defs_.end()) {
            fail(s, i, inst, fmt::format("uses local %{}, which nothing defines", id.get_index()));
            return;
        }

        const auto& at{def->second};
        const bool  before{at.segment == s ? at.index < i : dominates(at.segment, s)};
        if (!before) {
            fail(s,
                 i,
                 inst,
                 fmt::format("uses local %{} where its definition doesn't dominate it",
                             id.get_index()));
        }
    }

    auto check_operands(usize s, usize i, const instruction& inst) -> void {
        const auto pool_size{mod_.constants().size()};
        const auto check{[&](const value& v) {
            if (v.is_local()) {
                check_local_use(s, i, inst, v.local());
            } else if (std::to_underlying(v.constant_index()) >= pool_size) {
                fail(s, i, inst, "a constant operand outside the intern pool");
            }
        }};
        for (const auto& v : inst.operands) { check(v); }
        if (inst.asm_info) {
            for (const auto& v : inst.asm_info->output_addrs) { check(v); }
        }
        if (inst.kind == instruction_kind::STORE && inst.result) {
            check_local_use(s, i, inst, *inst.result);
        }
        if (inst.destination) { check(*inst.destination); }
    }

    auto check_arity(usize s, usize i, const instruction& inst) -> void {
        const auto n{inst.operands.size()};
        const auto expect{[&](bool ok, std::string_view what) {
            if (!ok) { fail(s, i, inst, fmt::format("has {} operands, expected {}", n, what)); }
        }};
        if (is_binary(inst.kind)) {
            expect(n == 2, "2");
        } else if (is_unary_or_cast(inst.kind)) {
            expect(n == 1, "1");
        } else {
            switch (inst.kind) {
            case instruction_kind::ALLOCA:
            case instruction_kind::GLOBAL_ADDR:
            case instruction_kind::GOTO:
            case instruction_kind::UNREACHABLE: expect(n == 0, "none"); break;
            case instruction_kind::STORE:
                expect(std::cmp_equal(n, (inst.result ? 1 : 2)), "a value and a destination");
                break;
            case instruction_kind::GET_ELEMENT_PTR:   expect(n >= 2, "a base and an index"); break;
            case instruction_kind::UNION_TAG:
            case instruction_kind::SET_UNION_TAG:
            case instruction_kind::UNION_PAYLOAD_PTR: expect(n == 1, "a union's address"); break;
            case instruction_kind::COND_GOTO:         expect(n == 1, "1"); break;
            case instruction_kind::RET:
            case instruction_kind::SUSPEND:           expect(n <= 1, "at most 1"); break;
            default:                                  break;
            }
        }

        // Every instruction that defines a local says what type it holds
        if (inst.result && inst.kind != instruction_kind::STORE && !inst.type) {
            fail(s, i, inst, "defines a local without a type");
        }
    }

    auto check_types(usize s, usize i, const instruction& inst) -> void {
        if (inst.kind == instruction_kind::COND_GOTO && !inst.operands.empty()) {
            const auto& cond{inst.operands.front()};
            if (cond.type && cond.type->get_kind() != types::type_kind::BOOL) {
                fail(s,
                     i,
                     inst,
                     fmt::format("branches on a '{}', not a 'bool'",
                                 types::type_kind_display_name(*cond.type)));
            }
        }

        if (is_comparison(inst.kind) && inst.type && !is_bool_like(*inst.type)) {
            fail(s,
                 i,
                 inst,
                 fmt::format("compares into a '{}', not a 'bool'",
                             types::type_kind_display_name(*inst.type)));
        }

        if (is_union_op(inst.kind)) { check_union_op(s, i, inst); }
        if (inst.kind == instruction_kind::RET) { check_return(s, i, inst); }
        if (inst.kind == instruction_kind::CALL) { check_call(s, i, inst); }
        if ((inst.kind == instruction_kind::CALL || inst.kind == instruction_kind::GLOBAL_ADDR ||
             inst.kind == instruction_kind::MAKE_CALLABLE) &&
            inst.callee_name && !symbols_.contains(*inst.callee_name)) {
            fail(s, i, inst, fmt::format("names '{}', which the module lacks", *inst.callee_name));
        }
    }

    auto check_union_op(usize s, usize i, const instruction& inst) -> void {
        if (inst.operands.empty()) { return; }
        const auto& at{inst.operands.front().type};
        const auto  un{at ? at->get_data().as_opt<types::union_t>() : stdx::none};
        if (!un || un->is_untagged || un->is_bit_packed()) {
            fail(s,
                 i,
                 inst,
                 fmt::format("reads '{}' as a tagged union",
                             at ? types::type_kind_display_name(*at) : "an untyped address"));
            return;
        }

        if (inst.kind == instruction_kind::UNION_TAG) {
            if (inst.type && !types::is_integer(inst.type->get_kind())) {
                fail(s,
                     i,
                     inst,
                     fmt::format("reads a tag as a '{}', not an integer",
                                 types::type_kind_display_name(*inst.type)));
            }
            return;
        }

        if (!inst.variant) {
            fail(s, i, inst, "names no variant");
        } else if (*inst.variant >= un->fields.size()) {
            fail(s,
                 i,
                 inst,
                 fmt::format(
                     "names variant {} of a union with {}", *inst.variant, un->fields.size()));
        }
    }

    auto check_return(usize s, usize i, const instruction& inst) -> void {
        const auto sig{signature_of(fn_.get_type())};
        if (!sig) { return; }
        const auto& ret{sig->return_type};
        const bool  returns_value{ret.get_kind() != types::type_kind::VOID_ &&
                                  ret.get_kind() != types::type_kind::NORETURN};
        if (fn_.get_result_slot() && !returns_value) {
            fail(s, i, inst, "has a result slot but returns no value");
        } else if (fn_.get_result_slot() && !inst.operands.empty()) {
            fail(s, i, inst, "returns a value past its result slot");
        } else if (!returns_value && !inst.operands.empty() &&
                   ret.get_kind() == types::type_kind::VOID_) {
            fail(s, i, inst, "returns a value from a 'void' function");
        } else if (returns_value && inst.operands.empty() && !fn_.get_is_test() &&
                   !fn_.get_result_slot()) {
            fail(s,
                 i,
                 inst,
                 fmt::format("returns nothing from a function returning '{}'",
                             types::type_kind_display_name(ret)));
        }
    }

    auto check_call(usize s, usize i, const instruction& inst) -> void {
        if (const auto& into{inst.destination}) {
            if (inst.result) { fail(s, i, inst, "both yields its result and writes it to a slot"); }
            if (!into->is_local()) {
                fail(s, i, inst, "writes its result to a constant");
            } else if (!inst.type || !into->type ||
                       !types::is_same_unqualified(*into->type, *inst.type)) {
                fail(s,
                     i,
                     inst,
                     fmt::format("writes a '{}' into a slot of '{}'",
                                 inst.type ? types::type_kind_display_name(*inst.type) : "nothing",
                                 into->type ? types::type_kind_display_name(*into->type)
                                            : "no type"));
            }
        }
        if (!inst.callee_name) { return; }
        const auto callee{functions_.find(*inst.callee_name)};
        if (callee == functions_.end()) { return; }
        const auto sig{signature_of(callee->second->get_type())};
        if (!sig) { return; }

        const auto args{inst.operands.size()};
        const auto params{sig->params.size()};
        if (sig->is_variadic ? args < params : args != params) {
            fail(s,
                 i,
                 inst,
                 fmt::format("passes {} arguments to '{}', which takes {}",
                             args,
                             *inst.callee_name,
                             params));
        }
    }

    auto check_instruction(usize s, usize i, const instruction& inst) -> void {
        check_arity(s, i, inst);
        check_operands(s, i, inst);
        check_types(s, i, inst);
    }

  private:
    const module_t&                                       mod_;
    const function&                                       fn_;
    const functions_by_name&                              functions_;
    const ankerl::unordered_dense::set<std::string_view>& symbols_;
    std::vector<violation>&                               out_;
    std::vector<bool>                                     reachable_;
    ankerl::unordered_dense::set<usize>                   params_;
    ankerl::unordered_dense::map<local_id, definition>    defs_;
    // Unreached segments have neither
    std::vector<stdx::opt_size> rpo_index_;
    std::vector<stdx::opt_size> idom_;
};

} // namespace

auto verify(const module_t& mod) -> std::vector<violation> {
    PROFILE_FUNCTION();
    std::vector<violation>                         found;
    ankerl::unordered_dense::set<std::string_view> symbols;
    ankerl::unordered_dense::set<std::string_view> defined;
    functions_by_name                              functions;
    for (const auto fn : mod.get_functions()) {
        functions.try_emplace(fn->get_name(), fn);
        symbols.insert(fn->get_name());
        // Modules may each declare one `extern` symbol, but only one function may define it
        if (fn->get_linkage() != linkage::EXTERN && !defined.insert(fn->get_name()).second) {
            found.emplace_back(violation{.function = std::string{fn->get_name()},
                                         .message  = "a second function with this symbol"});
        }
        for (const auto& alias : fn->get_aliases()) { symbols.insert(alias.name); }
    }
    // Codegen emits the `dyn` vtables the root module records
    for (const auto& vtable : mod.get_ast_module().dyn_vtables) { symbols.insert(vtable.symbol); }
    // Like functions, an `extern` global may name a symbol another module defines
    ankerl::unordered_dense::set<std::string_view> extern_globals;
    for (const auto g : mod.get_globals()) {
        if (g->linkage == linkage::EXTERN) {
            extern_globals.insert(g->name);
        } else if (!symbols.insert(g->name).second) {
            found.emplace_back(violation{.function = g->name,
                                         .message  = "a global sharing another item's symbol"});
        }
    }
    symbols.insert(extern_globals.begin(), extern_globals.end());

    for (const auto fn : mod.get_functions()) {
        function_verifier{mod, *fn, functions, symbols, found}.run();
    }
    return found;
}

auto format_violations(const std::vector<violation>& found) -> std::string {
    std::string text;
    for (const auto& v : found) { text += fmt::format("'{}': {}\n", v.function, v.message); }
    return text;
}

} // namespace ghoti::gir
