#include "started_frames.hh"

#include <algorithm>
#include <iterator>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "syntax/builtins.hh"
#include "types/conversions.hh"
#include "types/kinds.hh"

namespace ghoti::sema::analysis {

namespace {

// An item at an index that only running the program tells
constexpr std::string_view ANY_ITEM{"[]"};

// Declarations nested in a body, which run as bodies of their own or not at all
[[nodiscard]] constexpr auto runs_apart(tag t) noexcept -> bool {
    switch (t) {
    case tag::func:
    case tag::struct_decl:
    case tag::union_decl:
    case tag::enum_decl:
    case tag::interface_decl:
    case tag::impl_decl:
    case tag::type_of:
    case tag::probe:          return true;
    default:                  return false;
    }
}

template <typename OnInst>
auto each_run(const module_t& m, gsl::span<const inst_id> body, const OnInst& on_inst) -> void {
    for (const auto inst : body) {
        if (runs_apart(m.tag_of(inst))) { continue; }
        on_inst(inst);
        uir::each_operand(m, inst, [](ref) {}, [&](auto nested) { each_run(m, nested, on_inst); });
    }
}

} // namespace

auto started_frames::held_at::meets(const held_at& other) const -> bool {
    if (root != other.root) { return false; }
    const auto shared{std::min(path.size(), other.path.size())};
    return std::ranges::equal(
        gsl::span{path}.first(shared), gsl::span{other.path}.first(shared), [](auto a, auto b) {
            return a == b || a == ANY_ITEM || b == ANY_ITEM;
        });
}

auto started_frames::held_at::covers(const held_at& other) const -> bool {
    return root == other.root && path.size() <= other.path.size() &&
           !std::ranges::contains(path, ANY_ITEM) &&
           std::ranges::equal(path, gsl::span{other.path}.first(path.size()));
}

started_frames::started_frames(analyzer& a, gsl::span<const inst_id> body) : a_{a}, mod_{a.mod()} {
    note_uses(body);
}

auto started_frames::held_in(const types::type& type) const -> std::string_view {
    std::vector<gsl::not_null<const types::type*>> pending{&type};
    std::vector<gsl::not_null<const types::type*>> seen;
    std::string_view                               found;
    while (!pending.empty()) {
        const auto at{pending.back()};
        pending.pop_back();
        if (!types::is_pinned(*at) || std::ranges::contains(seen, at)) { continue; }
        seen.emplace_back(at);
        if (const auto part{pinned_part(a_.comp_.ctx(), *at)}; !part.empty()) {
            // A generator says more than the frame inside one
            if (part != "frame") { return part; }
            found = part;
        }
        const auto  add{[&](const auto& fields) {
            for (const auto field : fields) {
                if (field) { pending.emplace_back(field.get()); }
            }
        }};
        const auto& data{at->get_data()};
        if (const auto st{data.as_opt<types::struct_t>()}) { add(st->fields); }
        if (const auto un{data.as_opt<types::union_t>()}) { add(un->fields); }
        if (const auto arr{data.as_opt<types::array>()}) { pending.emplace_back(&arr->underlying); }
        if (const auto closure{data.as_opt<types::closure_t>()}) {
            for (const auto& capture : closure->captures) {
                pending.emplace_back(capture.storage_type.get());
            }
        }
    }
    return found;
}

auto started_frames::receivers_of(inst_id inst) const -> usize {
    if (mod_.tag_of(inst) != tag::field_call || !a_.receiver_uses_.contains(inst)) { return 0; }
    // `Held.run(&mut h)` lists its receiver among what is written
    const auto object{as_inst(*a_.record(inst).ref_field())};
    const auto held{object ? a_.values_.find(*object) : a_.values_.end()};
    const auto known{held == a_.values_.end() ? stdx::none : a_.comptime_value(held->second)};
    const bool names_type{!object || (known && a_.comp_.constants().is_type(*known))};
    return names_type ? 0 : 1;
}

auto started_frames::makes_frame(inst_id inst) const -> bool {
    const auto found{a_.callees_.find(inst)};
    return found != a_.callees_.end() &&
           (found->second->wraps ? found->second->wraps->generator : found->second->generator);
}

auto started_frames::note_uses(gsl::span<const inst_id> body) -> void {
    each_run(mod_, body, [&](inst_id inst) {
        const auto t{mod_.tag_of(inst)};
        if (t == tag::call || t == tag::field_call) {
            auto rec{a_.record(inst)};
            rec.skip_ref();
            if (t == tag::field_call) { rec.skip_str().skip_u32(); }
            rec.skip_ref();
            const auto args{rec.refs_field()};
            for (usize i{0}; i < args.size(); ++i) {
                const auto arg{as_inst(args[i])};
                if (!arg || mod_.tag_of(*arg) != tag::move) { continue; }
                given_.insert_or_assign(*arg, std::pair{inst, i + receivers_of(inst)});
            }
            return;
        }
        stdx::option<inst_id> local;
        stdx::option<ref>     given;
        if (t == tag::let_value) {
            auto rec{a_.record(inst)};
            rec.skip_str().skip_ref();
            local.emplace(inst);
            given = rec.ref_field();
        } else if (t == tag::store) {
            local = as_inst(mod_.data_of(inst).bin.lhs);
            given.emplace(mod_.data_of(inst).bin.rhs);
        }
        if (!local || !given) { return; }
        if (const auto made{as_inst(*given)}) { bound_.insert(*made); }
        if (t == tag::store && mod_.tag_of(*local) != tag::alloc_mut) { return; }
        for (auto& of : lent(*given, {})) {
            if (of.root != *local) { all_.emplace_back(*local, std::move(of)); }
        }
    });
}

auto started_frames::place_of(ref named) const -> stdx::option<held_at> {
    analyzer::part_path path;
    auto                at{as_inst(named)};
    while (at) {
        const auto  t{mod_.tag_of(*at)};
        const auto& d{mod_.data_of(*at)};
        if (t == tag::load || t == tag::deref || t == tag::move) {
            at = as_inst(d.un.operand);
        } else if (t == tag::field_ptr || t == tag::field_val) {
            auto rec{a_.record(*at)};
            at = as_inst(*rec.ref_field());
            path.emplace_back(rec.str_field());
        } else if (t == tag::elem_ptr || t == tag::elem_val) {
            auto rec{t == tag::elem_ptr ? stdx::option<record_reader>{a_.record(*at)} : stdx::none};
            const auto object{rec ? *rec->ref_field() : d.bin.lhs};
            const auto index{as_inst(rec ? *rec->ref_field() : d.bin.rhs)};
            const bool known{index && mod_.tag_of(*index) == tag::int_value};
            path.emplace_back(
                known ? a_.comp_.lasting_name(fmt::format("{}", mod_.data_of(*index).int_value))
                      : ANY_ITEM);
            at = as_inst(object);
        } else {
            break;
        }
    }
    if (!at) { return stdx::none; }
    std::ranges::reverse(path);
    return held_at{.root = *at, .path = std::move(path)};
}

auto started_frames::resolve(const held_at& at, const aims& known) -> std::vector<held_at> {
    std::vector<held_at> out;
    std::vector<held_at> pending{at};
    std::vector<held_at> seen;
    while (!pending.empty()) {
        const auto next{std::move(pending.back())};
        pending.pop_back();
        // One that borrows from itself leads round, with a longer path each time
        const auto same{[&](const held_at& one) { return one.root == next.root; }};
        if (std::ranges::contains(seen, next) || std::ranges::count_if(seen, same) > 4) {
            continue;
        }
        seen.emplace_back(next);
        bool leads{false};
        for (const auto& [local, of] : known) {
            if (local != next.root) { continue; }
            leads = true;
            auto outer{of};
            outer.path.insert(outer.path.end(), next.path.begin(), next.path.end());
            pending.emplace_back(std::move(outer));
        }
        if (!leads) { out.emplace_back(next); }
    }
    return out;
}

auto started_frames::lent(ref arg, const aims& known) const -> std::vector<held_at> {
    const auto type{a_.type_held(arg)};
    const auto pointee{type ? types::pointee_of(*type) : stdx::none};
    if (!pointee || type->is_constant() || held_in(*pointee).empty()) { return {}; }
    const auto inst{as_inst(arg)};
    const bool borrows{
        inst && (mod_.tag_of(*inst) == tag::ref_of || mod_.tag_of(*inst) == tag::address_of)};
    const auto at{place_of(borrows ? *a_.record(*inst).ref_field() : arg)};
    return at ? resolve(*at, known) : std::vector<held_at>{};
}

auto started_frames::starts(inst_id call, usize index) -> bool {
    const auto found{a_.callees_.find(call)};
    // One known only by its interface may do anything with what it is lent
    if (found == a_.callees_.end()) { return true; }
    auto& callee{found->second->wraps ? *found->second->wraps : *found->second};
    if (!a_.comp_.settle_body(callee)) { return true; }
    const auto known{a_.comp_.borrows_of(callee)};
    return !known || index >= 64 || ((known->starts >> index) & 1U) != 0;
}

auto started_frames::ends(inst_id call, usize index) -> bool {
    const auto found{a_.callees_.find(call)};
    if (found == a_.callees_.end()) { return false; }
    auto& callee{found->second->wraps ? *found->second->wraps : *found->second};
    if (a_.comp_.is_prelude_source(*callee.owner)) {
        const auto& m{*callee.owner->uir};
        const auto  name{m.string(m.decl_at(callee.decl).name)};
        if (name == "mem_forget" || name == "retire") { return true; }
    }
    if (!a_.comp_.settle_body(callee)) { return false; }
    const auto known{a_.comp_.borrows_of(callee)};
    return known && index < 64 && ((known->ends >> index) & 1U) != 0;
}

auto started_frames::lets_go(inst_id inst) -> bool {
    const auto given{given_.find(inst)};
    return given != given_.end() && ends(given->second.first, given->second.second);
}

auto started_frames::params() const -> std::vector<inst_id> {
    if (!a_.fn_ || mod_.tag_of(a_.fn_->func) != tag::func) { return {}; }
    record_reader rec{mod_, mod_.data_of(a_.fn_->func).pl.extra};
    return params_of(mod_, rec.body_field());
}

auto started_frames::started_by(inst_id inst, const aims& known) -> starting {
    starting   out;
    const auto add{[](std::vector<held_at>& to, std::vector<held_at> more) {
        std::ranges::move(more, std::back_inserter(to));
    }};
    switch (const auto t{mod_.tag_of(inst)}; t) {
    case tag::call:
    case tag::field_call: {
        const bool method{t == tag::field_call};
        // Making a frame runs nothing of its body yet
        auto&      into{makes_frame(inst) ? out.later : out.now};
        const auto skipped{receivers_of(inst)};
        auto       rec{a_.record(inst)};
        const auto object{*rec.ref_field()};
        if (method) { rec.skip_str().skip_u32(); }
        rec.skip_ref();
        const auto args{rec.refs_field()};
        if (skipped != 0) {
            const ast::type_modifier self{a_.receiver_uses_.at(inst)};
            const auto               type{a_.type_held(object)};
            const auto               pointee{type ? types::pointee_of(*type) : stdx::none};
            const bool writes{self.is_mutable_ref() || self.is_mutable_ptr() || self.is_poly()};
            const bool holds{type && !held_in(pointee ? *pointee : *type).empty()};
            const auto at{writes && holds ? place_of(object) : stdx::none};
            if (at && starts(inst, 0)) { add(into, resolve(*at, known)); }
        }
        for (usize i{0}; i < args.size(); ++i) {
            auto at{lent(args[i], known)};
            if (!at.empty() && starts(inst, i + skipped)) { add(into, std::move(at)); }
        }
        break;
    }
    // A `for` calls `next` on what it is lent
    case tag::for_iter: {
        auto rec{a_.record(inst)};
        rec.skip_str().skip_u32();
        for (const auto walked : rec.refs_field()) { add(out.now, lent(walked, known)); }
        break;
    }
    // An `.await` polls a future where it is
    case tag::await_future: {
        const auto future{*a_.record(inst).ref_field()};
        const auto type{a_.type_held(future)};
        const auto pointee{type ? types::pointee_of(*type) : stdx::none};
        const auto at{type && !held_in(pointee ? *pointee : *type).empty() ? place_of(future)
                                                                           : stdx::none};
        if (at) { add(out.now, resolve(*at, known)); }
        break;
    }
    case tag::builtin: {
        auto rec{a_.record(inst)};
        if (static_cast<syntax::builtin_t>(rec.u32_field()) == syntax::builtin_t::RESUME) {
            const auto args{rec.refs_field()};
            if (!args.empty()) { add(out.now, lent(args.front(), known)); }
        }
        break;
    }
    default: break;
    }
    return out;
}

auto started_frames::started_params(gsl::span<const inst_id> body) -> u64 {
    const auto all{params()};
    const bool holds{std::ranges::any_of(all, [&](inst_id param) {
        const auto type{a_.type_held(inst_ref(param))};
        const auto pointee{type ? types::pointee_of(*type) : stdx::none};
        return type && !held_in(pointee ? *pointee : *type).empty();
    })};
    if (!holds) { return 0; }

    u64        out{0};
    const auto note{[&](const std::vector<held_at>& places) {
        for (const auto& at : places) {
            const auto param{std::ranges::find(all, at.root)};
            const auto index{static_cast<usize>(param - all.begin())};
            if (param != all.end() && index < 64) { out |= u64{1} << index; }
        }
    }};
    each_run(mod_, body, [&](inst_id inst) {
        const auto found{started_by(inst, all_)};
        note(found.now);
        note(found.later);
    });
    return out;
}

auto started_frames::ended_params(gsl::span<const inst_id> body) -> u64 {
    const auto all{params()};
    u64        out{0};
    u64        other{0};
    const auto bit_of{[&](ref moved) -> u64 {
        const auto at{place_of(moved)};
        const auto param{at ? std::ranges::find(all, at->root) : all.end()};
        const auto index{static_cast<usize>(param - all.begin())};
        if (param == all.end() || index >= 64) { return 0; }
        const auto type{a_.type_held(inst_ref(*param))};
        return type && !held_in(*type).empty() ? u64{1} << index : 0;
    }};
    each_run(mod_, body, [&](inst_id inst) {
        if (mod_.tag_of(inst) != tag::move) { return; }
        const auto bit{bit_of(mod_.data_of(inst).un.operand)};
        if (bit == 0) { return; }
        (lets_go(inst) ? out : other) |= bit;
    });
    // One it runs first has to be where it was
    return out == 0 ? 0 : out & ~other & ~started_params(body);
}

} // namespace ghoti::sema::analysis
