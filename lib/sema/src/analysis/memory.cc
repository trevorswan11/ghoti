#include <algorithm>
#include <bit>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
#include "attributes.hh"
#include "callables.hh"
#include "decls.hh"
#include "drops.hh"
#include "gir/checks.hh"
#include "gir/function.hh"
#include "gir/instruction.hh"
#include "gir/layout.hh"
#include "heap_bytes.hh"
#include "impls.hh"
#include "index.hh"
#include "init.hh"
#include "iteration.hh"
#include "math.hh"
#include "method_sets.hh"
#include "module/sema/error.hh"
#include "packed.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/comptime.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/messages.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/context.hh"
#include "sema/fixes.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/diagnostic.hh"
#include "support/int128.hh"
#include "syntax/builtins.hh"
#include "target/info.hh"
#include "types.hh"
#include "types/alignment.hh"
#include "types/conversions.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/kinds.hh"
#include "types/numbers.hh"
#include "types/ownership.hh"
#include "types/type.hh"
#include "types/vectors.hh"
#include "vectors.hh"

namespace ghoti::sema::analysis {

namespace {

constexpr std::string_view CONST_CONSTANT{"`const` initializer must be known at compile time"};
constexpr std::string_view ASSIGN_CONSTANT{"Cannot assign to constant variable"};
constexpr std::string_view ASSIGN_NOT_FOLDABLE{
    "`comptime let mut` assignment must be known at compile time"};
constexpr std::string_view STORE_UNDER_RUNTIME{
    "`comptime let mut` assignment depends on a runtime condition"};
// Compile-time memory read whole becomes one constant holding each of its elements
constexpr u64 MAX_MATERIALIZED_ELEMENTS{u64{1} << 24};

// `a * b`, held at the largest `u64` rather than wrapping
[[nodiscard]] auto saturating_mul(u64 a, u64 b) noexcept -> u64 {
    if (a != 0 && b > std::numeric_limits<u64>::max() / a) {
        return std::numeric_limits<u64>::max();
    }
    return a * b;
}

// How many values a compile-time fill of `type` builds: one per scalar it holds
[[nodiscard]] auto values_in(const types::type& type) -> u64 {
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        return saturating_mul(arr->len.known().value_or(1), values_in(arr->underlying));
    }
    if (const auto st{type.get_data().as_opt<types::struct_t>()}; st && !st->is_bit_packed()) {
        u64 total{0};
        for (usize i{0}; i < st->fields.size(); ++i) {
            total = std::min(total + values_in(st->type_at(i)), MAX_MATERIALIZED_ELEMENTS + 1);
        }
        return total;
    }
    return 1;
}

// Whether two slice types differ only in a sentinel, which a pointer cast moves between
[[nodiscard]] auto sentinel_twins(const types::type& a, const types::type& b) -> bool {
    const auto x{a.get_data().as_opt<types::slice>()};
    const auto y{b.get_data().as_opt<types::slice>()};
    return x && y && a.is_constant() == b.is_constant() &&
           types::is_same_unqualified(x->underlying, y->underlying);
}

// A binding's written type, none when it is `auto` and takes its initializer's
[[nodiscard]] auto written_type_of(stdx::option<ref> type) -> stdx::option<ref> {
    if (type && as_well_known(*type) == well_known::auto_type) { return stdx::none; }
    return type;
}

} // namespace

auto pinned_part(const sema::context& ctx, const types::type& t) -> std::string_view {
    if (t.get_kind() == types::type_kind::FRAME) { return "frame"; }
    const auto name{ctx.type_display_name(t)};
    if (name.starts_with("Generator(")) { return "generator"; }
    if (name.starts_with("AsyncFrame(")) { return "future"; }
    if (name.starts_with("AsyncGenerator(")) { return "stream"; }

    const auto st{t.get_data().as_opt<types::struct_t>()};
    if (!st) { return {}; }
    for (const auto field : st->fields) {
        if (!field || !types::is_pinned(*field)) { continue; }
        if (const auto part{pinned_part(ctx, *field)}; !part.empty()) { return part; }
    }
    return {};
}

auto analyzer::local_alignment(gsl::span<const inst_id> attrs)
    -> result<stdx::option<types::alignment>> {
    if (attrs.empty()) { return stdx::none; }
    const auto resolved{TRY(attributes{*this}.fold_attributes(
        attrs, {.target = ast::attribute_target::DECL, .returns_void = false, .declared_by = {}}))};
    return resolved.alignment;
}

auto analyzer::reject_untyped_undefined(const operand& value, const source& src) -> result<void> {
    // Operands still waiting on a type report it too, so only `undefined` itself is refused
    const auto known{comptime_value(value)};
    if (type_of(value).get_kind() != types::type_kind::UNDEFINED || !known ||
        comp_.constants().is_type(*known) ||
        !known_is<ip::undefined_value>(comp_.constants(), *known)) {
        return {};
    }

    return comp_.report(
        u_,
        src,
        sema::error::COMPILE_TIME_ONLY_VALUE,
        "'undefined' only exists at compile time, so it cannot be stored in a 'let' "
        "or 'let mut' binding; use 'const' to alias it");
}

auto analyzer::analyze_alloc_mut(inst_id inst, bool is_comptime_alloc) -> result<operand> {
    auto                       rec{record(inst)};
    const auto&                src{src_of(inst)};
    const auto                 name{rec.str_field()};
    const auto                 type_ref{written_type_of(rec.ref_field())};
    const auto                 alignment{TRY(local_alignment(rec.body_field()))};
    stdx::option<types::type&> type;
    if (type_ref) { type.emplace(*TRY(resolve_type(*type_ref, src))); }

    // Mutable state at compile time lives in a comptime allocation
    if (is_comptime_alloc || is_comptime()) {
        return comp_.new_alloc({
            .type                = type,
            .contents            = {},
            .frame               = frame_,
            .runtime_depth       = absolute_runtime_depth(),
            .keeps_comptime_type = is_comptime_alloc,
        });
    }

    // A type only exists at compile time, so a runtime slot can't hold one
    if (type && type->get_kind() == types::type_kind::TYPE) {
        return comp_.report(u_,
                            src,
                            sema::error::MUTABLE_TYPE_BINDING,
                            std::string{messages::MUTABLE_TYPE_BINDING});
    }
    if (type) { TRY(type_checks{*this}.check_storable(*type, src)); }
    if (type) { TRY(type_checks{*this}.reject_type_holding(*type, src)); }
    if (type && types::is_comptime_numeric(type->get_kind())) {
        return comp_.report(
            u_,
            src,
            sema::error::COMPILE_TIME_ONLY_VALUE,
            fmt::format("'{}' only exists at compile time, so it cannot be stored in "
                        "a 'let mut' binding; use 'comptime let mut'",
                        comp_.ctx().type_display_name(*type)));
    }
    if (type && type->get_kind() == types::type_kind::NORETURN) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "'noreturn' has no values, so nothing can be stored with this type");
    }

    if (!type) {
        if (alignment) {
            return comp_.report(u_,
                                src,
                                sema::error::ILLEGAL_ATTRIBUTE,
                                "An aligned `let mut` needs a written type, since the alignment "
                                "applies to its storage");
        }

        // The first store gives an untyped `let mut` its type
        return place{
            .address = {}, .pointee = &builtin(types::type_kind::UNDEFINED), .is_mutable = true};
    }

    const auto slot{builder_.emit_alloca(*type, {}, false, alignment)};
    name_variable(slot_value{.address = gir::value{slot, *type}, .type = type.get()}, name, src);
    return place{.address = gir::value{slot, *type}, .pointee = type.get(), .is_mutable = true};
}

auto analyzer::check_store(const comptime_place& p, const source& src) -> result<void> {
    if (p.read_only) {
        return comp_.report(
            u_, src, sema::error::ASSIGNMENT_TO_CONST, std::string{ASSIGN_CONSTANT});
    }
    auto& alloc{comp_.alloc_at(p)};
    // Initializers may run in any order, so none may change what another reads
    if (alloc.lasting && !alloc.heap && comp_.in_initializer()) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "A module-level initializer can't write a module-level `comptime let "
                            "mut`, since initializers run in no set order; write it in a "
                            "`comptime` block");
    }
    if (!p.borrowed && alloc.frame != frame_ && alloc.frame != env_frame_) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "A compile-time evaluation can't write memory another evaluation "
                            "owns");
    }

    // Memory reached by reference may be written from a call deeper in runtime branches
    const auto depth{absolute_runtime_depth()};
    if (p.borrowed ? depth > alloc.runtime_depth : depth != alloc.runtime_depth) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE,
                            std::string{STORE_UNDER_RUNTIME});
    }

    // Runtime code tried at compile time may be abandoned, and its stores with it
    if (comp_.outlasts_speculation(p)) { return comp_.needs_runtime(u_, src); }
    if (alloc.heap && alloc.heap->frozen) {
        return comp_.report(u_,
                            src,
                            sema::error::ASSIGNMENT_TO_CONST,
                            "This compile-time memory became a read-only global, so it can't be "
                            "written");
    }
    comp_.note_probe_write(p.alloc);
    return {};
}

auto analyzer::store_comptime(const comptime_place& p, const operand& value, const source& src)
    -> result<void> {
    // A field that excludes values is checked as a runtime store to it is
    const bool byte_block{heap_bytes{*this}.is_byte_block(p.alloc)};
    if (p.path.size() > (byte_block ? 1U : 0U)) {
        auto parent{p};
        parent.path.pop_back();
        DISCARD(TRY(checked_field(type_of(operand{parent}), p.path.back().index, value, src)));
    }

    TRY(check_store(p, src));
    auto& alloc{comp_.alloc_at(p)};

    // An element or field is stored in place, over what the memory held
    if (!p.path.empty()) {
        auto&      element_type{*p.path.back().type};
        const auto stored{[&] {
            const auto scope{comptime_scope()};
            return coerce_to(value, element_type, src, {.what = use_site::kind::STORE});
        }()};
        const auto typed{TRY(stored)};
        const auto element{TRY(require_comptime(typed, src))};
        if (byte_block) {
            TRY(heap_bytes{*this}.store_bytes(p, element, src));
            comp_.note_store(p);
            return {};
        }
        const auto whole_type{comp_.alloc_at(p).type};
        ASSERT(whole_type, "only typed compile-time memory has elements");
        TRY(store_contents(comp_.alloc_at(p).contents, *whole_type, p.path, element, src));
        comp_.note_store(p);
        return {};
    }

    // An untyped `.{...}` or `.name` is known once it takes the slot's type
    if (is_untyped_literal(value)) {
        if (!alloc.type) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                "An untyped `.{ ... }` or `.name` takes the type of the memory it "
                                "is stored in, so write the `comptime let mut`'s type");
        }

        auto&      type{*alloc.type};
        const auto typed{[&] {
            const auto scope{comptime_scope()};
            return coerce_to(value, type, src, {.what = use_site::kind::STORE});
        }()};
        return store_comptime(p, TRY(typed), src);
    }

    DISCARD(TRY(require_comptime(value, src)));
    if (!alloc.type) {
        // A bare `undefined` gives no type to hold what is written later
        if (type_of(value).get_kind() == types::type_kind::UNDEFINED) {
            const auto binding{alloc.keeps_comptime_type ? "comptime let mut" : "let mut"};
            return comp_.report(
                u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("A `{0}` set to `undefined` needs a type written", binding));
        }

        // An untyped `comptime let mut` stays comptime_int, an untyped `let mut` takes a type
        auto& from{type_of(value)};
        alloc.type.emplace(alloc.keeps_comptime_type ? from : type_of(TRY(concrete(value, src))));
    }

    const auto stored{TRY(coerce_to(value, *alloc.type, src, {.what = use_site::kind::STORE}))};

    // `alloc` may have moved while coercing
    const auto known{TRY(require_comptime(stored, src))};
    comp_.alloc_at(p).contents = comptime_contents{.whole = known, .parts = {}};
    comp_.note_store(p);
    return {};
}

auto analyzer::comptime_range(const operand& dest, std::string_view what, const source& src)
    -> result<memory_view> {
    const auto into{TRY(view_of(dest, src))};
    if (!into && !element_type_of(types::pointee_of(type_of(dest)).value_or(type_of(dest)))) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("{} needs a slice or an array to write; found '{}'",
                                        what,
                                        comp_.ctx().type_display_name(type_of(dest))));
    }
    if (!into) {
        // A known value has no storage to write, and a runtime one is written when the code runs
        if (comptime_value(dest)) {
            return comp_.report(
                u_, src, sema::error::ASSIGNMENT_TO_CONST, std::string{ASSIGN_CONSTANT});
        }
        return comp_.needs_runtime(u_, src);
    }
    if (!into->is_mutable) {
        return comp_.report(
            u_, src, sema::error::ASSIGNMENT_TO_CONST, std::string{ASSIGN_CONSTANT});
    }

    return *into;
}

auto analyzer::comptime_range_copy(const operand&   dest,
                                   const operand&   from,
                                   std::string_view what,
                                   const source&    src) -> result<void> {
    const auto into{TRY(comptime_range(dest, what, src))};
    auto&      pool{comp_.constants()};

    // The source is read whole before any element is written, so the two may overlap
    std::vector<operand> elements;
    if (const auto view{TRY(view_of(from, src))}) {
        // Byte-addressed memory copies the values it holds, whatever type the views read
        if (TRY(heap_bytes{*this}.copy_cells(into, *view, src))) { return {}; }
        for (u64 i{0}; i < view->len; ++i) {
            elements.emplace_back(load_comptime(heap_bytes{*this}.view_element(*view, i)));
        }
    } else {
        auto&      array{comp_.ctx().get_array(
            types::mut::CONSTANT, false, static_cast<usize>(into.len), *into.elem)};
        const auto source_value{
            is_untyped_literal(from)
                ? TRY(coerce_to(from, array, src, {.what = use_site::kind::STORE}))
                : TRY(read_through_reference(from, src))};
        const auto  known{TRY(require_comptime(source_value, src))};
        const auto& data{pool.value_at(known).data};
        if (const auto agg{data.as_opt<ip::aggregate_value>()}) {
            for (const auto& e : agg->elements) {
                elements.emplace_back(e ? operand{*e}
                                        : operand{pool.intern(ip::undefined_value{}, *into.elem)});
            }
        } else if (const auto text{data.as_opt<std::string>()}) {
            for (const char c : *text) {
                elements.emplace_back(pool.intern(u64{static_cast<u8>(c)}, *into.elem));
            }
        } else if (!element_type_of(type_of(source_value))) {
            return comp_.report(u_,
                                src,
                                sema::error::TYPE_MISMATCH,
                                fmt::format("{} needs a slice or an array to read; found '{}'",
                                            what,
                                            comp_.ctx().type_display_name(type_of(source_value))));
        } else {
            // An undefined source copies undefined elements
            ASSERT(data.is<ip::undefined_value>(), "a known array or slice holds its elements");
            for (u64 i{0}; i < into.len; ++i) {
                elements.emplace_back(pool.intern(ip::undefined_value{}, *into.elem));
            }
        }
    }

    if (elements.size() != into.len) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("{} with mismatched slice lengths", what));
    }

    for (u64 i{0}; i < into.len; ++i) {
        TRY(store_comptime(
            heap_bytes{*this}.view_element(into, i), elements[static_cast<usize>(i)], src));
    }

    return {};
}

auto analyzer::comptime_fill(const operand& dest, const operand& value, const source& src)
    -> result<void> {
    const auto  into{TRY(comptime_range(dest, "@memset", src))};
    const auto& ctx{comp_.ctx()};

    // Every value the fill writes is built and stored one at a time, so too many never finish
    if (saturating_mul(into.len, values_in(*into.elem)) > MAX_MATERIALIZED_ELEMENTS) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("`@memset` of {} '{}' elements is too large to run at "
                                        "compile time",
                                        into.len,
                                        ctx.type_display_name(*into.elem)));
    }

    // Each element takes the value itself, as the runtime fill stores it
    const auto filled{TRY(coerce_to(value, *into.elem, src, {.what = use_site::kind::STORE}))};
    DISCARD(TRY(require_comptime(filled, src)));
    for (u64 i{0}; i < into.len; ++i) {
        TRY(store_comptime(heap_bytes{*this}.view_element(into, i), filled, src));
    }

    return {};
}

auto analyzer::load_comptime(const comptime_place& p) -> operand {
    if (heap_bytes{*this}.is_byte_block(p.alloc)) { return heap_bytes{*this}.load_bytes(p); }
    comp_.note_read(p);
    auto& alloc{comp_.alloc_at(p)};
    return read_node(
        alloc.contents, alloc.type.value_or(builtin(types::type_kind::UNDEFINED)), p.path);
}

auto analyzer::read_node(comptime_contents&             root,
                         types::type&                   type,
                         gsl::span<const comptime_step> path) -> ip::index {
    auto& pool{comp_.constants()};

    // Stored parts are read where they are, and what's under them from the whole value
    comptime_contents*      node{&root};
    stdx::option<ip::index> value;
    auto*                   container{&type};
    for (const auto& step : path) {
        if (node) {
            const auto part{std::ranges::lower_bound(
                node->parts, step.index, {}, &std::pair<u32, comptime_contents>::first)};
            if (part != node->parts.end() && part->first == step.index) {
                node      = &part->second;
                container = step.type.get();
                continue;
            }
            value = node->whole;
            node  = nullptr;
        }
        value     = contents_element(value, *container, step);
        container = step.type.get();
    }
    if (node) { return materialize(*node, *container); }
    return value.value_or(pool.intern(ip::undefined_value{}, *container));
}

auto analyzer::contents_element(stdx::option<ip::index> whole,
                                types::type&            container,
                                const comptime_step&    step) -> ip::index {
    auto& pool{comp_.constants()};
    if (!whole || pool.is_type(*whole)) { return pool.intern(ip::undefined_value{}, *step.type); }
    const auto& data{pool.value_at(*whole).data};

    // A slice's length is the only part of it stores reach
    if (container.get_kind() == types::type_kind::SLICE) {
        ASSERT(step.index == SLICE_LEN_FIELD, "a compile-time path steps only to a slice's length");
        const auto len{[&] -> stdx::option<u64> {
            if (const auto memory{data.as_opt<ip::memory_value>()}) { return memory->len; }
            if (const auto address{data.as_opt<ip::address_value>()}) { return address->len; }
            if (const auto agg{data.as_opt<ip::aggregate_value>()}) { return agg->elements.size(); }
            if (const auto text{data.as_opt<std::string>()}) { return text->size(); }
            return stdx::none;
        }()};
        if (!len) { return pool.intern(ip::undefined_value{}, *step.type); }
        return pool.intern(u64{*len}, *step.type);
    }

    // A union's field holds its payload while it is the active one
    const auto ut{container.get_data().as_opt<types::union_t>()};
    if (const auto un{data.as_opt<ip::union_value>()}; un && ut) {
        const bool active{step.index < ut->field_names.size() &&
                          un->active_field == ut->field_names[step.index]};
        return active && !un->payload.empty() ? un->payload.front()
                                              : pool.intern(ip::undefined_value{}, *step.type);
    }

    if (const auto agg{data.as_opt<ip::aggregate_value>()};
        agg && step.index < agg->elements.size() && agg->elements[step.index]) {
        return *agg->elements[step.index];
    }
    if (const auto text{data.as_opt<std::string>()}; text && step.index < text->size()) {
        const auto byte{static_cast<u8>((*text)[step.index])};
        return intern_int(pool, big_int{static_cast<u128>(byte)}, *step.type);
    }
    return pool.intern(ip::undefined_value{}, *step.type);
}

auto analyzer::store_contents(comptime_contents&             node,
                              types::type&                   type,
                              gsl::span<const comptime_step> path,
                              ip::index                      value,
                              const source&                  src) -> result<void> {
    if (path.empty()) {
        node = comptime_contents{.whole = value, .parts = {}};
        return {};
    }

    // A union's payload is whichever field was stored last, so it's rebuilt whole
    if (type.get_kind() == types::type_kind::UNION) {
        const auto whole{materialize(node, type)};
        node = comptime_contents{.whole = TRY(with_element(whole, type, path, value, src)),
                                 .parts = {}};
        return {};
    }

    // A slice with another length is another value
    if (type.get_kind() == types::type_kind::SLICE) {
        const auto resized{TRY(with_length(materialize(node, type), value, src))};
        node = comptime_contents{.whole = resized, .parts = {}};
        return {};
    }

    // An array, vector or struct keeps the element apart from what the memory held before
    const auto& step{path.front()};
    auto        part{std::ranges::lower_bound(
        node.parts, step.index, {}, &std::pair<u32, comptime_contents>::first)};
    if (part == node.parts.end() || part->first != step.index) {
        part = node.parts.emplace(
            part,
            step.index,
            comptime_contents{.whole = contents_element(node.whole, type, step), .parts = {}});
    }
    return store_contents(part->second, *step.type, path.subspan(1), value, src);
}

auto analyzer::materialize(comptime_contents& node, types::type& type) -> ip::index {
    auto& pool{comp_.constants()};
    if (node.parts.empty()) {
        return node.whole.value_or(pool.intern(ip::undefined_value{}, type));
    }

    // Each element's type, from the array, vector or struct holding them
    std::vector<stdx::option<types::type&>> types;
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        const auto len{arr->len.known().value_or(0)};
        if (len > MAX_MATERIALIZED_ELEMENTS) {
            ASSERT(last_src_, "compile-time memory is read while an instruction is analyzed");
            DISCARD(comp_.report(u_,
                                 *last_src_,
                                 sema::error::COMPTIME_EVALUATION_FAILED,
                                 fmt::format("A compile-time '{}' is too long to read whole; read "
                                             "its elements one at a time",
                                             comp_.ctx().type_display_name(type))));
            return pool.intern(ip::undefined_value{}, comp_.ctx().get_poison());
        }
        types.assign(len, arr->underlying);
    } else if (const auto vec{type.get_data().as_opt<types::vector>()}) {
        types.assign(vec->len.known().value_or(0), vec->underlying);
    } else if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
        types.assign(st->fields.begin(), st->fields.end());
    } else {
        UNREACHABLE("only arrays, vectors and structs keep their stored parts apart");
    }

    std::vector<stdx::option<ip::index>> elements(types.size());
    for (usize i{0}; i < types.size(); ++i) {
        if (!types[i]) { continue; }
        elements[i] =
            contents_element(node.whole, type, comptime_step{static_cast<u32>(i), &*types[i]});
    }
    for (auto& [index, part] : node.parts) { elements[index] = materialize(part, *types[index]); }

    // Read whole once, it's kept whole until the next store into it
    node = comptime_contents{.whole = pool.intern(ip::aggregate_value{std::move(elements)}, type),
                             .parts = {}};
    return *node.whole;
}

auto analyzer::comptime_copy(const comptime_place& p, const source& src) -> result<place> {
    auto&      type{type_of(operand{p})};
    const auto value{TRY(as_runtime(load_comptime(p), src))};
    return spill(value, type, false);
}

auto analyzer::memory_address(const comptime_place& p, types::type& type) -> ip::index {
    // A byte-addressed block's address is its offset, and a part's the path into the value there
    if (heap_bytes{*this}.is_byte_block(p.alloc)) {
        const auto& first{p.path.front()};
        if (p.path.size() > 1) {
            ASSERT(last_src_, "compile-time memory is addressed while an instruction is analyzed");
            DISCARD(heap_bytes{*this}.store_bytes(
                comptime_place{.alloc = p.alloc, .path = {first}, .borrowed = true},
                heap_bytes{*this}
                    .load_bytes(comptime_place{.alloc = p.alloc, .path = {first}, .borrowed = true})
                    .as<ip::index>(),
                *last_src_));
        }
        std::vector<u32> rest;
        for (const auto& step : p.path | std::views::drop(1)) { rest.emplace_back(step.index); }
        return comp_.constants().intern(ip::memory_value{.alloc     = p.alloc,
                                                         .path      = std::move(rest),
                                                         .offset    = first.index,
                                                         .len       = 0,
                                                         .serial    = comp_.alloc_at(p).serial,
                                                         .is_recast = false},
                                        type);
    }

    std::vector<u32> path;
    path.reserve(p.path.size());
    for (const auto& step : p.path) { path.emplace_back(step.index); }
    return comp_.constants().intern(ip::memory_value{.alloc  = p.alloc,
                                                     .path   = std::move(path),
                                                     .serial = comp_.alloc_at(p).serial},
                                    type);
}

auto analyzer::named_place(const ip::memory_value& memory) -> stdx::option<comptime_place> {
    const auto alloc{comp_.alloc_of(memory)};
    if (!alloc) { return stdx::none; }

    // Each step's type, from the array, struct, union or slice holding it
    comptime_place p{.alloc = memory.alloc, .path = {}, .borrowed = true};
    auto           type{alloc->type};

    // A part of a byte-addressed block's value starts from the value's own type
    if (alloc->heap && alloc->heap->cells) {
        const auto& cells{*alloc->heap->cells};
        const auto  at{std::ranges::lower_bound(cells, memory.offset, {}, &heap_cell::byte)};
        if (memory.path.empty() || at == cells.end() || at->byte != memory.offset) {
            return stdx::none;
        }
        p.path.emplace_back(comptime_step{static_cast<u32>(memory.offset), at->type});
        type.emplace(*at->type);
    }
    for (const auto i : memory.path) {
        if (!type) { return stdx::none; }
        stdx::option<types::type&> next;
        if (const auto arr{type->get_data().as_opt<types::array>()}) {
            next.emplace(arr->underlying);
        } else if (const auto st{type->get_data().as_opt<types::struct_t>()};
                   st && i < st->fields.size()) {
            next = st->fields[i];
        } else if (const auto ut{type->get_data().as_opt<types::union_t>()};
                   ut && i < ut->field_names.size()) {
            next.emplace(ut->type_at(i));
        } else if (type->get_kind() == types::type_kind::SLICE && i == SLICE_LEN_FIELD) {
            next.emplace(builtin(types::type_kind::USIZE));
        }

        if (!next) { return stdx::none; }
        p.path.emplace_back(comptime_step{i, next.get()});
        type = next;
    }

    return p;
}

auto analyzer::memory_place(const operand& op, const source& src)
    -> result<stdx::option<comptime_place>> {
    const auto  index{comptime_value(op)};
    const auto& pool{comp_.constants()};
    if (!index || pool.is_type(*index)) { return stdx::none; }
    const auto memory{known_as<ip::memory_value>(pool, *index)};
    if (!memory) { return stdx::none; }
    const auto alloc{comp_.alloc_of(*memory)};
    if (!alloc) {
        return comp_.report(u_,
                            src,
                            sema::error::ESCAPING_LOCAL_REFERENCE,
                            "This address refers to a compile-time local that has ended");
    }
    TRY(check_heap_use(*alloc, src));

    // A byte-addressed block is read in the type the address has
    if (alloc->heap && alloc->heap->cells) {
        if (!memory->path.empty()) { return named_place(*memory); }
        auto&      held{type_of(op)};
        const auto slice{held.get_data().as_opt<types::slice>()};
        const auto pointee{slice ? stdx::option<types::type&>{slice->underlying}
                                 : types::pointee_of(held)};
        if (!pointee) { return stdx::none; }
        return stdx::option<comptime_place>{comptime_place{
            .alloc    = memory->alloc,
            .path     = {comptime_step{static_cast<u32>(memory->offset), &*pointee}},
            .borrowed = true,
        }};
    }

    auto       p{named_place(*memory)};
    const auto through{types::pointee_of(type_of(op))};
    const bool twins{p && through && sentinel_twins(type_of(operand{*p}), *through)};
    if (p && memory->is_recast && !twins) {
        return comp_.report(
            u_,
            src,
            sema::error::TYPE_MISMATCH,
            fmt::format("Compile-time memory holding '{}' can't be used through a '{}'; cast the "
                        "pointer back to the type it was made with",
                        comp_.ctx().type_display_name(type_of(operand{*p})),
                        comp_.ctx().type_display_name(type_of(op))));
    }

    return p;
}

auto analyzer::check_heap_use(const comptime_alloc& block, const source& src) -> result<void> {
    if (!block.heap) { return {}; }
    if (block.heap->freed) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_USE_AFTER_FREE,
                            "This compile-time memory is used after it was freed",
                            block.heap->freed);
    }
    if (!block.type && !block.heap->cells) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_BLOCK_UNTYPED,
                            "A block from `@comptimeAlloc` has no type until a `@ptrCast` gives "
                            "it one, such as `@ptrCast(^mut T, p)`");
    }

    return {};
}

auto analyzer::freeze_heap(ip::index value, const source& src) -> result<ip::index> {
    if (!comp_.holds_heap_memory(value)) { return value; }
    frozen_values done;
    return freeze_value(value, done, src);
}

auto analyzer::freeze_value(ip::index value, frozen_values& done, const source& src)
    -> result<ip::index> {
    auto& pool{comp_.constants()};
    if (pool.is_type(value)) { return value; }
    if (const auto found{done.find(std::to_underlying(value))}; found != done.end()) {
        return found->second;
    }

    // Interning may move the pool's storage, so what is read is copied out first
    const auto data{pool.value_at(value).data};
    const auto held_type{pool.value_at(value).type};
    if (!held_type) { return value; }
    auto&      type{*held_type};
    const auto each{[&](std::vector<stdx::option<ip::index>> elements) -> result<ip::index> {
        for (auto& element : elements) {
            if (element) { element = TRY(freeze_value(*element, done, src)); }
        }
        return pool.intern(ip::aggregate_value{std::move(elements)}, type);
    }};

    auto frozen{value};
    if (const auto memory{data.as_opt<ip::memory_value>()}) {
        frozen = TRY(frozen_address(*memory, type, done, src));
    } else if (const auto agg{data.as_opt<ip::aggregate_value>()}) {
        frozen = TRY(each(agg->elements));
    } else if (const auto un{data.as_opt<ip::union_value>()}) {
        auto changed{*un};
        for (auto& payload : changed.payload) { payload = TRY(freeze_value(payload, done, src)); }
        frozen = pool.intern(std::move(changed), type);
    } else if (const auto address{data.as_opt<ip::address_value>()}) {
        auto changed{*address};
        for (auto& pointee : changed.pointee) { pointee = TRY(freeze_value(pointee, done, src)); }
        frozen = pool.intern(std::move(changed), type);
    }

    done.insert_or_assign(std::to_underlying(value), frozen);
    return frozen;
}

auto analyzer::frozen_address(const ip::memory_value& memory,
                              types::type&            type,
                              frozen_values&          done,
                              const source&           src) -> result<ip::index> {
    auto&      pool{comp_.constants()};
    const auto block{comp_.alloc_of(memory)};
    if (!block) {
        return comp_.report(u_,
                            src,
                            sema::error::ESCAPING_LOCAL_REFERENCE,
                            "This address refers to a compile-time local that has ended");
    }
    if (!block->heap) { return pool.intern(memory, type); }
    TRY(check_heap_use(*block, src));

    const bool addresses{type.get_kind() == types::type_kind::POINTER ||
                         type.get_kind() == types::type_kind::SLICE ||
                         type.get_kind() == types::type_kind::REFERENCE};
    if (addresses && !type.is_constant()) {
        return comp_.report(u_,
                            src,
                            sema::error::ASSIGNMENT_TO_CONST,
                            fmt::format("Compile-time heap memory becomes a read-only global here, "
                                        "so a '{}' can't point into it; drop the `mut`",
                                        comp_.ctx().type_display_name(type)));
    }

    const auto symbol{TRY(frozen_block(memory.alloc, done, src))};
    if (comp_.alloc_of(memory)->heap->cells) {
        return heap_bytes{*this}.frozen_byte_address(memory, type, symbol, src);
    }
    std::vector<u64> path{memory.path.begin(), memory.path.end()};
    const bool       slice{type.get_kind() == types::type_kind::SLICE};
    if (slice && !memory.is_recast) { path.emplace_back(memory.offset); }

    // What it points at, from the global's value, so compile-time code still reads through it
    std::vector<ip::index> pointee;
    const auto             whole{comp_.alloc_of(memory)->heap->frozen_value};
    const auto             at{named_place(memory)};
    if (whole && at && !memory.is_recast) {
        const auto element_at{[&](ip::index from, u32 i) -> stdx::option<ip::index> {
            const auto agg{known_as<ip::aggregate_value>(pool, from)};
            if (!agg || i >= agg->elements.size()) { return stdx::none; }
            return agg->elements[i];
        }};
        const auto reach{[&](gsl::span<const u32> steps) -> stdx::option<ip::index> {
            stdx::option<ip::index> reached{*whole};
            for (const auto i : steps) { reached = reached ? element_at(*reached, i) : stdx::none; }
            return reached;
        }};
        const auto run{[&](gsl::span<const u32> array, u64 from, u64 count) {
            const auto held{reach(array)};
            for (u64 i{from}; held && i < from + count; ++i) {
                const auto element{element_at(*held, static_cast<u32>(i))};
                if (!element) {
                    pointee.clear();
                    return;
                }
                pointee.emplace_back(*element);
            }
        }};

        const gsl::span<const u32> steps{memory.path};
        auto&                      parent{at->path.size() > 1 ? *at->path[at->path.size() - 2].type
                                                              : *comp_.alloc_of(memory)->type};
        if (slice) {
            run(steps, memory.offset, memory.len);
        } else if (!steps.empty() && parent.get_data().is<types::array>()) {
            const auto len{parent.get_data().as<types::array>().len.known()};
            if (len) { run(steps.first(steps.size() - 1), steps.back(), *len - steps.back()); }
        } else if (const auto reached{reach(steps)}) {
            pointee.emplace_back(*reached);
        }
    }

    return pool.intern(ip::address_value{.symbol  = symbol,
                                         .pointee = std::move(pointee),
                                         .path    = std::move(path),
                                         .len = slice ? stdx::option<u64>{memory.len} : stdx::none},
                       type);
}

auto analyzer::frozen_block(u32 alloc, frozen_values& done, const source& src)
    -> result<std::string> {
    const comptime_place p{alloc};
    if (const auto& symbol{comp_.alloc_at(p).heap->frozen}) { return *symbol; }
    if (comp_.alloc_at(p).heap->cells) { return heap_bytes{*this}.frozen_bytes(alloc, done, src); }

    auto&       type{*comp_.alloc_at(p).type};
    const auto& arr{type.get_data().as<types::array>()};
    const auto  len{TRY(known_length(arr.len))};
    if (len > MAX_MATERIALIZED_ELEMENTS) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("A compile-time block of {} '{}' is too long to become a "
                                        "global",
                                        len,
                                        comp_.ctx().type_display_name(arr.underlying)));
    }

    // Named before its contents are frozen, so a block that reaches itself ends there
    auto name{comp_.literal_global_name("comptime_heap")};
    comp_.note_probe_write(p.alloc);
    comp_.alloc_at(p).heap->frozen = name;
    const auto contents{materialize(comp_.alloc_at(p).contents, type)};
    const auto frozen{TRY(freeze_value(contents, done, src))};
    comp_.alloc_at(p).heap->frozen_value = frozen;

    // Memory that holds a `mut` field is still written once it is a global
    auto& global{comp_.gir().add_global(
        name, type, !types::holds_mutable_field(type), stdx::none, gir::linkage::INTERNAL)};
    global.const_init.emplace(frozen);
    return name;
}

auto analyzer::builtin_comptime_alloc(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(expect_arity(args, 2, src));
    TRY(require_comptime_code("@comptimeAlloc", src));
    if (comp_.speculating_runtime()) { return comp_.needs_runtime(u_, src); }

    const auto len{TRY(require_comptime_int(TRY(resolve_value(args[0], src)), src)).to_u128()};
    const auto alignment{
        TRY(require_comptime_int(TRY(resolve_value(args[1], src)), src)).to_u128()};
    constexpr u128 most{std::numeric_limits<u64>::max()};
    if (!len || *len == 0 || *len > most) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_ALLOC_EMPTY,
                            "`@comptimeAlloc` needs a length of at least one byte");
    }
    if (!alignment || *alignment > most || !std::has_single_bit(static_cast<u64>(*alignment))) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_ALLOC_ALIGNMENT,
                            "`@comptimeAlloc` needs an alignment that is a power of two");
    }

    if (!comp_.take_heap_bytes(static_cast<u64>(*len))) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("Compile-time allocations ran past the editor's limit of "
                                        "{} bytes; raise `comptimeHeapLimit` if they are meant to "
                                        "grow this large",
                                        *comp_.limits().heap_bytes));
    }

    const auto block{comp_.new_alloc({
        .type                = stdx::none,
        .contents            = {},
        .frame               = frame_,
        .runtime_depth       = absolute_runtime_depth(),
        .keeps_comptime_type = false,
        .lasting             = true,
        .heap =
            heap_block{.len = static_cast<u64>(*len), .alignment = static_cast<u64>(*alignment)},
    })};
    auto&      ctx{comp_.ctx()};
    auto&      byte_ptr{ctx.get_pointer(types::mut::MUTABLE, ctx.get_int(8, false))};
    return operand{comp_.constants().intern(ip::memory_value{.alloc  = block.alloc,
                                                             .path   = {},
                                                             .offset = 0,
                                                             .len    = 0,
                                                             .serial = comp_.alloc_at(block).serial,
                                                             .is_recast = false},
                                            byte_ptr)};
}

auto analyzer::builtin_comptime_free(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(expect_arity(args, 1, src));
    TRY(require_comptime_code("@comptimeFree", src));
    if (comp_.speculating_runtime()) { return comp_.needs_runtime(u_, src); }

    const auto& pool{comp_.constants()};
    const auto  ptr{TRY(require_comptime(TRY(resolve_value(args[0], src)), src))};
    const auto  memory{pool.is_type(ptr) ? stdx::none : known_as<ip::memory_value>(pool, ptr)};
    const auto  block{memory ? comp_.alloc_of(*memory) : stdx::none};
    if (!block || !block->heap) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_INVALID_FREE,
                            "`@comptimeFree` frees only a block from `@comptimeAlloc`");
    }
    if (block->heap->freed) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_DOUBLE_FREE,
                            "This compile-time memory was already freed",
                            block->heap->freed);
    }

    if (block->heap->frozen) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "This compile-time memory became a read-only global, so it can't be "
                            "freed");
    }

    // A block's start is its first element, however deep the arrays it begins with go
    const bool at_start{memory->offset == 0 &&
                        std::ranges::all_of(memory->path, [](u32 i) { return i == 0; })};
    if (!at_start) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_INVALID_FREE,
                            "`@comptimeFree` needs a pointer to the start of its block");
    }

    const comptime_place p{.alloc = memory->alloc, .path = {}, .borrowed = true};
    if (absolute_runtime_depth() > block->runtime_depth) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE,
                            std::string{STORE_UNDER_RUNTIME});
    }

    comp_.note_probe_write(p.alloc);
    comp_.give_heap_bytes(block->heap->len);
    block->contents    = {};
    block->heap->freed = comp_.located_note(u_, src, "freed here");
    comp_.note_store(p);
    return void_value();
}

auto analyzer::require_comptime_code(std::string_view what, const source& src) -> result<void> {
    if (is_comptime()) { return {}; }
    return comp_.report(u_,
                        src,
                        sema::error::COMPILE_TIME_ONLY_VALUE,
                        fmt::format("`{}` runs only at compile time", what));
}

auto analyzer::type_heap_block(const ip::memory_value& memory,
                               comptime_alloc&         block,
                               types::type&            target,
                               const source&           src) -> result<ip::index> {
    auto& pool{comp_.constants()};
    auto& ctx{comp_.ctx()};
    auto& pointee{*types::pointee_of(target)};
    if (block.heap->freed) { TRY(check_heap_use(block, src)); }

    // An opaque pointer gives no type, so the block waits for the next cast
    if (pointee.get_kind() == types::type_kind::OPAQUE) { return pool.intern(memory, target); }

    TRY(layout_ready(pointee, src));
    const auto layout{ctx.target_info.layout};
    const u64  size{gir::size_of(pointee, layout)};
    const u64  alignment{gir::align_of(pointee, layout)};
    const auto name{ctx.type_display_name(pointee)};
    if (size == 0 || block.heap->len % size != 0) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_BLOCK_SIZE,
                            fmt::format("A compile-time block of {} bytes can't hold a whole "
                                        "number of '{}', which takes {} bytes",
                                        block.heap->len,
                                        name,
                                        size));
    }
    if (alignment > block.heap->alignment) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_BLOCK_ALIGNMENT,
                            fmt::format("A compile-time block aligned to {} bytes can't hold '{}', "
                                        "which needs {}",
                                        block.heap->alignment,
                                        name,
                                        alignment));
    }

    block.type.emplace(ctx.get_array(
        types::mut::MUTABLE, false, static_cast<usize>(block.heap->len / size), pointee));
    auto first{memory};
    first.path = {0};
    return pool.intern(std::move(first), target);
}

auto analyzer::recast_memory(ip::memory_value memory, types::type& target, const source& src)
    -> result<ip::index> {
    if (const auto block{comp_.alloc_of(memory)}; block && block->heap && block->heap->cells) {
        return comp_.constants().intern(std::move(memory), target);
    }
    if (const auto block{comp_.alloc_of(memory)}; block && block->heap && !block->type) {
        return type_heap_block(memory, *block, target, src);
    }

    const auto& pointee{*types::pointee_of(target)};
    auto        at{named_place(memory)};
    memory.is_recast = false;
    if (at && pointee.get_kind() != types::type_kind::OPAQUE) {
        const auto names_pointee{
            [&] { return types::is_same_unqualified(type_of(operand{*at}), pointee); }};

        // An array and its first element share an address, so either names the other
        auto outer{*at};
        while (!names_pointee()) {
            const auto arr{type_of(operand{*at}).get_data().as_opt<types::array>()};
            if (!arr || arr->len == 0) { break; }
            at->path.emplace_back<comptime_step>({.index = 0, .type = &arr->underlying});
        }
        while (!names_pointee() && !outer.path.empty() && outer.path.back().index == 0) {
            outer.path.pop_back();
            if (!type_of(operand{outer}).get_data().is<types::array>()) { break; }
            at = outer;
        }

        memory.is_recast = !names_pointee();
        if (!memory.is_recast) {
            memory.path.clear();
            for (const auto& step : at->path) { memory.path.emplace_back(step.index); }
        }
    }

    return comp_.constants().intern(std::move(memory), target);
}

auto analyzer::memory_target(const operand& object, const source& src)
    -> result<stdx::option<comptime_place>> {
    if (const auto p{object.as_opt<comptime_place>()}) {
        if (!types::pointee_of(type_of(object))) { return stdx::none; }
        return TRY(memory_place(load_comptime(*p), src));
    }

    return TRY(memory_place(object, src));
}

auto analyzer::held_address(const operand& object) -> operand {
    const auto p{object.as_opt<comptime_place>()};
    if (!p) { return object; }
    const auto& type{type_of(object)};
    if (!types::pointee_of(type) && type.get_kind() != types::type_kind::SLICE) { return object; }
    return load_comptime(*p);
}

auto analyzer::view_of(const operand& object, const source& src)
    -> result<stdx::option<memory_view>> {
    // Compile-time memory is writable when named directly, else as the view reaching it says
    const auto held{held_address(object)};
    const bool direct{held.is<comptime_place>()};
    const bool writable{direct || !type_of(held).is_constant()};
    const auto array_view{[&](const comptime_place& p,
                              u64                   offset,
                              stdx::option<u64>     len) -> stdx::option<memory_view> {
        auto&      type{type_of(operand{p})};
        const auto arr{type.get_data().as_opt<types::array>()};
        if (!arr || !arr->len.known()) { return stdx::none; }
        return memory_view{.array      = p,
                           .offset     = offset,
                           .len        = len.value_or(*arr->len.known()),
                           .elem       = &arr->underlying,
                           .is_mutable = writable};
    }};

    if (const auto p{held.as_opt<comptime_place>()}) { return array_view(*p, 0, stdx::none); }
    if (auto bytes{heap_bytes{*this}.byte_view_of(held)}) { return bytes; }

    const auto index{comptime_value(held)};
    const auto place{TRY(memory_place(held, src))};
    if (!index || !place) { return stdx::none; }
    const auto& memory{comp_.constants().value_at(*index).data.as<ip::memory_value>()};
    const auto& type{type_of(held)};
    if (type.get_kind() == types::type_kind::SLICE) {
        return array_view(*place, memory.offset, memory.len);
    }

    return array_view(*place, 0, stdx::none);
}

auto analyzer::memory_slice(const memory_view& view, u64 lo, u64 hi) -> ip::index {
    if (view.stride != 0) {
        auto& bytes_type{comp_.ctx().get_slice(
            view.is_mutable ? types::mut::MUTABLE : types::mut::CONSTANT, false, *view.elem)};
        return comp_.constants().intern(
            ip::memory_value{.alloc     = view.array.alloc,
                             .path      = {},
                             .offset    = view.offset + (lo * view.stride),
                             .len       = hi - lo,
                             .serial    = comp_.alloc_at(view.array).serial,
                             .is_recast = false},
            bytes_type);
    }

    auto&            slice_type{comp_.ctx().get_slice(
        view.is_mutable ? types::mut::MUTABLE : types::mut::CONSTANT, false, *view.elem)};
    std::vector<u32> path;
    path.reserve(view.array.path.size());
    for (const auto& step : view.array.path) { path.emplace_back(step.index); }
    return comp_.constants().intern(ip::memory_value{.alloc  = view.array.alloc,
                                                     .path   = std::move(path),
                                                     .offset = view.offset + lo,
                                                     .len    = hi - lo,
                                                     .serial = comp_.alloc_at(view.array).serial},
                                    slice_type);
}

auto analyzer::slice_from(ip::index ptr, u64 len, types::type& slice_type, const source& src)
    -> result<ip::index> {
    auto&      pool{comp_.constants()};
    const auto past_end{[&](u64 available) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            fmt::format("A compile-time slice of {} elements runs past the {} its "
                                        "pointer reaches",
                                        len,
                                        available));
    }};

    if (known_is<ip::nullptr_value>(pool, ptr)) {
        return comp_.report(
            u_, src, sema::error::COMPTIME_EVALUATION_FAILED, "A slice's pointer can't be null");
    }

    if (const auto memory{known_as<ip::memory_value>(pool, ptr)}) {
        heap_bytes{*this}.as_byte_block(*memory);

        // Recast memory has no elements of this type, so its slice only carries the address
        if (memory->is_recast) {
            auto raw{*memory};
            raw.len = len;
            return pool.intern(std::move(raw), slice_type);
        }

        const auto view{TRY(pointed_view(operand{ptr}, src))};
        if (view) {
            if (len > view->len) { return past_end(view->len); }
            return pool.intern(ip::value_data{pool.value_at(memory_slice(*view, 0, len)).data},
                               slice_type);
        }
        if (len > 1) { return past_end(1); }
        if (len == 1) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                "A compile-time slice views an array's elements, so it can't be "
                                "made of a single value");
        }
    }

    if (len == 0) { return pool.intern(ip::aggregate_value{}, slice_type); }

    // A constant's elements are copied out, as nothing writes through their address
    const auto address{known_as<ip::address_value>(pool, ptr)};
    if (!address || address->pointee.empty()) { return comp_.needs_runtime(u_, src); }
    if (len > address->pointee.size()) { return past_end(address->pointee.size()); }
    const std::vector<stdx::option<ip::index>> elements{
        address->pointee.begin(), address->pointee.begin() + static_cast<isize>(len)};
    return pool.intern(ip::aggregate_value{elements}, slice_type);
}

auto analyzer::with_length(ip::index slice, ip::index len, const source& src) -> result<ip::index> {
    auto&      pool{comp_.constants()};
    const auto count{int_of(pool, len)};
    const auto small{count ? count->to_u128() : stdx::none};
    if (!small || *small > std::numeric_limits<u64>::max()) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "A slice's length must be known, not undefined");
    }

    auto& slice_type{type_of(operand{slice})};
    if (known_is<ip::undefined_value>(pool, slice)) { return comp_.needs_runtime(u_, src); }

    // A view is measured against the whole array, which a shorter slice may grow back into
    if (const auto memory{known_as<ip::memory_value>(pool, slice)}) {
        // A byte-addressed block holds as many elements as fit before its end
        if (const auto view{heap_bytes{*this}.byte_view(*memory, slice_type)}) {
            const auto block_len{comp_.alloc_at(view->array).heap->len};
            if (*small > (block_len - view->offset) / view->stride) {
                return comp_.report(u_,
                                    src,
                                    sema::error::COMPTIME_EVALUATION_FAILED,
                                    fmt::format("A compile-time slice can't hold {} elements, as "
                                                "its memory ends after {}",
                                                *small,
                                                (block_len - view->offset) / view->stride));
            }
            auto resized{*memory};
            resized.len = static_cast<u64>(*small);
            return pool.intern(std::move(resized), slice_type);
        }

        const auto at{memory->is_recast ? stdx::none : TRY(memory_place(operand{slice}, src))};
        const auto arr{at ? type_of(operand{*at}).get_data().as_opt<types::array>() : stdx::none};
        const auto room{arr ? TRY(known_length(arr->len)) - memory->offset : u64{0}};
        if (arr && *small > room) {
            return comp_.report(u_,
                                src,
                                sema::error::COMPTIME_EVALUATION_FAILED,
                                fmt::format("A compile-time slice can't hold {} elements, as its "
                                            "memory ends after {}",
                                            *small,
                                            room));
        }

        auto resized{*memory};
        resized.len = static_cast<u64>(*small);
        return pool.intern(std::move(resized), slice_type);
    }

    const auto ptr{TRY(comptime_field(slice, "ptr", src))};
    return slice_from(TRY(require_comptime(ptr, src)), static_cast<u64>(*small), slice_type, src);
}

auto analyzer::pointed_view(const operand& held, const source& src)
    -> result<stdx::option<memory_view>> {
    if (auto bytes{heap_bytes{*this}.byte_view_of(held)}) { return bytes; }
    const auto at{TRY(memory_place(held, src))};
    if (!at || at->path.empty()) { return stdx::none; }
    auto parent{*at};
    parent.path.pop_back();
    auto view{TRY(view_of(operand{parent}, src))};
    if (!view) { return stdx::none; }
    view->offset = at->path.back().index;
    view->len    = view->len - view->offset;
    return view;
}

auto analyzer::memory_element(const operand& object, ref index_ref, const source& src)
    -> result<stdx::option<comptime_place>> {
    const auto  held{held_address(object)};
    const auto& type{type_of(held)};
    const bool  slice{type.get_kind() == types::type_kind::SLICE};
    const auto  pointee{types::pointee_of(type)};
    const bool  element_pointer{type.get_kind() == types::type_kind::POINTER && pointee};
    if (!slice && !element_pointer) { return stdx::option<comptime_place>{}; }

    // A slice indexes the array it views, an element pointer the elements around it
    const auto view{slice ? TRY(view_of(held, src)) : TRY(pointed_view(held, src))};
    if (!view) { return stdx::option<comptime_place>{}; }

    const auto at{comptime_value(TRY(resolve_value(index_ref, src)))};
    const auto number{at ? int_of(comp_.constants(), *at) : stdx::none};
    const auto small{number ? number->to_i128() : stdx::none};
    if (!small) { return comp_.needs_runtime(u_, src); }
    // A pointer reaches back to the start of what it points into, a slice only its own items
    const auto unit{std::max<u64>(view->stride, 1)};
    const auto first{element_pointer ? static_cast<i128>(view->offset / unit) : i128{0}};
    if (*small < -first || *small >= static_cast<i128>(view->len)) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            std::string{gir::checks::INDEX_OUT_OF_BOUNDS});
    }

    auto from{*view};
    if (*small < 0) { from.offset -= static_cast<u64>(-*small) * unit; }
    auto element{heap_bytes{*this}.view_element(from, *small < 0 ? 0 : static_cast<u64>(*small))};
    return stdx::option<comptime_place>{std::move(element)};
}

auto analyzer::memory_field(const operand& object, std::string_view name, const source& src)
    -> result<stdx::option<operand>> {
    if (name != "len" && name != "ptr") { return stdx::none; }
    const auto held{held_address(object)};

    // A slice of recast memory still has its length and address
    const auto known{comptime_value(held)};
    if (const auto memory{known && !comp_.constants().is_type(*known)
                              ? known_as<ip::memory_value>(comp_.constants(), *known)
                              : stdx::none};
        memory && memory->is_recast && type_of(held).get_kind() == types::type_kind::SLICE) {
        if (name == "len") {
            return operand{comp_.constants().intern(memory->len, builtin(types::type_kind::USIZE))};
        }

        auto& slice_type{type_of(held)};
        auto  bare{*memory};
        bare.len = 0;
        return operand{
            comp_.constants().intern(std::move(bare),
                                     comp_.ctx().get_slot_pointer(slice_type.get_key().get_mut(),
                                                                  *element_type_of(slice_type)))};
    }

    if (!held.is<comptime_place>() && !TRY(memory_place(held, src))) { return stdx::none; }
    const auto view{TRY(view_of(held, src))};
    if (!view) { return stdx::none; }
    if (name == "len") {
        return operand{comp_.constants().intern(view->len, builtin(types::type_kind::USIZE))};
    }

    const auto first{heap_bytes{*this}.view_element(*view, 0)};
    auto&      ptr_type{comp_.ctx().get_slot_pointer(
        view->is_mutable ? types::mut::MUTABLE : types::mut::CONSTANT, *view->elem)};
    return operand{memory_address(first, ptr_type)};
}

auto analyzer::comptime_destination(const operand& target, const source& src)
    -> result<stdx::option<comptime_place>> {
    // Assigning to a reference writes what it refers to
    const auto through{[&](const operand& held) -> result<stdx::option<comptime_place>> {
        if (type_of(held).get_kind() != types::type_kind::REFERENCE) { return stdx::none; }
        return TRY(memory_place(held, src));
    }};

    if (const auto p{target.as_opt<comptime_place>()}) {
        if (auto referent{TRY(through(load_comptime(*p)))}) { return referent; }
        return *p;
    }

    return through(target);
}

auto analyzer::with_element(stdx::option<ip::index>        current,
                            types::type&                   type,
                            gsl::span<const comptime_step> path,
                            ip::index                      value,
                            const source&                  src) -> result<ip::index> {
    if (path.empty()) { return value; }
    auto& pool{comp_.constants()};

    // Storing a union's field makes it the active one
    if (const auto ut{type.get_data().as_opt<types::union_t>()}) {
        const auto& step{path.front()};
        ASSERT(step.index < ut->field_names.size(), "a union's path step names one of its fields");

        const std::string       name{ut->field_names[step.index]};
        stdx::option<ip::index> held;
        if (current) {
            const auto un{known_as<ip::union_value>(pool, *current)};
            if (un && un->active_field == name && !un->payload.empty()) {
                held = un->payload.front();
            }
        }

        const auto inner{TRY(with_element(held, *step.type, path.subspan(1), value, src))};
        std::vector<ip::index> payload;
        if (step.type->get_kind() != types::type_kind::VOID_) { payload.emplace_back(inner); }
        return pool.intern(ip::union_value{.active_field = name, .payload = std::move(payload)},
                           type);
    }

    if (type.get_kind() == types::type_kind::SLICE) {
        if (!current) { return comp_.needs_runtime(u_, src); }
        return with_length(*current, value, src);
    }

    // Each element's type, from the array or struct holding them
    std::vector<stdx::option<types::type&>> types;
    if (const auto arr{type.get_data().as_opt<types::array>()}) {
        types.assign(TRY(known_length(arr->len)), arr->underlying);
    } else if (const auto vec{type.get_data().as_opt<types::vector>()}) {
        types.assign(TRY(known_length(vec->len)), vec->underlying);
    } else if (const auto st{type.get_data().as_opt<types::struct_t>()}) {
        types.assign(st->fields.begin(), st->fields.end());
    } else {
        UNREACHABLE("a compile-time path steps only into arrays, vectors, structs and unions");
    }

    // What the value held, an element nothing has written being undefined
    std::vector<stdx::option<ip::index>> elements(types.size());
    if (current) {
        const auto data{pool.value_at(*current).data};
        if (const auto agg{data.as_opt<ip::aggregate_value>()};
            agg && agg->elements.size() == types.size()) {
            elements = agg->elements;
        } else if (const auto text{data.as_opt<std::string>()};
                   text && text->size() >= types.size()) {
            for (usize i{0}; i < types.size(); ++i) {
                const auto byte{static_cast<u8>((*text)[i])};
                elements[i] = intern_int(pool, big_int{static_cast<u128>(byte)}, *types[i]);
            }
        }
    }

    for (usize i{0}; i < types.size(); ++i) {
        if (!elements[i] && types[i]) {
            elements[i] = pool.intern(ip::undefined_value{}, *types[i]);
        }
    }

    const auto& step{path.front()};
    elements[step.index] =
        TRY(with_element(elements[step.index], *step.type, path.subspan(1), value, src));
    return pool.intern(ip::aggregate_value{std::move(elements)}, type);
}

auto analyzer::pointee_elem_place(const comptime_place& p,
                                  const operand&        through,
                                  ref                   index_ref,
                                  const source&         src) -> result<operand> {
    // A raw pointer to one value reaches only that value, at index zero
    const bool  raw{type_of(through).get_kind() == types::type_kind::POINTER};
    const auto& pointee{type_of(operand{p})};
    if (!raw && (pointee.get_kind() == types::type_kind::ARRAY || types::is_vector(pointee))) {
        return comptime_elem_place(p, index_ref, src);
    }
    // A reference to a slice indexes the slice
    if (!raw && pointee.get_kind() == types::type_kind::SLICE) {
        if (const auto element{TRY(memory_element(load_comptime(p), index_ref, src))}) {
            return operand{*element};
        }
    }

    const auto at{comptime_value(TRY(resolve_value(index_ref, src)))};
    const auto index{at ? int_of(comp_.constants(), *at) : stdx::none};
    if (!index) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE,
                            std::string{ASSIGN_NOT_FOLDABLE});
    }
    if (!index->is_zero()) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            std::string{gir::checks::INDEX_OUT_OF_BOUNDS});
    }
    return operand{p};
}

auto analyzer::comptime_elem_place(const comptime_place& p, ref index_ref, const source& src)
    -> result<operand> {
    const auto  index{TRY(resolve_value(index_ref, src))};
    const auto& index_type{type_of(index)};
    if (index_type.is_poison()) { return stdx::err{stop::POISON}; }
    if (!types::is_integer(index_type.get_kind()) &&
        index_type.get_kind() != types::type_kind::COMPTIME_INT) {
        const auto quiet{without_origin_hint()};
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("An index must be an integer; found '{}'",
                                        comp_.ctx().type_display_name(index_type)));
    }
    const auto at{comptime_value(index)};
    auto&      container{type_of(operand{p})};
    const auto arr{container.get_data().as_opt<types::array>()};
    const auto vec{container.get_data().as_opt<types::vector>()};
    const auto small{
        at ? int_of(comp_.constants(), *at).and_then([](const big_int& b) { return b.to_i128(); })
           : stdx::none};
    // A runtime index can't pick which compile-time element a store writes
    if ((arr || vec) && !at) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE,
                            std::string{ASSIGN_NOT_FOLDABLE});
    }
    if (!arr && !vec) { return stdx::err{iteration{*this}.unsliceable(container, src).error()}; }
    if (!small) {
        return comp_.report(u_, src, sema::error::COMPTIME_EVALUATION_FAILED, "index is undefined");
    }

    // A vector's lanes are its elements
    const u64 len{TRY(known_length(arr ? arr->len : vec->len))};
    auto&     elem{arr ? arr->underlying : vec->underlying};
    if (*small < 0 || *small >= static_cast<i128>(len)) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            std::string{gir::checks::INDEX_OUT_OF_BOUNDS});
    }

    auto inner{p};
    inner.path.emplace_back(comptime_step{static_cast<u32>(*small), &elem});
    return operand{std::move(inner)};
}

auto analyzer::comptime_read_place(ref r, const source& src)
    -> result<stdx::option<comptime_place>> {
    const auto inst{as_inst(r)};
    const auto t{inst ? stdx::option<tag>{mod().tag_of(*inst)} : stdx::none};
    if (t != tag::elem_val && t != tag::field_val) {
        const auto held{TRY(resolve(t == tag::load ? mod().data_of(*inst).un.operand : r, src))};
        return held.as_opt<comptime_place>().transform([](const auto& p) { return p; });
    }

    if (t == tag::elem_val) {
        const auto& d{mod().data_of(*inst)};
        const auto  base{TRY(comptime_read_place(d.bin.lhs, src))};
        if (!base || !type_of(operand{*base}).get_data().is<types::array>()) {
            return stdx::option<comptime_place>{};
        }
        const auto element{TRY(comptime_elem_place(*base, d.bin.rhs, src))};
        return element.as_opt<comptime_place>().transform([](const auto& p) { return p; });
    }

    auto       rec{record(*inst)};
    const auto base{TRY(comptime_read_place(*rec.ref_field(), src))};
    if (!base || !type_of(operand{*base}).get_data().is<types::struct_t>()) {
        return stdx::option<comptime_place>{};
    }
    const auto field{TRY(comptime_field_place(*base, rec.str_field(), src))};
    return field.as_opt<comptime_place>().transform([](const auto& p) { return p; });
}

auto analyzer::comptime_field_place(const comptime_place& p,
                                    std::string_view      name,
                                    const source&         src) -> result<operand> {
    auto& container{type_of(operand{p})};

    // A stored slice's `len` and `ptr` are part of its value, read from what the memory holds
    if (container.get_kind() == types::type_kind::SLICE) {
        const auto held{load_comptime(p)};
        if (const auto field{TRY(memory_field(held, name, src))}) { return *field; }
        if (const auto known{comptime_value(held)}) { return comptime_field(*known, name, src); }
    }

    TRY(comp_.require_fields(u_, src, container));
    if (const auto ut{container.get_data().as_opt<types::union_t>()}) {
        const auto index{TRY(field_index(container, name, src))};
        auto       inner{p};
        inner.path.emplace_back(comptime_step{static_cast<u32>(index), &ut->type_at(index)});
        return operand{std::move(inner)};
    }

    const auto st{container.get_data().as_opt<types::struct_t>()};
    if (!st) { return no_field(container, name, src); }
    const auto index{TRY(field_index(container, name, src))};
    const auto field{st->fields[index]};
    ASSERT(field, "a struct with known fields has each field's type");

    auto inner{p};
    inner.path.emplace_back(comptime_step{static_cast<u32>(index), &*field});
    inner.read_only = p.read_only && !st->is_field_mutable(index);
    return operand{std::move(inner)};
}

auto analyzer::name_variable(const operand& bound, std::string_view name, const source& src)
    -> void {
    if (!gir_fn_ || is_comptime() || name.empty() || name == "_") { return; }
    const auto at{comp_.location_of(u_, src).one_based()};
    const auto described{[&](types::type& type, bool is_address) {
        return gir::function::variable{.name       = std::string{name},
                                       .type       = type,
                                       .line       = static_cast<u32>(at.line),
                                       .column     = static_cast<u32>(at.column),
                                       .is_address = is_address,
                                       .scope      = builder_.get_scope()};
    }};

    // A slot is described by its address, and a value never stored by the value itself
    const auto slot{bound.as_opt<slot_value>()};
    const auto held{slot ? stdx::option<const gir::value&>{slot->address}
                         : bound.as_opt<gir::value>()};
    const auto local{held ? held->data.as_opt<gir::local_id>() : stdx::none};
    if (local) {
        const auto type{slot ? stdx::option<types::type&>{*slot->type} : held->type};
        if (type) { gir_fn_->name_variable(*local, described(*type, static_cast<bool>(slot))); }
        return;
    }

    // A known scalar has no local, so it is described as its value from where it is bound
    const auto known{slot ? stdx::none : comptime_value(bound)};
    if (!known) { return; }
    gsl::not_null<types::type*> type{&type_of(bound)};
    if (types::is_comptime_numeric(type->get_kind())) {
        type = &comp_.ctx().default_concrete(*type);
    }
    const auto kind{type->get_kind()};
    if (!types::is_numeric(kind) && kind != types::type_kind::BOOL &&
        kind != types::type_kind::ENUM) {
        return;
    }
    const auto& here{*builder_.get_segment()};
    gir_fn_->name_constant({.var     = described(*type, false),
                            .value   = *known,
                            .segment = here.get_id(),
                            .after   = here.get_instructions().size()});
}

auto analyzer::name_local_generic(const operand& value, std::string_view name) -> void {
    const auto generic{value.as_opt<generic_ref>().transform(
        [](const generic_ref& g) -> generic_fn& { return *g.fn; })};
    const auto local{generic ? generic : comp_.closure_generic(type_of(value))};
    if (local && local->local_name.empty()) { local->local_name = comp_.lasting_name(name); }
}

auto analyzer::analyze_let_value(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  name{rec.str_field()};
    const auto  type_ref{written_type_of(rec.ref_field())};
    const auto  init_ref{*rec.ref_field()};
    const auto  alignment{TRY(local_alignment(rec.body_field()))};
    TRY(reject_unlabeled_loop(init_ref, src));
    auto init{TRY(resolve_value(init_ref, src))};
    name_local_generic(init, name);

    // A pack bound to a name is the tuple of its values
    if (const auto pack{init.as_opt<pack_ref>()}; pack && !type_ref) {
        init = TRY(initializers{*this}.pack_tuple(*pack, src));
        if (!is_comptime()) { TRY(type_checks{*this}.reject_type_holding(type_of(init), src)); }
    }

    // A method its result type picks has nothing to pick it with in an untyped binding
    const auto by_payload{init.as_opt<implicit_unwrap>()};
    const auto by_result{init.as_opt<implicit_call>()};
    if (const auto call{by_result    ? stdx::option<inst_id>{by_result->inst}
                        : by_payload ? stdx::option<inst_id>{by_payload->call}
                                     : stdx::none};
        call && !type_ref && mod().tag_of(*call) == tag::field_call) {
        return comp_.report(u_,
                            src_of(*call),
                            sema::error::TYPE_MISMATCH,
                            "This method comes from an impl its result type picks, so the "
                            "binding needs a type");
    }

    // Branches that left their types out have none to take from an untyped binding
    if (!type_ref && init.is<merge_ref>()) { init = TRY(settled(init, src, as_inst(init_ref))); }

    // A runtime choice between untyped integers is stored in their default type
    if (const auto m{init.as_opt<merge_ref>()}; m && !type_ref && !is_comptime()) {
        const auto& stored_as{
            comp_.ctx().default_concrete(builtin(types::type_kind::COMPTIME_INT))};
        for (const auto& arrival : merges_[m->index].arrivals) {
            const auto known{comptime_value(arrival.value)};
            const auto value{known ? int_of(comp_.constants(), *known) : stdx::none};
            if (value && type_of(arrival.value).get_kind() == types::type_kind::COMPTIME_INT &&
                !types::comptime_int_fits(*value, stored_as, comp_.ptr_bits())) {
                return comp_.report(
                    u_,
                    arrival.src,
                    sema::error::LITERAL_OUT_OF_RANGE,
                    fmt::format("integer value {} is out of range for '{}', the type an untyped "
                                "integer chosen at runtime is stored as; give it a type",
                                value->to_string(),
                                comp_.ctx().type_display_name(stored_as)));
            }
        }
    }

    // A binding of a range capture holds its counter's type, which converts no further
    if (const auto slot{init.as_opt<slot_value>()}; slot && slot->range && !type_ref) {
        TRY(require_runtime(src));
        init = operand{
            load(place{.address = slot->address, .pointee = slot->type, .is_mutable = false})};
    }

    // A `let` of `&f` names the function, like a `let` of `f`
    if (const auto init_inst{as_inst(init_ref)};
        init_inst && mod().tag_of(*init_inst) == tag::ref_of && init.is<gir::value>()) {
        record_reader ref_rec{record(*init_inst)};
        const auto    target{TRY(resolve(*ref_rec.ref_field(), src))};
        if (target.is<function_ref>()) { init = target; }
    }

    // An immutable `let` of a known address's number holds that number
    if (const auto init_inst{as_inst(init_ref)};
        !is_comptime() && init_inst && mod().tag_of(*init_inst) == tag::builtin &&
        static_cast<syntax::builtin_t>(record(*init_inst).u32_field()) ==
            syntax::builtin_t::INT_FROM_PTR) {
        const auto before{comp_.speculate()};
        const auto folded{[&] {
            const auto scope{comptime_scope()};
            return analyze_inst(*init_inst);
        }()};
        const auto known{folded ? comptime_value(*folded) : stdx::none};
        if (known) {
            init = operand{*known};
        } else {
            comp_.abandon(before);
        }
    }
    // An immutable binding of a function names it, so calls through it stay direct
    if (const auto fn{init.as_opt<function_ref>()}) {
        if (!type_ref || callables{*this}.names_function(*fn, *TRY(resolve_type(*type_ref, src)))) {
            return init;
        }
    }

    if (const auto index{comptime_value(init)}; index && comp_.constants().is_type(*index)) {
        // A type a pattern takes apart is bound by no name of the program's
        if (!type_ref && name.starts_with(ast::DESTRUCTURED_PREFIX)) { return init; }
        return comp_.report(u_,
                            src,
                            sema::error::MUTABLE_TYPE_BINDING,
                            std::string{messages::MUTABLE_TYPE_BINDING});
    }
    if (!type_ref) { TRY(reject_untyped_undefined(init, src)); }

    // A range with no type takes its bounds' type, and a list of values is a tuple of them
    if (const auto literal{init.as_opt<anon_init>()};
        !type_ref && literal &&
        (mod().tag_of(literal->inst) == tag::range || is_aggregate_literal(init))) {
        init = TRY(concrete(init, src));
        if (!is_comptime()) { TRY(type_checks{*this}.reject_type_holding(type_of(init), src)); }
    }

    // A branch whose every arm is an enum literal is one too
    const bool literal_arms{[&] {
        const auto m{init.as_opt<merge_ref>()};
        return m && !merges_[m->index].arrivals.empty() &&
               std::ranges::all_of(merges_[m->index].arrivals,
                                   [](const incoming& a) { return a.value.is<enum_literal>(); });
    }()};
    if (!type_ref && (init.is<enum_literal>() || literal_arms)) {
        return comp_.report(
            u_,
            src,
            sema::error::MUTABLE_TYPE_BINDING,
            "an enum literal only exists at compile time, so it cannot be stored in "
            "a 'let' or 'let mut' binding; give the binding an enum type (`let x: "
            "E = .name;`) or use 'const' instead");
    }

    if (!type_ref && init.is<slice_literal>()) { return stdx::err{concrete(init, src).error()}; }

    auto                       value{init};
    stdx::option<types::type&> declared;
    if (type_ref) {
        auto& written{*TRY(resolve_type(*type_ref, src))};
        declared.emplace(*TRY(bound_type(written, init, src)));
        TRY(type_checks{*this}.check_storable(*declared, src));
        value = TRY(coerce_to(
            init,
            *declared,
            src,
            {.what = use_site::kind::STORE, .from = init_ref, .computes_in_target = true}));
        TRY(drops{*this}.check_lent_closure(init_ref, *declared, src));

        // A type only compile time has binds its value, as a `const` would
        if (types::only_at_comptime(*declared)) {
            return operand{TRY(require_comptime(value, src))};
        }
    } else if (init.is<cast_ref>()) {
        // An untyped binding gives a one-argument cast no target to take
        value = TRY(concrete(init, src));
    }

    if (is_comptime()) {
        // A part taken out of a tuple is still in the tuple's memory, which its taking empties
        if (const auto part{value.as_opt<comptime_place>()};
            part && TRY(drops{*this}.needed(type_of(value)))) {
            const auto at{*part};
            value = load_comptime(at);
        }
        // A value with a `mut` field is written where it is bound, so it gets memory of its own
        const auto known{comptime_value(value)};
        const bool own_memory{known && !comp_.constants().is_type(*known) &&
                              (TRY(comp_.holds_mutable_field(u_, src, type_of(value))) ||
                               TRY(drops{*this}.needed(type_of(value))))};
        if (own_memory) {
            auto bound{comp_.new_alloc({.type                = type_of(value),
                                        .contents            = {.whole = *known, .parts = {}},
                                        .frame               = frame_,
                                        .runtime_depth       = absolute_runtime_depth(),
                                        .keeps_comptime_type = false})};
            bound.read_only = true;
            return operand{std::move(bound)};
        }
        return value;
    }
    if (types::is_vector(type_of(value))) {
        TRY(require_runtime(src));

        // A known vector is built where it is bound
        const auto known{comptime_value(value)};
        if (known && !alignment && !known_is<ip::undefined_value>(comp_.constants(), *known)) {
            return vectors{*this}.bind_known_vector(*known, src);
        }
    }

    // A reference binding keeps one address for every use
    auto& type{declared && types::is_structural(declared->get_kind()) ? *declared : type_of(value)};
    const bool place_reference{[&] {
        const auto init_inst{as_inst(init_ref)};
        if (!init_inst || mod().tag_of(*init_inst) != tag::ref_of ||
            type.get_kind() != types::type_kind::REFERENCE) {
            return false;
        }

        // Only `&mut x` of a scalar `let mut` folds to an address that is stored
        auto       ref_rec{record(*init_inst)};
        const auto target{as_inst(*ref_rec.ref_field())};
        const auto bits{ref_rec.u32_field()};
        const auto pointee{types::pointee_of(type)};
        return (bits & flags::MUT) != 0 && (bits & flags::POLY) == 0 && target &&
               mod().tag_of(*target) == tag::alloc_mut && pointee &&
               (types::is_numeric(pointee->get_kind()) ||
                pointee->get_kind() == types::type_kind::BOOL ||
                pointee->get_kind() == types::type_kind::ENUM);
    }()};

    // An aggregate binding keeps one address for every use as does an aligned one
    if (!alignment &&
        ((!types::is_structural(type.get_kind()) && !type.is_generic_value() && !place_reference) ||
         value.is<merge_ref>())) {
        name_variable(value, name, src);
        return value;
    }

    // An `undefined` initializer leaves the fresh slot as it is
    const auto slot{builder_.emit_alloca(type, {}, false, alignment)};
    const auto init_index{comptime_value(init)};
    if (!init_index || !known_is<ip::undefined_value>(comp_.constants(), *init_index)) {
        builder_.emit_store(slot, TRY(as_runtime(value, src))).is_initializer = true;
    }

    // An immutable binding of a known value reads as that value at compile time
    const bool undefined_init{
        (init_index && known_is<ip::undefined_value>(comp_.constants(), *init_index)) ||
        TRY(comp_.holds_mutable_field(u_, src, type))}; // mutable fields are an exception
    name_variable(slot_value{.address = gir::value{slot, type}, .type = &type}, name, src);
    // A closure's environment is a body's `&mut self`, so its binding is always writable
    return slot_value{.address    = gir::value{slot, type},
                      .type       = &type,
                      .is_mutable = type.get_kind() == types::type_kind::CLOSURE,
                      .known = undefined_init || alignment ? stdx::none : comptime_value(value),
                      .global_value = init.is<global_const>(),
                      .built = undefined_init || alignment ? stdx::none : built_value(value)};
}

auto analyzer::analyze_const_local(inst_id inst) -> result<operand> {
    auto        rec{record(inst)};
    const auto& src{src_of(inst)};
    const auto  name{rec.str_field()};
    const auto  type_ref{written_type_of(rec.ref_field())};
    const auto  body{rec.body_field()};
    if (TRY(local_alignment(rec.body_field()))) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_ATTRIBUTE,
                            "A local `const` has no storage to align; use `let` for an aligned "
                            "local");
    }
    const auto& init_src{body.empty() ? src : src_of(body.back())};

    // A function literal declares a local function, which a runtime body analyzes like a `let`
    const auto literal{!body.empty() && mod().tag_of(body.back()) == tag::yield
                           ? as_inst(mod().data_of(body.back()).un.operand)
                           : stdx::none};
    if (literal && !type_ref && gir_fn_ && !is_comptime() &&
        (mod().tag_of(*literal) == tag::func || mod().tag_of(*literal) == tag::closure)) {
        const auto out{TRY(analyze_body(body))};
        if (out.yielded) {
            name_local_generic(*out.yielded, name);
            const auto value{out.yielded->as_opt<gir::value>()};
            if (!value || !value->type) { return *out.yielded; }
            auto&      type{*value->type};
            const auto slot{builder_.emit_alloca(type)};
            builder_.emit_store(slot, *value).is_initializer = true;
            return slot_value{.address = gir::value{slot, type}, .type = &type, .is_mutable = true};
        }
    }

    auto value{[&] {
        const auto scope{comptime_scope()};
        const auto outer{std::exchange(folding_local_, inst)};
        const auto outer_frame{std::exchange(folding_frame_, frame_)};
        const auto outer_depth{std::exchange(folding_depth_, running_.size())};
        auto       folded{analyze_body(body)};
        folding_local_ = outer;
        folding_frame_ = outer_frame;
        folding_depth_ = outer_depth;
        return folded;
    }()};
    if (!value && value.error() == stop::RUNTIME) {
        // An initializer that is wrong as well as runtime reports what is wrong with it
        if (gir_fn_ && !is_comptime()) {
            const auto reported{comp_.diagnostic_count()};
            DISCARD(analyze_unemitted(body));
            if (comp_.diagnostic_count() != reported) { return stdx::err{stop::POISON}; }
        }

        return comp_.report_runtime_need(
            u_, init_src, sema::error::COMPTIME_MUT_NOT_FOLDABLE, std::string{CONST_CONSTANT});
    }

    const auto out{TRY(std::move(value))};
    if (jump_ || !out.yielded) {
        jump_.reset();
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_CONTROL_FLOW,
                            "A `const` initializer runs at compile time, so it must produce a "
                            "value rather than return or jump out of the function");
    }

    // A local function is its own name
    auto yielded{*out.yielded};
    name_local_generic(yielded, name);
    if (yielded.is<generic_ref>() && !type_ref) { return yielded; }
    // A function is bound only at its signature, while `^f` coerces to a pointer type like a value
    // A method several impls give is the one of the type declared for it
    if (const auto set{yielded.as_opt<method_set>()}; set && type_ref) {
        const auto& declared{*TRY(resolve_type(*type_ref, src))};
        if (const auto signature{declared.get_data().as_opt<types::function>()}) {
            yielded = TRY(method_sets{*this}.pick_as(*set, *signature, src));
        }
    }

    if (const auto fn{yielded.as_opt<function_ref>()}) {
        if (!type_ref || callables{*this}.names_function(*fn, *TRY(resolve_type(*type_ref, src)))) {
            return yielded;
        }
        const auto& declared{*TRY(resolve_type(*type_ref, src))};
        if (declared.get_kind() != types::type_kind::POINTER) {
            const auto reason{types::cast_rejection_reason(
                *fn->fn->type, declared, comp_.ptr_bits(), comp_.ctx().user_type_names)};
            return comp_.report(
                u_,
                src,
                sema::error::TYPE_MISMATCH,
                fmt::format("A local function's type is its signature '{}', not '{}'{}",
                            comp_.ctx().type_display_name(*fn->fn->type),
                            comp_.ctx().type_display_name(declared),
                            reason ? fmt::format(" ({})", *reason) : std::string{}));
        }
    }

    // An untyped literal takes the declared type before it can be known
    if (type_ref && is_untyped_literal(yielded)) {
        auto& written{*TRY(resolve_type(*type_ref, src))};
        auto& type{*TRY(bound_type(written, yielded, init_src))};
        TRY(type_checks{*this}.reject_pattern(type, src));
        const auto scope{comptime_scope()};
        auto       typed{coerce_to(yielded, type, init_src, {.what = use_site::kind::STORE})};
        if (!typed && typed.error() == stop::RUNTIME) {
            return comp_.report_runtime_need(
                u_, init_src, sema::error::COMPTIME_MUT_NOT_FOLDABLE, std::string{CONST_CONSTANT});
        }

        yielded = TRY(std::move(typed));
    } else if (const auto range{yielded.as_opt<anon_init>()};
               yielded.is<cast_ref>() || yielded.is<slice_literal>() ||
               (range && mod().tag_of(range->inst) == tag::range) ||
               is_aggregate_literal(yielded) || yielded.is<pack_ref>()) {
        const auto scope{comptime_scope()};
        auto       typed{concrete(yielded, init_src)};
        if (!typed && typed.error() == stop::RUNTIME) {
            return comp_.report_runtime_need(
                u_, init_src, sema::error::COMPTIME_MUT_NOT_FOLDABLE, std::string{CONST_CONSTANT});
        }
        yielded = TRY(std::move(typed));
    }

    // An untyped `.name` stays a literal, typed by where it is used
    if (!type_ref && yielded.is<enum_literal>()) { return yielded; }

    // A `comptime let mut` is read for the value it holds now
    if (const auto memory{yielded.as_opt<comptime_place>()}) { yielded = load_comptime(*memory); }

    // The declared type applies first, so `^f` becomes a known function pointer
    if (type_ref) {
        auto& written{*TRY(resolve_type(*type_ref, src))};
        auto& type{*TRY(bound_type(written, yielded, init_src))};
        TRY(type_checks{*this}.reject_pattern(type, src));
        const auto yield_ref{!body.empty() && mod().tag_of(body.back()) == tag::yield
                                 ? stdx::option<ref>{mod().data_of(body.back()).un.operand}
                                 : stdx::none};
        const auto scope{comptime_scope()};
        auto       typed{
            coerce_to(yielded, type, init_src, {.what = use_site::kind::STORE, .from = yield_ref})};
        if (!typed && typed.error() == stop::RUNTIME) {
            return comp_.report_runtime_need(
                u_, init_src, sema::error::COMPTIME_MUT_NOT_FOLDABLE, std::string{CONST_CONSTANT});
        }
        yielded = TRY(std::move(typed));
    }

    // A module is known, though it is no value
    if (yielded.is<module_ref>() && !type_ref) { return yielded; }

    const auto known{comptime_value(yielded)};
    if (!known) {
        return comp_.report(
            u_, init_src, sema::error::COMPTIME_MUT_NOT_FOLDABLE, std::string{CONST_CONSTANT});
    }

    // A `mut` field changes at runtime, which a value folded wherever it is read can't
    if (!comp_.constants().is_type(*known) &&
        TRY(comp_.holds_mutable_field(u_, src, type_of(yielded)))) {
        return comp_.report(u_,
                            src,
                            sema::error::CONST_HOLDS_MUTABLE_FIELD,
                            fmt::format("A `const` can't be a '{}', which holds a `mut` field and "
                                        "so changes at runtime; declare it `let`",
                                        comp_.ctx().type_display_name(type_of(yielded))));
    }

    // A type declared here is named for the local, `Local` rather than `struct`
    if (comp_.constants().is_type(*known) && !body.empty() &&
        mod().tag_of(body.back()) == tag::yield) {
        auto&      type{comp_.constants().type_at(*known)};
        const auto n{comp_.nominal_of(type)};
        if (n && as_inst(mod().data_of(body.back()).un.operand) == n->inst) {
            comp_.name_nominal(type, name);
            TRY(comp_.require_fields(u_, src, type));

            // Its derives are checked here, and those of a call's types where they're used
            if (!n->in_call) { comp::impls{comp_}.check_own_derives(type); }
        }
    }

    // Hover shows a local `const`'s value and a local type's layout, as for a module-level one
    if (comp_.indexing(u_)) {
        if (const auto node{src.as_opt<ast::node_id>()}) {
            lsp_index{*this}.note_value(*node, yielded);
        }
    }

    // A known vector in a runtime body is built where it is declared
    const auto vector_value{comptime_value(yielded)};
    if (vector_value && gir_fn_ && !is_comptime() && types::is_vector(type_of(yielded)) &&
        !known_is<ip::undefined_value>(comp_.constants(), *vector_value)) {
        return vectors{*this}.bind_known_vector(*vector_value, src);
    }

    return yielded;
}

auto analyzer::read_only_capture(ref lhs) -> stdx::option<std::string> {
    auto at{as_inst(lhs)};
    while (at) {
        const auto t{mod().tag_of(*at)};
        if (t != tag::field_ptr && t != tag::elem_ptr) { break; }
        record_reader rec{mod(), mod().data_of(*at).pl.extra};
        at = as_inst(*rec.ref_field());
    }
    if (!at || mod().tag_of(*at) != tag::capture) { return stdx::none; }

    // What a captured pointer, reference or slice reaches is its own to allow or refuse
    const auto held{values_.find(*at)};
    if (held == values_.end()) { return stdx::none; }
    const auto kind{type_of(held->second).get_kind()};
    if (kind == types::type_kind::POINTER || kind == types::type_kind::REFERENCE ||
        kind == types::type_kind::SLICE) {
        return stdx::none;
    }

    const auto node{src_of(*at).as_opt<ast::node_id>()};
    const auto named{node ? u_.source->ast.get_as_opt<ast::identifier_expr>(*node) : stdx::none};
    if (!named) { return stdx::none; }
    if (held->second.is<function_ref>() || comptime_value(held->second)) {
        return fmt::format("'{}' is known at compile time, so the closure has no copy of it to "
                           "change; copy it into a 'let mut' first",
                           named->name);
    }
    return fmt::format("'{0}' is captured {1}, so the closure can't write a part of it; capture "
                       "'mut {0}' to keep a copy the closure can change, or '&mut {0}' to change "
                       "the original",
                       named->name,
                       held->second.is<gir::value>() ? "by copy" : "shared read-only");
}

auto analyzer::read_only_target(ref lhs, const operand& target) -> std::string {
    if (auto captured{read_only_capture(lhs)}) { return std::move(*captured); }

    // Through a pointer or reference, the memory is read-only rather than the binding
    const auto inst{as_inst(lhs)};
    const auto t{inst ? stdx::option<tag>{mod().tag_of(*inst)} : stdx::none};
    if (t == tag::deref) {
        // The dereferenced operand's own type says which it went through
        const auto through{as_inst(mod().data_of(*inst).un.operand)};
        const auto viewed{through ? values_.find(*through) : values_.end()};
        const bool reference{viewed != values_.end() &&
                             type_of(viewed->second).get_kind() == types::type_kind::REFERENCE};
        return reference ? "Cannot assign to constant memory through reference"
                         : "Cannot assign to constant memory through pointer";
    }
    if (t == tag::elem_ptr) {
        return "Cannot assign to an element of a non-mutable array or slice";
    }
    if (const auto p{target.as_opt<place>()}; t == tag::field_ptr && p && p->indirect) {
        return "Cannot assign to a field of constant memory";
    }
    if (type_of(target).get_kind() == types::type_kind::REFERENCE) {
        return "Cannot assign to constant memory through reference";
    }

    return std::string{ASSIGN_CONSTANT};
}

auto analyzer::check_range_copy(inst_id view, ref from_ref, const operand& from, const source& src)
    -> result<void> {
    const auto known_len{[&](stdx::option<inst_id> i) -> stdx::option<u64> {
        const auto found{i ? known_slice_lengths_.find(*i) : known_slice_lengths_.end()};
        if (found == known_slice_lengths_.end()) { return stdx::none; }
        return found->second;
    }};
    const auto unknown{[&](std::string_view direction) {
        return comp_.report(
            u_,
            src,
            sema::error::UNKNOWN_SLICE_LENGTH,
            fmt::format("Cannot copy {} a slice whose length is not known at compile "
                        "time; slice it with constant bounds first (e.g. "
                        "`s[i..][0..n]`)",
                        direction));
    }};

    const auto dest_len{known_len(as_inst(mod().data_of(view).un.operand))};
    if (!dest_len) { return unknown("into"); }
    const auto dest_elem{mem_views_.at(view).elem};

    // An untyped `.{...}` takes the range's element type
    stdx::option<u64>                from_len;
    stdx::option<const types::type&> from_elem;
    if (const auto init{from.as_opt<anon_init>()};
        init && mod().tag_of(init->inst) == tag::init_array) {
        auto items{record(init->inst)};
        items.skip_ref();
        from_len = items.refs_field().size();
    } else if (const auto arr{type_of(from).get_data().as_opt<types::array>()}) {
        from_len  = arr->len.known().transform([](usize len) { return u64{len}; });
        from_elem = arr->underlying;
    } else if (const auto slice{type_of(from).get_data().as_opt<types::slice>()}) {
        from_len  = known_len(as_inst(from_ref));
        from_elem = slice->underlying;
    }

    const auto& ctx{comp_.ctx()};
    if (from_elem && dest_elem && !types::is_same_unqualified(*from_elem, *dest_elem)) {
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            fmt::format("Cannot copy '{}' elements into a slice of '{}'",
                                        ctx.type_display_name(*from_elem),
                                        ctx.type_display_name(*dest_elem)));
    }
    if (!from_len) { return unknown("from"); }
    if (*from_len != *dest_len) {
        return comp_.report(
            u_,
            src,
            sema::error::SLICE_LENGTH_MISMATCH,
            fmt::format("Cannot copy {} elements into a slice of length {}", *from_len, *dest_len));
    }

    return {};
}

auto analyzer::store_target(ref lhs_ref, const source& src) -> result<operand> {
    // `@field(x, name)` lowers as a read, so the field's place is found here
    if (auto field{TRY(field_builtin_place(lhs_ref))}) {
        const auto slot{field->as_opt<place>()};
        if (!slot || !slot->pending) { return std::move(*field); }

        // Writing a union's field makes it the active one, as `x.name = v` does
        builder_.emit_set_union_tag(slot->pending->union_address,
                                    static_cast<u32>(slot->pending->index));
        return operand{settle(*slot)};
    }
    return resolve(lhs_ref, src);
}

auto analyzer::field_builtin_place(ref r) -> result<stdx::option<operand>> {
    const auto call{as_inst(r)};
    if (!call || mod().tag_of(*call) != tag::builtin) { return stdx::option<operand>{}; }
    auto rec{record(*call)};
    if (static_cast<syntax::builtin_t>(rec.u32_field()) != syntax::builtin_t::FIELD) {
        return stdx::option<operand>{};
    }

    // The field is the one named here, where `src` may be a method called on it
    const auto& at{src_of(*call)};
    const auto  args{rec.refs_field()};
    TRY(expect_arity(args, 2, at));
    const auto name{TRY(field_name_of(args[1], at))};
    if (const auto object{as_inst(args[0])}; object && mod().tag_of(*object) == tag::load) {
        const auto held{TRY(resolve(mod().data_of(*object).un.operand, at))};
        if (const auto memory{held.as_opt<comptime_place>()}) {
            return stdx::option<operand>{TRY(comptime_field_place(*memory, name, at))};
        }
    }

    // One that a compile-time call holds, or was given a reference to
    if (is_comptime()) {
        if (const auto memory{TRY(memory_receiver(args[0], at))}) {
            return stdx::option<operand>{TRY(comptime_field_place(*memory, name, at))};
        }
    }

    const auto base{TRY(address_of(args[0], at))};
    return stdx::option<operand>{operand{TRY(field_place(base, name, at))}};
}

auto analyzer::analyze_store(inst_id inst) -> result<operand> {
    const auto& d{mod().data_of(inst)};
    const auto& src{src_of(inst)};
    if (const auto made{as_inst(d.bin.rhs)}; made && assigned_in_place_.contains(*made)) {
        return void_value();
    }

    const auto target{TRY(store_target(d.bin.lhs, src))};

    // `a[i..j] = v` moves the source's elements into the range, whose length matches statically
    if (const auto lhs{as_inst(d.bin.lhs)}; lhs && mod().tag_of(*lhs) == tag::mem_view) {
        const auto viewed{type_held(mod().data_of(*lhs).un.operand)};
        const auto items{viewed ? viewed->get_data().as_opt<types::slice>() : stdx::none};
        if (items && types::is_move_only(comp_.ctx().move_only_types, items->underlying)) {
            return comp_.report(
                u_,
                src,
                sema::error::MOVE_ONLY_COPY,
                fmt::format("Assigning to a range copies its items, and '{}' is move-only; move "
                            "each one in with a loop, or swap them with `std.mem.swap`",
                            comp_.ctx().type_display_name(items->underlying)));
        }
        if (is_comptime()) {
            const auto copied{TRY(resolve_value(d.bin.rhs, src))};
            TRY(comptime_range_copy(target, copied, "a range copy", src));
            return void_value();
        }

        const auto found{mem_views_.find(*lhs)};
        ASSERT(found != mem_views_.end(), "a range a copy writes was viewed with its storage");

        const auto dest{found->second};
        const auto given{TRY(resolve_value(d.bin.rhs, src))};
        TRY(check_range_copy(*lhs, d.bin.rhs, given, src));
        const auto read_from{[&] -> result<gir::value> {
            // An untyped `.{...}` is an array of the range's elements, spilled to be read from
            const auto init{given.as_opt<anon_init>()};
            if (!init || mod().tag_of(init->inst) != tag::init_array || !dest.elem) {
                const auto view{TRY(math{*this}.buffer_view(d.bin.rhs, given, false, src))};
                return view.data;
            }

            auto& ctx{comp_.ctx()};
            auto  items{record(init->inst)};
            items.skip_ref();
            auto& array{
                ctx.get_array(types::mut::CONSTANT, false, items.refs_field().size(), *dest.elem)};
            const auto typed{TRY(coerce_to(given, array, src, {.what = use_site::kind::STORE}))};
            const auto slot{spill(TRY(as_runtime(typed, src)), array, false).address};
            auto&      byte_ptr{ctx.get_pointer(types::mut::MUTABLE, ctx.get_int(8, false))};
            return gir::value{builder_.emit_get_element_ptr(slot, {usize_constant(0)}, byte_ptr),
                              byte_ptr};
        }()};
        const auto from{TRY(read_from)};
        DISCARD(builder_.emit_builtin_call(syntax::builtin_name(syntax::builtin_t::MEMMOVE),
                                           {dest.data, from, *dest.bytes},
                                           builtin(types::type_kind::VOID_)));
        return void_value();
    }

    const auto value{TRY(resolve_value(d.bin.rhs, src))};
    TRY(drops{*this}.check_emptied(inst, value));

    if (const auto comptime_slot{TRY(comptime_destination(target, src))}) {
        // A runtime function's store into comptime memory runs its value at compile time
        auto known{[&] -> result<operand> {
            if (comptime_value(value)) { return value; }
            const auto scope{comptime_scope()};
            return reevaluate(d.bin.rhs, src);
        }()};
        if (!known && known.error() == stop::RUNTIME) {
            return comp_.report_runtime_need(u_,
                                             src,
                                             sema::error::COMPTIME_MUT_ASSIGN_NOT_FOLDABLE,
                                             std::string{ASSIGN_NOT_FOLDABLE});
        }

        if (!known) { return stdx::err{known.error()}; }
        const auto lhs_slot{as_inst(d.bin.lhs)};
        const bool declares{lhs_slot && mod().tag_of(*lhs_slot) == tag::alloc_mut &&
                            same_node(src_of(*lhs_slot), src)};
        if (is_comptime() && !declares) {
            TRY(drops{*this}.replace_known(inst, *comptime_slot, *known));
        }
        TRY(store_comptime(*comptime_slot, *known, src));
        // The store that types an untyped `comptime let mut` is where its name's type is known
        const auto lhs_inst{as_inst(d.bin.lhs)};
        const auto lhs_tag{lhs_inst ? mod().tag_of(*lhs_inst) : tag::load};
        if (comp_.indexing(u_) && comptime_slot->path.empty() &&
            (lhs_tag == tag::alloc_mut || lhs_tag == tag::alloc_comptime)) {
            lsp_index{*this}.note_type(*lhs_inst, *comptime_slot);
        }
        return void_value();
    }

    // A global's address is known at compile time, and what it holds isn't
    if (is_comptime() && gir_fn_ && target.is<global_ref>()) {
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            "A global is written where the program runs, so compile-time code "
                            "can't write it");
    }
    TRY(require_runtime(src));

    // The reference a compound assignment's operator already read its left side through
    const auto compound_read{as_inst(d.bin.rhs).and_then([&](inst_id rhs) {
        const auto known{reference_reads_.find(rhs)};
        if (known == reference_reads_.end()) { return stdx::option<gir::value>{}; }

        // `a += b` lowers its operator at the assignment
        const auto operand_ref{mod().data_of(rhs).bin.lhs};
        const auto operand_inst{as_inst(operand_ref)};
        const bool reads_target{operand_ref == d.bin.lhs ||
                                (operand_inst && mod().tag_of(*operand_inst) == tag::load &&
                                 mod().data_of(*operand_inst).un.operand == d.bin.lhs)};
        const bool compound{reads_target && same_node(src_of(rhs), src)};
        return compound ? stdx::option<gir::value>{known->second} : stdx::option<gir::value>{};
    })};

    // A reference binding written through is spilled to a slot first
    auto through{target};
    if (const auto lhs{as_inst(d.bin.lhs)};
        lhs && is_binding(mod().tag_of(*lhs)) && !target.is<place>() &&
        type_of(target).get_kind() == types::type_kind::REFERENCE) {
        through = compound_read ? *compound_read : load(TRY(address_of(d.bin.lhs, src)));
    }

    auto destination{TRY(store_destination(through, src))};
    TRY(type_checks{*this}.check_sized(
        *destination.pointee, "read or written through a pointer", src));

    // A `let mut` holding a reference has value semantics
    const auto lhs_inst{as_inst(d.bin.lhs)};
    const bool initializes{lhs_inst && mod().tag_of(*lhs_inst) == tag::alloc_mut &&
                           same_node(src_of(*lhs_inst), src)};
    if (!initializes && destination.address.type && !destination.packed && !destination.lane &&
        destination.pointee->get_kind() == types::type_kind::REFERENCE) {
        const auto held{compound_read ? *compound_read : load(destination)};
        destination = TRY(pointer_place(operand{held}, src));
    }

    if (!destination.is_mutable) {
        // A parameter the body made compile-time says why it can't be written
        if (lhs_inst && mod().tag_of(*lhs_inst) == tag::param && fn_) {
            if (const auto reason{inferred_comptime_reason(u_, fn_->func, *lhs_inst)}) {
                return comp_.report(u_,
                                    src,
                                    sema::error::ASSIGNMENT_TO_CONST,
                                    fmt::format("Cannot assign to '{}', which is a `comptime` "
                                                "parameter{}",
                                                record(*lhs_inst).str_field(),
                                                *reason));
            }
        }

        // A `let` written by name is one `mut` away from taking the write
        std::vector<diagnostic_fix> fixes;
        const auto                  node{src.as_opt<ast::node_id>()};
        const auto&                 tree{u_.source->ast};
        const auto written{node ? tree.get_as_opt<ast::assignment_expr>(*node) : stdx::none};
        const auto named{written ? tree.get_as_opt<ast::identifier_expr>(written->lhs)
                                 : stdx::none};
        if (named) {
            if (auto fix{sema::mutable_fix(*u_.source, named->name, tree.location_of(*node))}) {
                fixes.emplace_back(std::move(*fix));
            }
        }
        return comp_.report(u_,
                            src,
                            sema::error::ASSIGNMENT_TO_CONST,
                            read_only_target(d.bin.lhs, target),
                            stdx::none,
                            std::move(fixes));
    }

    if (!destination.address.type) {
        TRY(reject_untyped_undefined(value, src));

        // A type only exists at compile time, so a runtime slot can't hold one
        if (const auto index{comptime_value(value)}; index && comp_.constants().is_type(*index)) {
            return comp_.report(u_,
                                src,
                                sema::error::MUTABLE_TYPE_BINDING,
                                std::string{messages::MUTABLE_TYPE_BINDING});
        }

        // An untyped `let mut` takes its initializer's concrete type, never volatile
        const auto typed{TRY(concrete(value, src))};
        auto&      type{*comp_.ctx().pool.strip_volatile(type_of(typed))};
        destination.address = gir::value{builder_.emit_alloca(type), type};
        destination.pointee = &type;
        values_.insert_or_assign(*as_inst(d.bin.lhs), operand{destination});
        if (comp_.indexing(u_)) {
            lsp_index{*this}.note_type(*as_inst(d.bin.lhs), operand{destination});
        }
    }

    const auto stored{
        TRY(coerce_to(value,
                      *destination.pointee,
                      src,
                      {.what = use_site::kind::STORE, .written = d.bin.rhs, .into = d.bin.lhs}))};
    TRY(drops{*this}.check_lent_closure(d.bin.rhs, *destination.pointee, src));
    if (destination.ranged) {
        TRY(check_excluded(*destination.ranged, stored, *destination.pointee, src));
    }
    if (destination.non_null) {
        if (const auto held{comptime_value(stored)};
            held && known_is<ip::nullptr_value>(comp_.constants(), *held)) {
            return comp_.report(
                u_, src, sema::error::TYPE_MISMATCH, "A slice's pointer is never null");
        }
        TRY(check_not_null(TRY(as_runtime(stored, src)), src));
    }

    // Storing `undefined` writes no value, only a safe build's fill
    const auto known{comptime_value(value)};
    if (!known || !known_is<ip::undefined_value>(comp_.constants(), *known)) {
        const auto runtime{TRY(as_runtime(stored, src))};
        if (!initializes) { TRY(drops{*this}.drop_replaced(inst, destination)); }
        if (destination.packed) {
            packed{*this}.packed_store(destination, runtime);
        } else if (const auto& lane{destination.lane}) {
            auto&            vec_type{*lane->vector.type};
            const gir::value updated{builder_.emit_vector_op(gir::instruction_kind::INSERT_LANE,
                                                             {lane->vector, lane->index, runtime},
                                                             vec_type),
                                     vec_type};
            builder_.emit_store(destination.address, updated);
        } else {
            builder_.emit_store(destination.address, runtime).align = destination.alignment;
        }
    } else {
        // `x = undefined` lets go of what `x` held, except where the prelude forgets a value
        if (!initializes && !comp_.is_prelude_source(u_)) {
            TRY(drops{*this}.drop_replaced(inst, destination));
        }
        poison_storage(destination);
    }

    return void_value();
}

auto analyzer::store_destination(const operand& target, const source& src) -> result<place> {
    if (const auto slot{target.as_opt<place>()}) { return slot->pending ? settle(*slot) : *slot; }
    if (const auto slot{target.as_opt<slot_value>()}; slot && slot->is_mutable) {
        return place{.address = slot->address, .pointee = slot->type, .is_mutable = true};
    }

    // `*p = v` stores through the pointer or reference `p`
    if (types::pointee_of(type_of(target)) && !target.is<comptime_place>()) {
        return pointer_place(target, src);
    }

    return place{.address = {}, .pointee = &builtin(types::type_kind::VOID_), .is_mutable = false};
}

auto analyzer::analyze_load(inst_id inst) -> result<operand> {
    // `_ = x` drops `x` where it is, so what must not move isn't
    const inst_id after{std::to_underlying(inst) + 1};
    const bool    discarded{std::to_underlying(after) < mod().instruction_count() &&
                            mod().tag_of(after) == tag::discard &&
                            mod().data_of(after).un.operand == inst_ref(inst)};
    const auto&   src{src_of(inst)};
    auto          target{TRY(resolve(mod().data_of(inst).un.operand, src))};
    if (const auto comptime_slot{target.as_opt<comptime_place>()}) {
        return load_comptime(*comptime_slot);
    }

    if (const auto slot{target.as_opt<slot_value>()}) {
        TRY(require_runtime(src));
        if (!discarded) { TRY(reject_pinned_copy(*slot->type, src)); }
        return operand{
            load(place{.address = slot->address, .pointee = slot->type, .is_mutable = false})};
    }

    // A field of a compile-time value was already read, and a module's member is itself
    if (comptime_value(target) || target.is<function_ref>() || target.is<generic_ref>() ||
        target.is<module_ref>() || target.is<method_set>()) {
        return target;
    }

    // An array's `.ptr` is already the value read
    if (const auto from{as_inst(mod().data_of(inst).un.operand)};
        from && mod().tag_of(*from) == tag::field_ptr && target.is<gir::value>()) {
        return target;
    }
    // A mutable global is read only at runtime
    if (is_comptime() && target.is<global_ref>()) { return comp_.needs_runtime(u_, src); }

    // A binding an earlier error left holding a value reads as that value
    const auto slot{target.as_opt<place>()};
    if (!slot || (!slot->pending && !slot->address.type)) {
        if (type_of(target).is_poison()) { return stdx::err{stop::POISON}; }
        if (target.is<gir::value>() || target.is<ip::index>()) { return target; }
        return comp_.report(u_,
                            src,
                            sema::error::TYPE_MISMATCH,
                            "This name doesn't hold a value that can be read here");
    }

    TRY(require_runtime(src));
    if (slot->pointee && !discarded) { TRY(reject_pinned_copy(*slot->pointee, src)); }
    return operand{TRY(read(*slot, src))};
}

auto analyzer::analyze_move(inst_id inst) -> result<operand> {
    const auto& src{src_of(inst)};
    const auto  from{mod().data_of(inst).un.operand};
    const bool  outer{std::exchange(moving_, true)};
    const auto  restore{gsl::finally([&] { moving_ = outer; })};

    if (mod().tag_of(*as_inst(from)) == tag::field_ptr) { return analyze_part_move(inst, from); }

    note_moved(from);
    // An immutable binding is its value, which has no storage of its own to leave undefined
    if (mod().tag_of(*as_inst(from)) != tag::alloc_mut) {
        auto value{TRY(resolve_value(from, src))};
        if (is_comptime()) { TRY(drops{*this}.leave_known(from)); }
        return value;
    }
    const auto target{TRY(resolve(from, src))};
    auto       taken{TRY(analyze_load(inst))};
    if (const auto memory{target.as_opt<comptime_place>()}) {
        auto& type{comp_.alloc_at(*memory).type.value_or(builtin(types::type_kind::UNDEFINED))};
        const auto gone{comp_.constants().intern(ip::undefined_value{}, type)};
        TRY(store_comptime(*memory, operand{gone}, src));
    } else if (const auto slot{target.as_opt<place>()}; slot && slot->address.type) {
        poison_storage(*slot);
    }
    return taken;
}

auto analyzer::note_moved(ref binding) -> void {
    const auto inst{as_inst(binding)};
    if (inst && is_comptime()) { moved_.insert(*inst); }
}

auto analyzer::part_move_bar(ref part) -> stdx::option<std::string> {
    const auto& marked{comp_.ctx().move_only_types};
    for (auto inst{as_inst(part)}; inst;) {
        const auto t{mod().tag_of(*inst)};
        if (t == tag::elem_ptr || t == tag::elem_val) { return "it is in an element of an array"; }
        if (t == tag::deref) { return "it is reached through a pointer"; }
        if (t != tag::field_ptr && t != tag::field_val) { return stdx::none; }

        inst = as_inst(*record(*inst).ref_field());
        const auto held{inst ? values_.find(*inst) : values_.end()};
        if (held == values_.end()) { return stdx::none; }
        const auto& type{type_of(held->second)};
        if (types::pointee_of(type)) { return "it is reached through a reference or a pointer"; }
        if (type.get_data().is<types::union_t>()) {
            return "it is the payload of a union, which a `match` takes";
        }
        if (comp_.ctx().drop_impl_types.contains(&type)) {
            return fmt::format("'{}' implements `Drop`, which needs it whole",
                               comp_.ctx().type_display_name(type));
        }
        // Its releasing method takes one apart, and nothing else may let go of the rest
        const bool by_hand{comp_.ctx().must_release_types.contains(&type)};
        if (marked.contains(&type) && !by_hand) {
            return fmt::format("'{}' is `@[move_only]` itself, so it is released whole",
                               comp_.ctx().type_display_name(type));
        }
    }
    return stdx::none;
}

auto analyzer::analyze_part_move(inst_id inst, ref part) -> result<operand> {
    const auto& src{src_of(inst)};
    const auto  target{TRY(resolve(part, src))};
    if (const auto bar{part_move_bar(part)}) {
        return comp_.report(u_,
                            src,
                            sema::error::ILLEGAL_MOVE,
                            fmt::format("This field can't be moved out, since {}; take it with "
                                        "`std.mem.replace`, which leaves a value in its place",
                                        *bar));
    }

    auto root{as_inst(part)};
    while (mod().tag_of(*root) == tag::field_ptr) { root = as_inst(*record(*root).ref_field()); }
    auto taken{TRY(analyze_load(inst))};
    if (mod().tag_of(*root) != tag::alloc_mut) {
        if (const auto memory{target.as_opt<comptime_place>()}) {
            TRY(drops{*this}.vacate(*memory, src));
        }
        return taken;
    }
    if (const auto memory{target.as_opt<comptime_place>()}) {
        const auto gone{comp_.constants().intern(ip::undefined_value{}, type_of(operand{*memory}))};
        TRY(store_comptime(*memory, operand{gone}, src));
    } else if (const auto slot{target.as_opt<place>()}; slot && slot->address.type) {
        poison_storage(*slot);
    }
    return taken;
}

auto analyzer::poison_storage(const place& slot) -> void {
    if (!gir_fn_ || is_comptime() || !runtime_safety() || slot.packed || slot.lane) { return; }
    if (!slot.address.type || slot.pointee->is_generic_value() ||
        types::only_at_comptime(*slot.pointee) || !comp_.layout_settled(*slot.pointee)) {
        return;
    }
    const auto size{heap_bytes{*this}.byte_size(*slot.pointee)};
    if (size == 0) { return; }

    auto&      pool{comp_.constants()};
    auto&      byte_type{comp_.ctx().get_int(8, false)};
    const auto name{syntax::builtin_name(syntax::builtin_t::MEMSET)};
    DISCARD(builder_.emit_builtin_call(name,
                                       {slot.address,
                                        constant(pool.intern(i64{0xaa}, byte_type), byte_type),
                                        usize_constant(size)},
                                       builtin(types::type_kind::VOID_)));
}

auto analyzer::reject_pinned_copy(const types::type& type, const source& src) -> result<void> {
    // The prelude moves a future that was never polled, as `take` does, and `@TypeOf` moves nothing
    if (!types::is_pinned(type) || comp_.is_prelude_source(u_) || unevaluated_ || moving_) {
        return {};
    }
    const auto part{pinned_part(comp_.ctx(), type)};
    const auto moved{part.empty() ? std::string{"would move it, and it is pinned"}
                                  : fmt::format("would move the {} it holds", part)};
    return comp_.report(u_,
                        src,
                        sema::error::PINNED_COPY,
                        fmt::format("Copying '{}' out of where it is {}; use it in place, through "
                                    "`&mut`, or hand it over with `move`",
                                    comp_.ctx().type_display_name(type),
                                    moved));
}

auto analyzer::analyze_decl_val(inst_id inst, bool as_place) -> result<operand> {
    const auto&   src{src_of(inst)};
    const decl_id decl{mod().data_of(inst).un.aux};
    const auto&   d{mod().decl_at(decl)};
    ASSERT(d.kind == decl_kind::VALUE || d.kind == decl_kind::IMPORT,
           "AstGen names only value and import declarations");

    // A sibling member of an applied impl or a ctor instance's type is that one's
    const auto in_impl{impl_scope(decl)};
    const auto in_scope{member_scope(decl)};
    if (!in_impl && !in_scope) {
        if (const auto early{TRY(resolving_global(inst, decl, src))}) { return *early; }
    }
    // A revised module's declaration is analyzed where its old unit wrote it
    const auto [home, at]{comp_.home_of(u_, decl)};
    const auto value{TRY(in_impl    ? comp::decls{comp_}.analyze_impl_decl(*in_impl, at, src)
                         : in_scope ? comp::decls{comp_}.analyze_member(*in_scope, at, src)
                                    : comp::decls{comp_}.analyze_decl(*home, at, src))};
    attributes{*this}.warn_deprecated_decl(*home, at, src);
    // A sibling member's address names its global, as `T.member`'s does
    if (const auto g{value.as_opt<global_const>()}; g && (in_impl || in_scope)) {
        addressed_globals_.insert_or_assign(inst, g->symbol);
    }
    if (value.is<function_ref>() || value.is<generic_ref>()) {
        if (auto name{attributes{*this}.testing_use_name(*home, at, value)}) {
            testing_refs_.insert_or_assign(inst, std::move(*name));
        }
    }

    if (const auto g{value.as_opt<global_ref>()}; g && g->is_mutable && gir_fn_) {
        mutable_globals_.insert_or_assign(inst, g->symbol);
    }
    return declaration_use(value, as_place, src);
}

auto analyzer::note_addressed_decls(gsl::span<const inst_id> body) -> void {
    for (const auto inst : body) {
        const auto t{mod().tag_of(inst)};
        if (t != tag::address_of && t != tag::ref_of) { continue; }
        auto       rec{record(inst)};
        const auto target{as_inst(*rec.ref_field())};
        const auto bits{rec.u32_field()};
        if (target &&
            (mod().tag_of(*target) == tag::decl_val || mod().tag_of(*target) == tag::decl_ref)) {
            addressed_decls_.insert_or_assign(*target, (bits & flags::MUT) != 0);
        }
    }
}

auto analyzer::resolving_global(inst_id inst, decl_id decl, const source& src)
    -> result<stdx::option<operand>> {
    // Globals pointing at each other each need only the other's type and symbol, not its value
    const auto  addressed{addressed_decls_.find(inst)};
    const auto& d{mod().decl_at(decl)};
    if (gir_fn_ || addressed == addressed_decls_.end() || !comp_.is_resolving(u_, decl) ||
        !d.type_body || (d.has(decl_flags::COMPTIME) && d.has(decl_flags::MUT)) ||
        (addressed->second && !d.has(decl_flags::MUT))) {
        return stdx::option<operand>{};
    }

    // A type that takes its own global's address would ask for itself again
    auto&      reading{comp_.early_types()};
    const auto wanted{std::pair{u_.index, decl}};
    if (std::ranges::contains(reading, wanted)) { return stdx::option<operand>{}; }
    reading.emplace_back(wanted);
    const auto done{gsl::finally([&] { reading.pop_back(); })};

    auto& type{*TRY(eval_type(mod().body(d.type_body), src))};
    if (type.get_kind() == types::type_kind::AUTO || type.get_kind() == types::type_kind::TYPE) {
        return stdx::option<operand>{};
    }
    const auto symbol{TRY(global_symbol(decl, src))};
    return stdx::option<operand>{global_ref{comp_.lasting_name(symbol), &type}};
}

auto analyzer::declaration_use(const operand& value, bool as_place, const source& src)
    -> result<operand> {
    const auto global{value.as_opt<global_ref>()};
    if (!global) {
        // A module-level `comptime let mut` is a place already
        if (as_place && !value.is<comptime_place>()) {
            return comp_.report(
                u_, src, sema::error::ASSIGNMENT_TO_CONST, std::string{ASSIGN_CONSTANT});
        }

        return value;
    }

    // `@TypeOf` asks only the global's type
    if (only_types_ && !as_place) { return operand{gir::value{gir::local_id{}, *global->type}}; }

    if (is_comptime()) {
        // A runtime body folding a condition keeps a `let mut` global's read at runtime
        // as does any read of a volatile one
        const bool is_volatile{global->type->is_volatile()};
        if ((gir_fn_ || is_volatile) && !as_place) { return comp_.needs_runtime(u_, src); }

        // A global's address is known, whatever it holds
        if (as_place) { return value; }
        return comp_.report(u_,
                            src,
                            sema::error::COMPTIME_EVALUATION_FAILED,
                            global->is_mutable
                                ? "A `let mut` global changes at runtime, so it isn't known at "
                                  "compile time"
                                : "A global that holds a `mut` field changes at runtime, so it "
                                  "isn't known at compile time");
    }

    if (gir_fn_) {
        used_globals_.emplace_back<body_reach::global>(
            {global->symbol, global->type, global->is_mutable, src});
    }
    auto& type{*global->type};
    auto  slot{live_global_place(*global)};
    if (as_place) { return slot; }

    // A `let` that holds a `mut` field is used where it lives, never as a copy
    if (!global->is_mutable) {
        return slot_value{.address = slot.address, .type = &type, .is_mutable = false};
    }
    const auto address{slot.address.data.as<gir::local_id>()};

    // A tagged union is read where it is used, so its tag is checked in place
    if (const auto ut{type.get_data().as_opt<types::union_t>()}; ut && !ut->is_untagged) {
        return slot_value{.address = slot.address, .type = &type, .is_mutable = true};
    }

    return gir::value{builder_.emit_load(address, type), type};
}

auto analyzer::reject_waiting_in(inst_id literal) -> result<void> {
    std::vector<ref> parts;
    uir::each_operand(mod(), literal, [&](ref r) { parts.emplace_back(r); }, [](auto) {});
    for (const auto part : parts) {
        const auto inst{as_inst(part)};
        if (!inst || !values_.contains(*inst)) { continue; }
        const auto& at{src_of(*inst)};
        const auto  held{TRY(resolve(part, at))};
        if (waits_within(held)) { DISCARD(TRY(settled(held, at, inst))); }
        if (const auto inner{held.as_opt<anon_init>()}) { TRY(reject_waiting_in(inner->inst)); }
    }
    return {};
}

auto analyzer::analyze_discard(inst_id inst) -> result<operand> {
    const auto& src{src_of(inst)};
    const auto  given{mod().data_of(inst).un.operand};
    const auto  value{TRY(settled(TRY(resolve_value(given, src)), src, as_inst(given)))};
    if (const auto literal{value.as_opt<anon_init>()}) { TRY(reject_waiting_in(literal->inst)); }
    if (value.is<merge_ref>() || value.is<cast_ref>()) { DISCARD(TRY(concrete(value, src))); }
    TRY(drops{*this}.drop_discarded(inst));
    return void_value();
}

} // namespace ghoti::sema::analysis
