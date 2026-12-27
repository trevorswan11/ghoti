#include "types/names.hh"

#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <magic_enum/magic_enum.hpp>
#include <stdx/enum.hh>
#include <stdx/fixed/enum_map.hh>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/ast.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/primitive.hh"
#include "ast/type.hh"
#include "support/path_utils.hh"
#include "support/string_utils.hh"
#include "syntax/token_type.hh"
#include "types/numbers.hh"
#include "types/type.hh"

namespace ghoti::types {

namespace {

// The qualifier a `^`/`&`/`[]` container spells before its element
auto container_qualifier(const type& container) -> std::string_view {
    if (container.is_poly()) { return "mut? "; }
    if (container.is_volatile()) { return container.is_constant() ? "volatile " : "mut volatile "; }
    return container.is_constant() ? "" : "mut ";
}

// A bare `volatile T` / `mut volatile T` type carries its qualifier on its own key
auto leaf_qualifier(const type& leaf) -> std::string_view {
    if (!leaf.is_volatile()) { return ""; }
    return leaf.is_constant() ? "volatile " : "mut volatile ";
}

constexpr auto TYPE_KIND_NAMES{[] {
    stdx::fixed::enum_map<type_kind, string_utils::fixed_str<32>> map{};
    for (const auto kind : stdx::enum_range<type_kind>()) {
        map[kind] = string_utils::lowercase_str<32>(magic_enum::enum_name(kind));
    }
    map[type_kind::VOID_]        = string_utils::fixed_str<32>{"void"};
    map[type_kind::ENUM_LITERAL] = string_utils::fixed_str<32>{"@EnumLiteral()"};
    return map;
}()};

} // namespace

auto element_count::to_string() const -> std::string {
    if (known_) { return fmt::to_string(*known_); }
    return name_.empty() ? std::string{"_"} : std::string{name_};
}

auto element_count::symbol() const -> std::string {
    return known_ ? fmt::to_string(*known_) : fmt::format("n{}", id_);
}

auto type_kind_display_name(type_kind kind) noexcept -> std::string_view {
    return TYPE_KIND_NAMES[kind];
}

auto type_kind_display_name(const type& t) -> std::string {
    if (const auto info{as_integer(t)}) { return int_display_name(*info); }
    if (t.get_kind() == type_kind::ENUM_LITERAL) { return "@EnumLiteral()"; }
    if (is_c_longdouble(t)) { return std::string{syntax::token_type::C_LONGDOUBLE_NAME}; }
    return std::string{type_kind_display_name(t.get_kind())};
}

auto type_name_map::identity_of(const type& t) -> stdx::option<identity> {
    const auto table{t.get_symbol_table_idx_opt()};
    if (!table) { return stdx::none; }
    const auto instance{t.get_instance_id()};
    return identity{.table = *table, .instance = instance ? static_cast<u64>(*instance) : ~u64{0}};
}

auto type_name_map::identity_hash::operator()(const identity& id) const noexcept -> u64 {
    stdx::hasher h{static_cast<u64>(id.table)};
    h.combine(id.instance);
    return h.finalize();
}

auto type_name_map::insert_or_assign(const type& t, std::string_view name) -> void {
    if (const auto id{identity_of(t)}) {
        by_identity_.insert_or_assign(*id, name);
        return;
    }
    by_type_.insert_or_assign(&t, name);
}

auto type_name_map::find(const type& t) const -> stdx::option<std::string_view> {
    if (const auto id{identity_of(t)}) {
        if (const auto it{by_identity_.find(*id)}; it != by_identity_.end()) { return it->second; }
    } else if (const auto it{by_type_.find(&t)}; it != by_type_.end()) {
        return it->second;
    }
    if (parent_) { return parent_->find(t); }
    return stdx::none;
}

auto type::to_string(stdx::option<const type_name_map&> names) const -> std::string {
    if (names) {
        // A `volatile` copy says so, as a scalar's does; `mut` shows on the container holding it
        if (const auto name{names->find(*this)}) {
            return fmt::format("{}{}", leaf_qualifier(*this), *name);
        }
    }

    if (is_c_longdouble(*this)) {
        return fmt::format("{}{}", leaf_qualifier(*this), syntax::token_type::C_LONGDOUBLE_NAME);
    }
    // An INT's width lives on the key, so it stringifies even before the payload is resolved.
    if (get_kind() == type_kind::INT) {
        const auto info{as_integer(*this)};
        return fmt::format("{}{}", leaf_qualifier(*this), int_display_name(*info));
    }
    return data_.visit(
        [this, names](types::pointer ptr) {
            const auto pointee{ptr.underlying.to_string(names)};
            // A `^fn(...)` is a callable, so a pointer to one in memory is spelled apart
            return fmt::format("^{}{}{}",
                               ptr.alignment ? fmt::format("align({}) ", *ptr.alignment) : "",
                               container_qualifier(*this),
                               ptr.to_fn_slot ? fmt::format("({})", pointee) : pointee);
        },
        [this, names](types::reference ref) {
            return fmt::format(
                "&{}{}", container_qualifier(*this), ref.underlying.to_string(names));
        },
        [this, names](types::slice slice) {
            return fmt::format("[{}]{}{}{}",
                               slice.null_terminated ? ":0" : "",
                               slice.alignment ? fmt::format("align({}) ", *slice.alignment) : "",
                               container_qualifier(*this),
                               slice.underlying.to_string(names));
        },
        [this, names](types::array arr) {
            return fmt::format("[{}{}]{}{}",
                               arr.len.to_string(),
                               arr.null_terminated ? ":0" : "",
                               container_qualifier(*this),
                               arr.underlying.to_string(names));
        },
        [names](types::vector vec) {
            return fmt::format(
                "@Vector({}, {})", vec.len.to_string(), vec.underlying.to_string(names));
        },
        [this, names](const types::deferred_array& arr) {
            std::string dim;
            if (arr.array.dimension) {
                if (const auto lit{
                        arr.ast.get_as_opt<ast::int_literal_expr>(*arr.array.dimension)}) {
                    dim = fmt::to_string(lit->value);
                } else if (const auto id{
                               arr.ast.get_as_opt<ast::identifier_expr>(*arr.array.dimension)}) {
                    dim = std::string{id->name};
                } else {
                    dim = "_";
                }
            }
            return fmt::format("[{}{}]{}{}",
                               dim,
                               arr.array.null_terminated ? ":0" : "",
                               container_qualifier(*this),
                               arr.underlying.to_string(names));
        },
        [names](types::function fn) {
            auto params_str{fmt::to_string(
                fmt::join(fn.params | std::views::transform([names](gsl::not_null<type*> param) {
                              return param->to_string(names);
                          }),
                          ", "))};
            if (fn.is_variadic) { params_str += params_str.empty() ? "..." : ", ..."; }
            // A thin pointer to code of another convention is written `extern fn`
            const bool foreign{!fn.erased && fn.conv != ast::calling_convention::AUTO};
            const auto conv{
                foreign && fn.conv != ast::calling_convention::C
                    ? fmt::format(" callconv(.{})", ast::calling_convention_name(fn.conv))
                    : std::string{}};
            return fmt::format("{}({}){}: {}",
                               fn.erased ? "dyn Fn"
                               : foreign ? "extern fn"
                                         : "fn",
                               params_str,
                               conv,
                               fn.return_type.to_string(names));
        },
        [names](types::closure_t c) {
            return fmt::format("closure {}", c.signature.to_string(names));
        },
        [](types::module_t mod) {
            return fmt::format("module {}", path_utils::module_name(mod.path));
        },
        [names](types::enum_t e) {
            return fmt::format("enum : {}", e.underlying.to_string(names));
        },
        [names](types::dyn_t d) {
            const auto&              iface{d.interface.get_data().as<types::interface_t>()};
            std::vector<std::string> bound;
            for (usize i{0}; i < d.assoc_bindings.size(); ++i) {
                if (!d.assoc_bindings[i]) { continue; }
                bound.emplace_back(fmt::format(
                    "{} = {}", iface.assoc_type_names[i], d.assoc_bindings[i]->to_string(names)));
            }
            const auto iface_name{d.interface.to_string(names)};
            if (bound.empty()) { return fmt::format("dyn {}", iface_name); }
            return fmt::format("dyn {}({})", iface_name, fmt::join(bound, ", "));
        },
        [](types::frame_t f) { return fmt::format("@Frame({})", f.name); },
        [names](types::negated_t n) { return fmt::format("!{}", n.interface.to_string(names)); },
        [names](types::bound_t b) {
            std::vector<std::string> bound;
            for (usize i{0}; i < b.names.size(); ++i) {
                bound.emplace_back(
                    fmt::format("{} = {}", b.names[i], b.types[i]->to_string(names)));
            }
            return fmt::format("{}({})", b.interface.to_string(names), fmt::join(bound, ", "));
        },
        [this, names](const types::struct_t& st) {
            // An anonymous struct has no spelling, so it reads as its fields and their types
            if (st.is_anonymous && !st.is_tuple) {
                std::vector<std::string> fields;
                for (usize i{0}; i < st.fields.size(); ++i) {
                    fields.emplace_back(
                        fmt::format(".{}: {}", st.field_names[i], st.fields[i]->to_string(names)));
                }
                return fmt::format("{}.{{ {} }}", leaf_qualifier(*this), fmt::join(fields, ", "));
            }
            if (!st.is_tuple) {
                return fmt::format(
                    "{}{}", leaf_qualifier(*this), type_kind_display_name(get_kind()));
            }
            // The empty tuple has no `struct { ... }` spelling
            if (st.fields.empty()) {
                return fmt::format("{}@Tuple(&.{{}})", leaf_qualifier(*this));
            }
            const auto elements{st.fields | std::views::transform([names](stdx::option<type&> e) {
                                    return e->to_string(names);
                                })};
            return fmt::format("{}{}struct {{ {} }}",
                               leaf_qualifier(*this),
                               st.is_c_abi ? "extern " : "",
                               fmt::join(elements, ", "));
        },
        [](types::stand_in s) { return std::string{s.name}; },
        [](types::ctor_pattern p) { return std::string{p.display}; },
        [this](const auto&) {
            return fmt::format("{}{}", leaf_qualifier(*this), type_kind_display_name(get_kind()));
        });
}

} // namespace ghoti::types
