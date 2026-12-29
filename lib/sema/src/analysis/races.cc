#include "races.hh"

#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "generators.hh"
#include "impls.hh"
#include "markers.hh"
#include "module/sema/error.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "types/kinds.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

auto races::note_body(const analyzer& a) -> void {
    if (!a.fn_ || a.fn_->sealed) { return; }
    body_reach reach{.calls = a.runs_, .globals = {}};
    // A raw pointer to a global is only where it is, and what is done with one isn't checked
    std::vector<source> pointed_at;
    for (const auto& [inst, value] : a.values_) {
        if (a.mod().tag_of(inst) != tag::address_of) { continue; }
        for (auto at{as_inst(*a.record(inst).ref_field())}; at;) {
            const auto t{a.mod().tag_of(*at)};
            if (t != tag::field_ptr && t != tag::elem_ptr) {
                pointed_at.emplace_back(a.mod().src_of(*at));
                break;
            }
            at = as_inst(*a.record(*at).ref_field());
        }
    }
    // What replaces a guard goes around it, as giving a whole `Mutex` another value does
    ankerl::unordered_dense::set<std::string_view> overwritten;
    const auto                                     note{[&](ref r) {
        const auto inst{as_inst(r)};
        const auto global{inst ? a.mutable_globals_.find(*inst) : a.mutable_globals_.end()};
        if (global != a.mutable_globals_.end()) { overwritten.insert(global->second); }
    }};
    for (const auto& [inst, value] : a.values_) {
        const auto t{a.mod().tag_of(inst)};
        if (t == tag::store) { note(a.mod().data_of(inst).bin.lhs); }
        if (t == tag::ref_of) {
            const auto type{a.type_held(inst_ref(inst))};
            if (type && !type->is_constant()) { note(*a.record(inst).ref_field()); }
        }
    }
    std::ranges::copy_if(
        a.used_globals_, std::back_inserter(reach.globals), [&](const body_reach::global& global) {
            return std::ranges::none_of(pointed_at,
                                        [&](const source& at) { return same_node(at, global.at); });
        });
    for (auto& global : reach.globals) { global.overwritten = overwritten.contains(global.symbol); }
    a.fn_->reach.emplace(std::move(reach));
}

auto races::note_crossing(const unit&                           u,
                          const source&                         at,
                          std::vector<gsl::not_null<instance*>> functions) -> void {
    if (functions.empty()) { return; }
    c_.crossings_.emplace_back<compilation::crossing>(
        {.owner = &u, .at = at, .functions = std::move(functions)});
}

auto races::functions_in(const types::type& type) -> std::vector<gsl::not_null<instance*>> {
    std::vector<gsl::not_null<instance*>>                           out;
    std::vector<gsl::not_null<const types::type*>>                  pending{&type};
    ankerl::unordered_dense::set<gsl::not_null<const types::type*>> seen;
    while (!pending.empty()) {
        const auto at{pending.back()};
        pending.pop_back();
        if (!seen.insert(at).second) { continue; }
        if (const auto body{c_.closure_body(*at)}) { out.emplace_back(body.get()); }
        const auto& data{at->get_data()};
        if (at->get_kind() == types::type_kind::FRAME) {
            const auto gen{comp::generators{c_}.generator_of(*at)};
            if (gen && gen->body) { out.emplace_back(gen->body.get()); }
        } else if (const auto pointee{types::pointee_of(*at)}) {
            pending.emplace_back(pointee.get());
        } else if (const auto closure{data.as_opt<types::closure_t>()}) {
            for (const auto& capture : closure->captures) {
                pending.emplace_back(capture.captured_type);
            }
        } else if (const auto array{data.as_opt<types::array>()}) {
            pending.emplace_back(&array->underlying);
        } else if (const auto st{data.as_opt<types::struct_t>()}) {
            for (const auto field : st->fields) {
                if (field) { pending.emplace_back(field.get()); }
            }
        } else if (const auto un{data.as_opt<types::union_t>()}) {
            for (const auto field : un->fields) {
                if (field) { pending.emplace_back(field.get()); }
            }
        }
    }
    return out;
}

auto races::is_guarded(types::type& type) -> bool {
    const auto prelude{c_.prelude_unit()};
    if (!prelude) { return false; }
    const auto at{prelude->uir->src_of(inst_id{0})};
    const auto sync{c_.prelude_type("Sync", *prelude, at)};
    if (!sync) { return false; }
    const auto impl{comp::impls{c_}.impl_for(type, **sync)};
    if (impl && *impl) { return true; }

    const auto& data{type.get_data()};
    if (const auto array{data.as_opt<types::array>()}) { return is_guarded(array->underlying); }
    const auto st{data.as_opt<types::struct_t>()};
    const auto un{data.as_opt<types::union_t>()};
    if (!st && !un) { return false; }
    // A variant with nothing in it has nothing to guard
    const auto fields{st ? st->fields : un->fields};
    const auto holds{[](const stdx::option<types::type&>& field) {
        return field && field->get_kind() != types::type_kind::VOID_;
    }};
    return std::ranges::any_of(fields, holds) &&
           std::ranges::all_of(fields, [&](const stdx::option<types::type&>& field) {
               return !holds(field) || is_guarded(*field);
           });
}

auto races::is_shared(types::type& type) -> bool {
    const auto prelude{c_.prelude_unit()};
    if (!prelude) { return true; }
    const auto sync{c_.prelude_type("Sync", *prelude, prelude->uir->src_of(inst_id{0}))};
    const auto holds{sync ? comp::markers{c_}.holds(type, **sync) : result<bool>{true}};
    return !holds || *holds;
}

auto races::is_racy(const body_reach::global& global) -> bool {
    const auto held{c_.global_named(global.symbol)};
    if (held && held->is_thread_local) { return false; }
    // One declared `let` changes only through a `mut` field, which a `Sync` type guards
    return global.is_mutable ? global.overwritten || !is_guarded(*global.type)
                             : !is_shared(*global.type);
}

auto races::check() -> void {
    // The function that led to each one reached, and where it calls it
    struct step {
        stdx::option<const instance&> from{};
        stdx::option<source>          at{};
    };
    for (const auto& [owner, at, functions] : std::exchange(c_.crossings_, {})) {
        ankerl::unordered_dense::map<gsl::not_null<const instance*>, step> seen;
        ankerl::unordered_dense::set<std::string_view>                     told;
        std::vector<gsl::not_null<const instance*>>                        pending;
        for (const auto fn : functions) {
            if (seen.emplace(fn.get(), step{}).second) { pending.emplace_back(fn.get()); }
        }
        for (usize i{0}; i < pending.size(); ++i) {
            const auto& fn{*pending[i]};
            if (!fn.reach) { continue; }
            for (const auto& call : fn.reach->calls) {
                if (seen.emplace(call.to.get(), step{.from = fn, .at = call.at}).second) {
                    pending.emplace_back(call.to.get());
                }
            }
            for (const auto& global : fn.reach->globals) {
                if (told.contains(global.symbol) || !is_racy(global)) { continue; }
                told.insert(global.symbol);

                const auto span{compilation::span_of(*fn.owner, global.at)};
                const auto name{fn.owner->source->source_between(span.start, span.end)};
                std::vector<diagnostic_note> notes;
                notes.emplace_back(
                    c_.located_note(*fn.owner, global.at, fmt::format("`{}` is used here", name)));
                for (auto by{seen.at(&fn)}; by.from; by = seen.at(by.from.get())) {
                    // The steps of a drop are the compiler's own
                    if (c_.is_prelude_source(*by.from->owner)) { continue; }
                    notes.emplace_back(
                        c_.located_note(*by.from->owner, *by.at, "which this call reaches"));
                }
                c_.report_borrow(
                    *owner,
                    at,
                    sema::error::RACY_GLOBAL,
                    fmt::format("This runs on another thread and reaches the mutable global `{}`, "
                                "which nothing keeps two threads from using at once; make it a "
                                "`std.Atomic` or a `std.sync.Mutex`, or `threadlocal`",
                                name),
                    std::move(notes));
            }
        }
    }
}

} // namespace ghoti::sema::analysis::comp
