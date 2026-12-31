#include "started_frames.hh"

#include <algorithm>
#include <utility>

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

started_frames::started_frames(analyzer& a, gsl::span<const inst_id> body) : a_{a}, mod_{a.mod()} {
    note_borrows(body);
}

auto started_frames::held_in(const types::type& type) const -> std::string_view {
    return pinned_part(a_.comp_.ctx(), type);
}

auto started_frames::note_borrows(gsl::span<const inst_id> body) -> void {
    each_run(mod_, body, [&](inst_id inst) {
        const auto t{mod_.tag_of(inst)};
        if (t == tag::call || t == tag::field_call) {
            const bool method{t == tag::field_call};
            auto       rec{a_.record(inst)};
            rec.skip_ref();
            if (method) { rec.skip_str().skip_u32(); }
            rec.skip_ref();
            const auto args{rec.refs_field()};
            for (usize i{0}; i < args.size(); ++i) {
                const auto arg{as_inst(args[i])};
                if (!arg || mod_.tag_of(*arg) != tag::move) { continue; }
                given_.insert_or_assign(*arg, std::pair{inst, i + (method ? 1UZ : 0UZ)});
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
        if (!local || !given || (t == tag::store && mod_.tag_of(*local) != tag::alloc_mut)) {
            return;
        }
        if (auto of{lent(*given)}; of && of->root != *local) {
            borrows_.insert_or_assign(*local, std::move(*of));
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

    // A local that borrows another leads to it, and that one maybe further
    held_at              found{.root = *at, .path = std::move(path)};
    std::vector<inst_id> seen;
    while (!std::ranges::contains(seen, found.root)) {
        seen.emplace_back(found.root);
        const auto of{borrows_.find(found.root)};
        if (of == borrows_.end()) { break; }
        auto outer{of->second};
        outer.path.insert(outer.path.end(), found.path.begin(), found.path.end());
        found = std::move(outer);
    }
    return found;
}

auto started_frames::lent(ref arg) const -> stdx::option<held_at> {
    const auto type{a_.type_held(arg)};
    const auto pointee{type ? types::pointee_of(*type) : stdx::none};
    if (!pointee || type->is_constant() || held_in(*pointee).empty()) { return stdx::none; }
    const auto inst{as_inst(arg)};
    const bool borrows{
        inst && (mod_.tag_of(*inst) == tag::ref_of || mod_.tag_of(*inst) == tag::address_of)};
    return place_of(borrows ? *a_.record(*inst).ref_field() : arg);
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
    const auto    all{params_of(mod_, rec.body_field())};
    return {all.begin(), all.end()};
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
    return out & ~other;
}

auto started_frames::started_by(inst_id inst) -> std::vector<held_at> {
    std::vector<held_at> out;
    const auto           add{[&](stdx::option<held_at> at) {
        if (at) { out.emplace_back(std::move(*at)); }
    }};
    const auto           t{mod_.tag_of(inst)};
    switch (t) {
    case tag::call:
    case tag::field_call: {
        const bool method{t == tag::field_call};
        auto       rec{a_.record(inst)};
        const auto object{*rec.ref_field()};
        if (method) { rec.skip_str().skip_u32(); }
        rec.skip_ref();
        const auto args{rec.refs_field()};
        if (const auto how{a_.receiver_uses_.find(inst)};
            method && how != a_.receiver_uses_.end()) {
            const ast::type_modifier self{how->second};
            const auto               type{a_.type_held(object)};
            const auto               pointee{type ? types::pointee_of(*type) : stdx::none};
            const bool writes{self.is_mutable_ref() || self.is_mutable_ptr() || self.is_poly()};
            const bool holds{type && !held_in(pointee ? *pointee : *type).empty()};
            if (writes && holds && starts(inst, 0)) { add(place_of(object)); }
        }
        for (usize i{0}; i < args.size(); ++i) {
            if (auto at{lent(args[i])}; at && starts(inst, i + (method ? 1 : 0))) {
                add(std::move(at));
            }
        }
        break;
    }
    // A `for` calls `next` on what it is lent
    case tag::for_iter: {
        auto rec{a_.record(inst)};
        rec.skip_str().skip_u32();
        for (const auto walked : rec.refs_field()) { add(lent(walked)); }
        break;
    }
    case tag::builtin: {
        auto rec{a_.record(inst)};
        if (static_cast<syntax::builtin_t>(rec.u32_field()) == syntax::builtin_t::RESUME) {
            const auto args{rec.refs_field()};
            if (!args.empty()) { add(lent(args.front())); }
        }
        break;
    }
    default: break;
    }
    return out;
}

auto started_frames::started_params(gsl::span<const inst_id> body) -> u64 {
    const auto all{params()};
    const bool lends{std::ranges::any_of(all, [&](inst_id param) {
        const auto type{a_.type_held(inst_ref(param))};
        const auto pointee{type ? types::pointee_of(*type) : stdx::none};
        return pointee && !held_in(*pointee).empty();
    })};
    if (!lends) { return 0; }

    u64 out{0};
    each_run(mod_, body, [&](inst_id inst) {
        for (const auto& at : started_by(inst)) {
            const auto param{std::ranges::find(all, at.root)};
            const auto index{static_cast<usize>(param - all.begin())};
            if (param != all.end() && index < 64) { out |= u64{1} << index; }
        }
    });
    return out;
}

} // namespace ghoti::sema::analysis
