#include "types/kinds.hh"

#include <algorithm>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "types/callables.hh"
#include "types/type.hh"

namespace ghoti::types {

namespace {

// A self-referential type, like a struct holding a slice of itself, stops at the depth limit
auto holds_type_values_at(const type& t, u32 depth) noexcept -> bool {
    constexpr u32 DEPTH_LIMIT{8};
    if (depth > DEPTH_LIMIT) { return false; }
    // An enum literal has no runtime form either, until it becomes an enum
    if (t.get_kind() == type_kind::ENUM_LITERAL) { return true; }
    const auto& data{t.get_data()};
    // A not-yet-folded `[N]T` or type-constructor call shares the `type` kind without being one
    if (const auto deferred{data.as_opt<types::deferred_array>()}) {
        return holds_type_values_at(deferred->underlying, depth + 1);
    }
    if (t.get_kind() == type_kind::TYPE) { return !data.is<types::deferred_call>(); }

    // An element or field of untyped number has no runtime form
    const auto member{[&](const type& m) {
        return is_comptime_numeric(m.get_kind()) || holds_type_values_at(m, depth + 1);
    }};
    if (const auto arr{data.as_opt<types::array>()}) { return member(arr->underlying); }
    if (const auto slice{data.as_opt<types::slice>()}) { return member(slice->underlying); }
    const auto any_field{[&](gsl::span<stdx::option<type&>> fields) {
        return std::ranges::any_of(fields, [&](stdx::option<type&> f) { return f && member(*f); });
    }};
    if (const auto st{data.as_opt<types::struct_t>()}) { return any_field(st->fields); }
    if (const auto ut{data.as_opt<types::union_t>()}) { return any_field(ut->fields); }
    return false;
}

} // namespace

auto holds_type_values(const type& t) noexcept -> bool { return holds_type_values_at(t, 0); }

auto only_at_comptime(const type& t) noexcept -> bool {
    return is_comptime_numeric(t.get_kind()) || holds_type_values(t);
}

auto is_generic_type(const type& t, bool unmodified) noexcept -> bool {
    const auto kind{t.get_kind()};
    if (kind == type_kind::AUTO) { return true; }

    const auto& data{t.get_data()};
    if (const auto deferred{data.as_opt<types::deferred_array>()}) {
        return is_generic_type(deferred->underlying, unmodified);
    }
    if (kind == type_kind::TYPE) { return true; }

    if (const auto ptr{data.as_opt<types::pointer>()}) {
        return is_generic_type(ptr->underlying, false);
    }
    if (const auto ref{data.as_opt<types::reference>()}) {
        return is_generic_type(ref->underlying, false);
    }
    if (const auto slice{data.as_opt<types::slice>()}) {
        return is_generic_type(slice->underlying, false);
    }
    if (const auto arr{data.as_opt<types::array>()}) {
        return is_generic_type(arr->underlying, false);
    }

    if (kind == type_kind::FUNCTION) {
        // A thin slot may still bind a closure's own type through a `comptime` param
        if (unmodified && !is_erased_fn(t)) { return true; }
        if (const auto fn{data.as_opt<types::function>()}) {
            if (is_generic_type(fn->return_type, false)) { return true; }
            for (const auto p : fn->params) {
                if (is_generic_type(*p, false)) { return true; }
            }
        }
        return false;
    }
    return false;
}

auto bound_interface(type& t) noexcept -> type& {
    if (const auto bound{t.get_data().as_opt<types::bound_t>()}) { return bound->interface; }
    return t;
}

auto negated_interface(type& t) noexcept -> stdx::option<type&> {
    if (!t.is_resolved()) { return stdx::none; }
    if (const auto negated{t.get_data().as_opt<types::negated_t>()}) { return negated->interface; }
    return stdx::none;
}

auto pointee_of(const type& t) noexcept -> stdx::option<type&> {
    if (const auto ptr{t.get_data().as_opt<types::pointer>()}) { return ptr->underlying; }
    if (const auto ref{t.get_data().as_opt<types::reference>()}) { return ref->underlying; }
    return stdx::none;
}

auto is_type_parameter_slot(const type& t) noexcept -> bool {
    return t.get_kind() == type_kind::TYPE && !t.get_data().is<types::deferred_array>();
}

} // namespace ghoti::types
