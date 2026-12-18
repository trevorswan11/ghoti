#include "compiler/gir/split.hh"

#include <algorithm>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/gir/builder.hh"
#include "compiler/gir/function.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/gir/segment.hh"
#include "compiler/sema/context.hh"
#include "compiler/sema/type.hh"

namespace ghoti::gir {

namespace {

using local_set = ankerl::unordered_dense::set<local_id>;

// The frame address and the cancelling flag, which every call passes afresh before the rest
constexpr usize CALL_PARAMS{2};

[[nodiscard]] auto defines(const instruction& inst) -> stdx::option<local_id> {
    // A store's result names what it writes, which it reads rather than defines
    if (inst.kind == instruction_kind::STORE) { return stdx::none; }
    return inst.result;
}

// Each local `inst` reads, a store's destination among them
template <typename Visit> auto for_each_read(const instruction& inst, Visit&& visit) -> void {
    for (const auto& operand : inst.operands) {
        if (operand.is_local()) { visit(operand.local()); }
    }
    if (inst.asm_info) {
        for (const auto& output : inst.asm_info->output_addrs) {
            if (output.is_local()) { visit(output.local()); }
        }
    }
    if (inst.kind == instruction_kind::STORE && inst.result) { visit(*inst.result); }
}

[[nodiscard]] auto successors(const segment& seg) -> std::vector<usize> {
    std::vector<usize> next;
    const auto         term{seg.get_terminator_opt()};
    if (!term) { return next; }
    for (const auto id : {term->target_segment, term->true_segment, term->false_segment}) {
        if (id) { next.emplace_back(std::to_underlying(*id)); }
    }
    return next;
}

// Whether `inst` makes a pointer whose instruction type is only what it points at
[[nodiscard]] auto makes_address(const instruction& inst) -> bool {
    switch (inst.kind) {
    case instruction_kind::GET_ELEMENT_PTR:
    case instruction_kind::UNION_PAYLOAD_PTR:
    case instruction_kind::GLOBAL_ADDR:
    case instruction_kind::ADDRESS_OF:
    case instruction_kind::DEREF:             return true;
    default:                                  return false;
    }
}

// Which of a body's slots and temporaries its frame keeps across the suspends
class frame_plan {
  public:
    explicit frame_plan(const function& body) : body_{body} {
        trace_addresses();
        find_escapes();
        compute_liveness();
        choose();
    }

    // Each in the order the body defines it
    [[nodiscard]] auto get_slots() const noexcept -> gsl::span<const local_id> { return slots_; }
    [[nodiscard]] auto get_temporaries() const noexcept -> gsl::span<const local_id> {
        return temporaries_;
    }
    [[nodiscard]] auto get_definition(local_id id) const -> const instruction& {
        return *definitions_.at(id);
    }

  private:
    using definition_map_t =
        ankerl::unordered_dense::map<local_id, gsl::not_null<const instruction*>>;
    using derived_map_t = ankerl::unordered_dense::map<local_id, local_id>;

  private:
    // The slot an address is in, for a slot and an address computed from one
    [[nodiscard]] auto slot_of(local_id id) const -> stdx::option<local_id> {
        if (id.is_alloca()) { return id; }
        if (const auto found{derived_.find(id)}; found != derived_.end()) { return found->second; }
        return stdx::none;
    }

    auto for_each_instruction(auto&& visit) const -> void {
        for (const auto seg : body_.get_segments()) {
            for (const auto inst : seg->get_instructions()) { visit(*inst); }
        }
    }

    // Element pointers and casts of a slot's address point into the slot too
    auto trace_addresses() -> void {
        for_each_instruction([&](const instruction& inst) {
            if (const auto def{defines(inst)}) { definitions_.try_emplace(*def, &inst); }
        });
        for (bool changed{true}; changed;) {
            changed = false;
            for_each_instruction([&](const instruction& inst) {
                const bool derives{inst.kind == instruction_kind::GET_ELEMENT_PTR ||
                                   inst.kind == instruction_kind::PTR_CAST};
                if (!derives || !inst.result || inst.operands.empty() ||
                    !inst.operands[0].is_local() || derived_.contains(*inst.result)) {
                    return;
                }
                if (const auto slot{slot_of(inst.operands[0].local())}) {
                    derived_.emplace(*inst.result, *slot);
                    changed = true;
                }
            });
        }
    }

    // The frame keeps a slot whose address goes anywhere but a load, store or address into it
    auto find_escapes() -> void {
        for_each_instruction([&](const instruction& inst) {
            for (usize i{0}; i < inst.operands.size(); ++i) {
                const auto& operand{inst.operands[i]};
                const auto  slot{operand.is_local() ? slot_of(operand.local()) : stdx::none};
                if (!slot || is_direct_use(inst, i)) { continue; }
                escaped_.insert(*slot);
            }
            if (inst.asm_info) {
                for (const auto& output : inst.asm_info->output_addrs) {
                    if (const auto slot{output.is_local() ? slot_of(output.local()) : stdx::none}) {
                        escaped_.insert(*slot);
                    }
                }
            }
        });
    }

    [[nodiscard]] static auto is_direct_use(const instruction& inst, usize operand) -> bool {
        switch (inst.kind) {
        case instruction_kind::LOAD:            return operand == 0;
        case instruction_kind::STORE:           return !inst.result && operand == 0;
        case instruction_kind::GET_ELEMENT_PTR:
        case instruction_kind::PTR_CAST:        return operand == 0;
        default:                                return false;
        }
    }

    // A read of an address in a slot reads the slot as well
    auto for_each_live_read(const instruction& inst, auto&& visit) const -> void {
        for_each_read(inst, [&](local_id id) {
            if (id.is_param()) { return; }
            visit(id);
            if (const auto slot{slot_of(id)}; slot && *slot != id) { visit(*slot); }
        });
    }

    auto compute_liveness() -> void {
        const auto& segments{body_.get_segments()};
        live_in_.resize(segments.size());
        std::vector<local_set> reads(segments.size());
        std::vector<local_set> writes(segments.size());
        for (usize s{0}; s < segments.size(); ++s) {
            for (const auto inst : segments[s]->get_instructions()) {
                for_each_live_read(*inst, [&](local_id id) {
                    if (!writes[s].contains(id)) { reads[s].insert(id); }
                });
                if (const auto def{defines(*inst)}) { writes[s].insert(*def); }
            }
        }

        for (bool changed{true}; changed;) {
            changed = false;
            for (usize s{segments.size()}; s-- > 0;) {
                local_set live{reads[s]};
                for (const auto next : successors(*segments[s])) {
                    for (const auto id : live_in_[next]) {
                        if (!writes[s].contains(id)) { live.insert(id); }
                    }
                }
                if (live.size() != live_in_[s].size()) {
                    live_in_[s] = std::move(live);
                    changed     = true;
                }
            }
        }
    }

    // A local live where a suspend resumes or is cancelled outlives the call that suspended
    auto choose() -> void {
        local_set kept_slots{escaped_};
        local_set kept_temporaries;
        for (const auto seg : body_.get_segments()) {
            const auto term{seg->get_terminator_opt()};
            if (!term || term->kind != instruction_kind::SUSPEND) { continue; }
            for (const auto target : {term->true_segment, term->false_segment}) {
                for (const auto id : live_in_[std::to_underlying(*target)]) {
                    if (id.is_alloca()) {
                        kept_slots.insert(id);
                        continue;
                    }
                    kept_temporaries.insert(id);
                    if (const auto slot{slot_of(id)}) { kept_slots.insert(*slot); }
                }
            }
        }

        for_each_instruction([&](const instruction& inst) {
            const auto def{defines(inst)};
            if (!def) { return; }
            if (kept_slots.contains(*def)) { slots_.emplace_back(*def); }
            if (kept_temporaries.contains(*def)) { temporaries_.emplace_back(*def); }
        });
    }

  private:
    const function&        body_;
    definition_map_t       definitions_;
    derived_map_t          derived_;
    local_set              escaped_;
    std::vector<local_set> live_in_;
    std::vector<local_id>  slots_;
    std::vector<local_id>  temporaries_;
};

using suspend_point = std::pair<gsl::not_null<const instruction*>, u32>;

// Writes the split body into `out`, one segment after the dispatch for each of the body's
class splitter {
  public:
    splitter(const function& body, function& out, sema::context& ctx, finished_value finished)
        : body_{body}, out_{out}, ctx_{ctx}, finished_{std::move(finished)}, plan_{body},
          state_type_{ctx.get_int(32, false)},
          address_type_{ctx.get_pointer(sema::types::mut::MUTABLE, ctx.get_int(8, false))},
          usize_type_{ctx.get_builtin_resolved_type(sema::type_kind::USIZE)},
          bool_type_{ctx.get_builtin_resolved_type(sema::type_kind::BOOL)} {}

    auto run() -> split_frame {
        ASSERT(out_.get_params().size() >= CALL_PARAMS &&
                   body_.get_params().size() >= out_.get_params().size(),
               "a split body takes what each call passes first: the frame's address and the flag");
        ASSERT(out_.get_segments().empty(), "a split writes into a function with no body yet");
        out_.reserve_locals(body_.local_count());
        for (const auto& block : body_.get_blocks()) { DISCARD(out_.add_block(block)); }

        auto&      layout{lay_out()};
        auto&      entry{out_.add_segment()};
        const auto first_body{out_.get_segments().size()};
        for (usize i{0}; i < body_.get_segments().size(); ++i) { DISCARD(out_.add_segment()); }
        builder_.set_insert_point(out_, entry);
        address_fields(layout);
        number_suspends();
        dispatch(first_body);
        for (usize s{0}; s < body_.get_segments().size(); ++s) {
            copy_segment(*body_.get_segments()[s], *out_.get_segment(to_out(segment_id{s})));
        }
        name_variables();

        return split_frame{
            .layout = layout, .param_fields = param_fields_, .resume_points = resume_points_};
    }

  private:
    [[nodiscard]] auto constant(u64 number, sema::type& type) -> value {
        return value::constant(ctx_.pool.intern(), number, type);
    }

    // Where a body segment lands in `out`, after the entry
    [[nodiscard]] static auto to_out(segment_id body_segment) -> segment_id {
        return segment_id{std::to_underlying(body_segment) + 1};
    }

    // What a kept temporary is stored as: an address is any pointer
    [[nodiscard]] auto stored_type(const instruction& def) -> sema::type& {
        if (makes_address(def) || !def.type) { return address_type_; }
        return *def.type;
    }

    auto add_field(sema::type& type) -> u32 {
        fields_.emplace_back(&type);
        return static_cast<u32>(fields_.size() - 1);
    }

    // The state, each parameter, each slot, then each temporary
    auto lay_out() -> sema::type& {
        DISCARD(add_field(state_type_));
        const auto& params{body_.get_params()};
        for (usize i{out_.get_params().size()}; i < params.size(); ++i) {
            param_fields_.emplace_back(add_field(params[i]->type));
            field_of_.emplace(params[i]->id, param_fields_.back());
        }
        for (const auto slot : plan_.get_slots()) {
            const auto& def{plan_.get_definition(slot)};
            ASSERT(!def.alignment, "an `@[align(n)]` slot is never kept across a suspend");
            field_of_.emplace(slot, add_field(*def.type));
        }
        for (const auto temporary : plan_.get_temporaries()) {
            field_of_.emplace(temporary, add_field(stored_type(plan_.get_definition(temporary))));
        }
        return ctx_.get_tuple(fields_, true);
    }

    // Each field's address, computed where every segment can read it
    auto address_fields(sema::type& layout) -> void {
        const auto& frame_param{*out_.get_params().front()};
        auto&       frame_pointer{ctx_.get_pointer(sema::types::mut::MUTABLE, layout)};
        const auto  frame{builder_.emit_cast(
            instruction_kind::PTR_CAST, value{frame_param.id, frame_param.type}, frame_pointer)};
        for (usize i{0}; i < fields_.size(); ++i) {
            field_addresses_.emplace_back(builder_.emit_get_element_ptr(
                value{frame, layout}, {constant(i, usize_type_)}, *fields_[i]));
        }
    }

    auto number_suspends() -> void {
        for (const auto seg : body_.get_segments()) {
            const auto term{seg->get_terminator_opt()};
            if (term && term->kind == instruction_kind::SUSPEND) {
                suspends_.emplace_back(term.get(), ++resume_points_);
            }
        }
    }

    // State 0 starts the body, and state `k` resumes or cancels at suspend `k`
    auto dispatch(usize first_body) -> void {
        const auto state{builder_.emit_load(value{field_addresses_[FRAME_STATE_FIELD], state_type_},
                                            state_type_)};
        const auto&                             cancelling{*out_.get_params()[1]};
        std::vector<std::pair<u32, segment_id>> targets{{0, segment_id{first_body}}};
        if (finished_) { finish_or_start(targets, cancelling); }
        for (const auto& [term, number] : suspends_) {
            auto& choose{out_.add_segment()};
            builder_.set_segment(choose);
            DISCARD(builder_.emit_cond_goto(value{cancelling.id, cancelling.type},
                                            to_out(*term->false_segment),
                                            to_out(*term->true_segment)));
            targets.emplace_back(number, choose.get_id());
        }
        std::ranges::sort(targets);

        builder_.set_segment(*out_.get_segment(segment_id{0}));
        for (const auto& [number, target] : targets) {
            auto&      next{out_.add_segment()};
            const auto is_this{builder_.emit_binary(instruction_kind::EQ,
                                                    value{state, state_type_},
                                                    constant(number, state_type_),
                                                    bool_type_)};
            DISCARD(builder_.emit_cond_goto(value{is_this, bool_type_}, target, next.get_id()));
            builder_.set_segment(next);
        }
        DISCARD(builder_.emit_unreachable());
    }

    // A finished frame gives `finished` again, and one cancelled before it starts finishes
    auto finish_or_start(std::vector<std::pair<u32, segment_id>>& targets,
                         const function::parameter&               cancelling) -> void {
        auto& finish{out_.add_segment()};
        builder_.set_segment(finish);
        DISCARD(builder_.emit_store(field_addresses_[FRAME_STATE_FIELD],
                                    constant(FRAME_FINISHED, state_type_)));
        DISCARD(builder_.emit_return(finished_(builder_)));

        auto& start{out_.add_segment()};
        builder_.set_segment(start);
        DISCARD(builder_.emit_cond_goto(
            value{cancelling.id, cancelling.type}, finish.get_id(), targets.front().second));
        targets.front().second = start.get_id();
        targets.emplace_back(FRAME_FINISHED, finish.get_id());
    }

    // A read of what the frame keeps loads it, and a slot is its field
    [[nodiscard]] auto read(local_id id) -> local_id {
        const auto field{field_of_.find(id)};
        if (field == field_of_.end()) { return id; }
        const auto address{field_addresses_[field->second]};
        if (id.is_alloca()) { return address; }
        auto& type{*fields_[field->second]};
        return builder_.emit_load(value{address, type}, type);
    }

    [[nodiscard]] auto read(const value& operand) -> value {
        if (!operand.is_local()) { return operand; }
        return value{read(operand.local()), operand.type};
    }

    auto copy_segment(const segment& from, segment& to) -> void {
        builder_.set_segment(to);
        for (const auto inst : from.get_instructions()) {
            builder_.set_location(inst->location);
            builder_.set_scope(inst->scope);
            if (inst->kind == instruction_kind::ALLOCA && inst->result &&
                field_of_.contains(*inst->result)) {
                continue;
            }
            if (inst->kind == instruction_kind::SUSPEND) {
                suspend(*inst);
                continue;
            }

            std::vector<value> operands;
            for (const auto& operand : inst->operands) { operands.emplace_back(read(operand)); }
            const auto destination{inst->kind == instruction_kind::STORE && inst->result
                                       ? stdx::option<local_id>{read(*inst->result)}
                                       : stdx::none};
            auto&      copied{to.append_copy(*inst, operands)};
            if (destination) { copied.result = destination; }
            for (const auto target :
                 {&copied.target_segment, &copied.true_segment, &copied.false_segment}) {
                if (*target) { *target = to_out(**target); }
            }
            keep(*inst);
        }
    }

    // A debugger finds what the frame keeps at its field, so it still shows after a resume
    auto name_variables() -> void {
        for (const auto& [id, var] : body_.get_variables()) {
            const auto field{field_of_.find(id)};
            if (field == field_of_.end()) {
                out_.name_variable(id, var);
                continue;
            }
            auto kept{var};
            kept.is_address = true;
            out_.name_variable(field_addresses_[field->second], std::move(kept));
        }
        for (auto known : body_.get_constant_variables()) {
            known.segment = to_out(known.segment);
            out_.name_constant(std::move(known));
        }
    }

    // A kept temporary is stored as soon as it's made
    auto keep(const instruction& inst) -> void {
        const auto def{defines(inst)};
        if (!def || def->is_alloca()) { return; }
        const auto field{field_of_.find(*def)};
        if (field == field_of_.end()) { return; }
        auto& type{*fields_[field->second]};
        DISCARD(builder_.emit_store(field_addresses_[field->second], value{*def, type}));
    }

    // A suspend saves its state and returns what it holds
    auto suspend(const instruction& inst) -> void {
        const auto number{
            std::ranges::find(suspends_, gsl::not_null{&inst}, &suspend_point::first)->second};
        DISCARD(builder_.emit_store(field_addresses_[FRAME_STATE_FIELD],
                                    constant(number, state_type_)));
        DISCARD(builder_.emit_return(inst.operands.empty() ? stdx::option<value>{}
                                                           : read(inst.operands[0])));
    }

  private:
    const function&                             body_;
    function&                                   out_;
    sema::context&                              ctx_;
    finished_value                              finished_;
    frame_plan                                  plan_;
    builder                                     builder_;
    sema::type&                                 state_type_;
    sema::type&                                 address_type_;
    sema::type&                                 usize_type_;
    sema::type&                                 bool_type_;
    std::vector<gsl::not_null<sema::type*>>     fields_;
    std::vector<u32>                            param_fields_;
    ankerl::unordered_dense::map<local_id, u32> field_of_;
    std::vector<local_id>                       field_addresses_;
    // Each suspend and its state, in segment order
    std::vector<suspend_point> suspends_;
    u32                        resume_points_{0};
};

} // namespace

auto split(const function& body, function& out, sema::context& ctx, const finished_value& finished)
    -> split_frame {
    PROFILE_FUNCTION();
    return splitter{body, out, ctx, finished}.run();
}

} // namespace ghoti::gir
