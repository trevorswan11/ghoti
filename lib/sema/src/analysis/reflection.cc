#include "reflection.hh"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/attributes.hh"
#include "attributes.hh"
#include "init.hh"
#include "module/sema/error.hh"
#include "module/sema/side_tables.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/big_int.hh"
#include "support/int128.hh"
#include "types/aggregates.hh"
#include "types/alignment.hh"
#include "types/ip/index.hh"
#include "types/ip/pool.hh"
#include "types/numbers.hh"
#include "types/type.hh"
#include "types/valid_range.hh"

namespace ghoti::sema::analysis {

namespace {

// The `builtin.StructLayout` variant `st` is laid out as
[[nodiscard]] auto struct_layout_name(const types::struct_t& st) noexcept -> std::string_view {
    if (st.is_c_abi) { return st.is_packed ? "extern_packed" : "extern"; }
    if (st.is_packed) { return "packed"; }
    return st.is_declared_order ? "declared" : "auto";
}

} // namespace

auto reflection::info_struct(std::string_view            type_name,
                             gsl::span<const info_field> fields,
                             const source&               src) -> result<ip::index> {
    auto&                                type{*TRY(a_.comp_.prelude_type(type_name, a_.u_, src))};
    const auto&                          st{type.get_data().as<types::struct_t>()};
    std::vector<stdx::option<ip::index>> elements(st.field_names.size());
    for (const auto& [name, value] : fields) {
        const auto at{std::ranges::find(st.field_names, name)};
        ASSERT(at != st.field_names.end(),
               "a prelude info struct declares every field it is given");
        elements[static_cast<usize>(at - st.field_names.begin())] = value;
    }

    return a_.comp_.constants().intern(ip::aggregate_value{std::move(elements)}, type);
}

auto reflection::info_union(std::string_view        tag,
                            stdx::option<ip::index> payload,
                            const source&           src) -> result<ip::index> {
    auto& pool{a_.comp_.constants()};
    auto& info{*TRY(a_.comp_.prelude_type("TypeInfo", a_.u_, src))};
    return pool.intern(
        ip::union_value{
            .active_field = std::string{tag},
            .payload      = {payload.value_or(
                pool.intern(ip::void_value{}, a_.builtin(types::type_kind::VOID_)))},
        },
        info);
}

auto reflection::info_variant(std::string_view enum_name,
                              std::string_view variant,
                              const source&    src) -> result<ip::index> {
    auto&      type{*TRY(a_.comp_.prelude_type(enum_name, a_.u_, src))};
    const auto value{TRY(a_.enum_constant(type, variant, src))};
    return *a_.comptime_value(value);
}

auto reflection::info_slice(std::string_view       elem_name,
                            std::vector<ip::index> elements,
                            const source&          src) -> result<ip::index> {
    auto& elem{*TRY(a_.comp_.prelude_type(elem_name, a_.u_, src))};
    auto& slice{a_.comp_.ctx().get_slice(types::mut::CONSTANT, false, elem)};
    std::vector<stdx::option<ip::index>> items{elements.begin(), elements.end()};
    return a_.comp_.constants().intern(ip::aggregate_value{std::move(items)}, slice);
}

auto reflection::info_types(gsl::span<const gsl::not_null<types::type*>> types) -> ip::index {
    auto& slice{
        a_.comp_.ctx().get_slice(types::mut::CONSTANT, false, a_.builtin(types::type_kind::TYPE))};
    std::vector<stdx::option<ip::index>> items;
    items.reserve(types.size());
    for (const auto type : types) { items.emplace_back(a_.interned_type(*type)); }
    return a_.comp_.constants().intern(ip::aggregate_value{std::move(items)}, slice);
}

auto reflection::info_name(std::string_view name) -> ip::index {
    auto& ctx{a_.comp_.ctx()};
    auto& text{ctx.get_slice(types::mut::CONSTANT, false, ctx.get_int(8, false))};
    return a_.comp_.constants().intern(std::string{name}, text);
}

auto reflection::info_bool(bool value) -> ip::index {
    return a_.comp_.constants().intern(value, a_.builtin(types::type_kind::BOOL));
}

auto reflection::info_int(u64 value, types::type& type) -> ip::index {
    return intern_int(a_.comp_.constants(), big_int{static_cast<u128>(value)}, type);
}

auto reflection::info_option(std::string_view        type_name,
                             std::string_view        field,
                             stdx::option<ip::index> value,
                             const source&           src) -> result<ip::index> {
    auto& owner{*TRY(a_.comp_.prelude_type(type_name, a_.u_, src))};
    TRY(a_.comp_.require_fields(a_.u_, src, owner));
    const auto& st{owner.get_data().as<types::struct_t>()};
    const auto  at{std::ranges::find(st.field_names, field)};
    ASSERT(at != st.field_names.end(), "a prelude info struct declares its optional fields");
    auto& option{st.type_at(static_cast<usize>(at - st.field_names.begin()))};

    auto&      pool{a_.comp_.constants()};
    const auto payload{
        value.value_or(pool.intern(ip::void_value{}, a_.builtin(types::type_kind::VOID_)))};
    return pool.intern(
        ip::union_value{.active_field = value ? "some" : "none", .payload = {payload}}, option);
}

auto reflection::info_alignment(std::string_view               type_name,
                                stdx::option<types::alignment> alignment,
                                const source&                  src) -> result<ip::index> {
    const auto bytes{alignment.transform([&](types::alignment a) {
        return info_int(types::to_bytes(a), a_.builtin(types::type_kind::USIZE));
    })};
    return info_option(type_name, "alignment", bytes, src);
}

auto reflection::excluded_of(const types::valid_range& valid, const types::type& type) const
    -> sema::excluded_values {
    // The excluded values lie just past the valid range on both sides
    const auto domain{a_.domain_of(type)};
    const auto bound{[&](u128 pattern) {
        const std::vector<u64> words{static_cast<u64>(pattern), static_cast<u64>(pattern >> 64)};
        return big_int::from_words(words, domain.bits, domain.is_signed);
    }};
    return sema::excluded_values{.lo = bound((valid.end + 1) & valid.mask()),
                                 .hi = bound((valid.start - 1) & valid.mask())};
}

auto reflection::info_excludes(stdx::option<types::valid_range> valid,
                               types::type&                     type,
                               const source&                    src) -> result<ip::index> {
    stdx::option<ip::index> range;
    if (valid) {
        auto&            pool{a_.comp_.constants()};
        auto&            int_type{a_.builtin(types::type_kind::COMPTIME_INT)};
        const auto       excluded{excluded_of(*valid, type)};
        const std::array bounds{
            info_field{"first", intern_int(pool, excluded.lo, int_type)},
            info_field{"last", intern_int(pool, excluded.hi, int_type)},
        };
        range = TRY(info_struct("ExcludedRange", bounds, src));
    }

    return info_option("StructFieldInfo", "excludes", range, src);
}

auto reflection::type_info(types::type&                                   type,
                           stdx::option<const sema::resolved_attributes&> declared,
                           const source& src) -> result<ip::index> {
    auto&      ctx{a_.comp_.ctx()};
    auto&      usize_type{a_.builtin(types::type_kind::USIZE)};
    auto&      u16_type{ctx.get_int(16, false)};
    const auto int_info{[&](u64 bits, bool is_signed) -> result<ip::index> {
        const std::array fields{
            info_field{"bits", info_int(bits, u16_type)},
            info_field{"signedness",
                       TRY(info_variant("Signedness", is_signed ? "signed" : "unsigned", src))},
        };
        return info_union("int", TRY(info_struct("IntInfo", fields, src)), src);
    }};
    const auto pointer_info{[&](std::string_view               tag,
                                types::type&                   child,
                                stdx::option<types::alignment> alignment) -> result<ip::index> {
        const std::array fields{
            info_field{"child", a_.interned_type(child)},
            info_field{"is_mut", info_bool(!type.is_constant())},
            info_field{"is_volatile", info_bool(type.is_volatile())},
            info_field{"alignment", TRY(info_alignment("PointerInfo", alignment, src))},
        };
        return info_union(tag, TRY(info_struct("PointerInfo", fields, src)), src);
    }};

    switch (type.get_kind()) {
    case types::type_kind::INT:
        return int_info(types::int_width(type), types::is_signed_integer(type));
    case types::type_kind::ISIZE:
    case types::type_kind::USIZE:
        return int_info(a_.comp_.ptr_bits(), types::is_signed_integer(type));
    case types::type_kind::COMPTIME_INT: return info_union("comptime_int", stdx::none, src);
    case types::type_kind::F16:
    case types::type_kind::F32:
    case types::type_kind::F64:
    case types::type_kind::F80:
    case types::type_kind::F128:         {
        const std::array fields{
            info_field{"bits", info_int(types::float_bits(type.get_kind()), u16_type)}};
        return info_union("float", TRY(info_struct("FloatInfo", fields, src)), src);
    }
    case types::type_kind::COMPTIME_FLOAT: return info_union("comptime_float", stdx::none, src);
    case types::type_kind::ENUM_LITERAL:   return info_union("enum_literal", stdx::none, src);
    case types::type_kind::BOOL:           return info_union("bool", stdx::none, src);
    case types::type_kind::VOID_:          return info_union("void", stdx::none, src);
    case types::type_kind::NORETURN:       return info_union("noreturn", stdx::none, src);
    case types::type_kind::OPAQUE:         return info_union("opaque", stdx::none, src);
    case types::type_kind::TYPE:           return info_union("type", stdx::none, src);
    case types::type_kind::POINTER:        {
        const auto& pointer{type.get_data().as<types::pointer>()};
        return pointer_info("pointer", pointer.underlying, pointer.alignment);
    }
    case types::type_kind::REFERENCE:
        return pointer_info(
            "reference", type.get_data().as<types::reference>().underlying, stdx::none);
    case types::type_kind::SLICE: {
        const auto&      slice{type.get_data().as<types::slice>()};
        const std::array fields{
            info_field{"child", a_.interned_type(slice.underlying)},
            info_field{"sentinel", info_bool(slice.null_terminated)},
            info_field{"is_mut", info_bool(!type.is_constant())},
            info_field{"is_volatile", info_bool(type.is_volatile())},
            info_field{"alignment", TRY(info_alignment("SliceInfo", slice.alignment, src))},
        };
        return info_union("slice", TRY(info_struct("SliceInfo", fields, src)), src);
    }
    case types::type_kind::ARRAY: {
        const auto&      arr{type.get_data().as<types::array>()};
        const std::array fields{
            info_field{"child", a_.interned_type(arr.underlying)},
            info_field{"len", intern_length(a_.comp_.constants(), arr.len, usize_type)},
            info_field{"sentinel", info_bool(arr.null_terminated)},
            info_field{"is_volatile", info_bool(type.is_volatile())},
        };
        return info_union("array", TRY(info_struct("ArrayInfo", fields, src)), src);
    }
    case types::type_kind::VECTOR: {
        const auto&      vec{type.get_data().as<types::vector>()};
        const std::array fields{
            info_field{"child", a_.interned_type(vec.underlying)},
            info_field{"len", intern_length(a_.comp_.constants(), vec.len, usize_type)},
        };
        return info_union("vector", TRY(info_struct("VectorInfo", fields, src)), src);
    }
    case types::type_kind::CLOSURE:
        return type_info(type.get_data().as<types::closure_t>().signature, stdx::none, src);
    case types::type_kind::FUNCTION: return function_info(type, declared, src);
    case types::type_kind::ENUM:     return enum_info(type, src);
    case types::type_kind::STRUCT:   return struct_info(type, src);
    case types::type_kind::UNION:    return union_info(type, src);
    default:                         return info_union("internal", stdx::none, src);
    }
}

auto reflection::function_info(types::type&                                   type,
                               stdx::option<const sema::resolved_attributes&> declared,
                               const source& src) -> result<ip::index> {
    const auto&            fn{type.get_data().as<types::function>()};
    std::vector<ip::index> params;
    for (const auto param : fn.params) { params.emplace_back(a_.interned_type(*param)); }
    auto& type_type{a_.builtin(types::type_kind::TYPE)};
    auto& params_type{a_.comp_.ctx().get_slice(types::mut::CONSTANT, false, type_type)};
    std::vector<stdx::option<ip::index>> items{params.begin(), params.end()};

    const auto       attrs{declared ? *declared : sema::resolved_attributes{}};
    const auto       inlining{attrs.inlining.value_or(ast::inline_mode::DEFAULT)};
    const auto       visibility{attrs.visibility.value_or(ast::symbol_visibility::DEFAULT)};
    const std::array fields{
        info_field{"params",
                   a_.comp_.constants().intern(ip::aggregate_value{std::move(items)}, params_type)},
        info_field{"return_type", a_.interned_type(fn.return_type)},
        info_field{"variadic", info_bool(fn.is_variadic)},
        info_field{"has_self", info_bool(fn.has_self)},
        info_field{"callconv",
                   TRY(info_variant("CallConv", ast::calling_convention_name(fn.conv), src))},
        info_field{"erased", info_bool(fn.erased)},
        info_field{"inline_mode",
                   TRY(info_variant("Inline", ast::inline_mode_name(inlining), src))},
        info_field{"naked", info_bool(attrs.naked)},
        info_field{"no_builtins", info_bool(attrs.no_builtins)},
        info_field{"discardable", info_bool(attrs.discardable)},
        info_field{"cold", info_bool(attrs.cold)},
        info_field{"alignment", TRY(info_alignment("FnInfo", attrs.alignment, src))},
        info_field{"visibility",
                   TRY(info_variant("Visibility", ast::symbol_visibility_name(visibility), src))},
    };
    return info_union("function", TRY(info_struct("FnInfo", fields, src)), src);
}

auto reflection::enum_info(types::type& type, const source& src) -> result<ip::index> {
    TRY(a_.comp_.require_fields(a_.u_, src, type));
    const auto& en{type.get_data().as<types::enum_t>()};
    const auto  n{a_.comp_.nominal_of(type)};
    ASSERT(n, "Sema declares every nominal type it reaches");

    std::vector<ip::index> fields;
    for (usize i{0}; i < en.variant_names.size(); ++i) {
        const std::array field{
            info_field{"name", info_name(en.variant_names[i])},
            info_field{"value",
                       intern_int(a_.comp_.constants(),
                                  n->enum_values[i],
                                  a_.builtin(types::type_kind::COMPTIME_INT))},
        };
        fields.emplace_back(TRY(info_struct("EnumFieldInfo", field, src)));
    }

    std::vector<stdx::option<ip::index>> sources;
    for (const auto source : en.merged_from) { sources.emplace_back(a_.interned_type(*source)); }
    auto& types_type{
        a_.comp_.ctx().get_slice(types::mut::CONSTANT, false, a_.builtin(types::type_kind::TYPE))};

    const std::array info{
        info_field{"tag_type", a_.interned_type(en.underlying)},
        info_field{"fields", TRY(info_slice("EnumFieldInfo", std::move(fields), src))},
        info_field{"exhaustive", info_bool(!en.non_exhaustive)},
        info_field{
            "merged_from",
            a_.comp_.constants().intern(ip::aggregate_value{std::move(sources)}, types_type)},
    };
    return info_union("enum", TRY(info_struct("EnumInfo", info, src)), src);
}

auto reflection::struct_info(types::type& type, const source& src) -> result<ip::index> {
    TRY(a_.comp_.require_fields(a_.u_, src, type));
    const auto& st{type.get_data().as<types::struct_t>()};
    auto&       ctx{a_.comp_.ctx()};
    auto& opaque_ptr{ctx.get_pointer(types::mut::CONSTANT, a_.builtin(types::type_kind::OPAQUE))};
    auto& pool{a_.comp_.constants()};

    std::vector<ip::index> fields;
    for (usize i{0}; i < st.field_names.size(); ++i) {
        const auto       default_value{TRY(field_default_value(type, i, src))};
        const auto       pointer{default_value.transform([&](ip::index value) {
            return pool.intern(ip::address_value{.symbol = {}, .pointee = {value}}, opaque_ptr);
        })};
        const std::array field{
            info_field{"name", info_name(st.field_names[i])},
            info_field{"type", a_.interned_type(st.type_at(i))},
            info_field{"default_value",
                       TRY(info_option("StructFieldInfo", "default_value", pointer, src))},
            info_field{"alignment",
                       TRY(info_alignment("StructFieldInfo", st.explicit_field_alignment(i), src))},
            info_field{"is_pub", info_bool(st.is_field_public(i))},
            info_field{"markers",
                       info_types(i < st.field_markers.size()
                                      ? st.field_markers[i]
                                      : gsl::span<const gsl::not_null<types::type*>>{})},
            info_field{"excludes", TRY(info_excludes(st.valid_of(i), st.type_at(i), src))},
            info_field{"is_flattened", info_bool(st.is_field_flattened(i))},
            info_field{"is_mut", info_bool(st.is_field_mutable(i))},
        };
        fields.emplace_back(TRY(info_struct("StructFieldInfo", field, src)));
    }

    // Only a packed struct has a backing integer
    const auto bits{st.is_packed ? types::packed_backing_bits(st, a_.comp_.ptr_bits())
                                 : stdx::none};
    const auto backing{bits.transform([&](u32 b) { return info_int(b, ctx.get_int(32, false)); })};
    const std::array info{
        info_field{"fields", TRY(info_slice("StructFieldInfo", std::move(fields), src))},
        info_field{"layout", TRY(info_variant("StructLayout", struct_layout_name(st), src))},
        info_field{"backing_bits", TRY(info_option("StructInfo", "backing_bits", backing, src))},
        info_field{"is_tuple", info_bool(st.is_tuple)},
        info_field{"is_anonymous", info_bool(st.is_anonymous)},
    };
    return info_union("struct", TRY(info_struct("StructInfo", info, src)), src);
}

auto reflection::union_info(types::type& type, const source& src) -> result<ip::index> {
    TRY(a_.comp_.require_fields(a_.u_, src, type));
    const auto& ut{type.get_data().as<types::union_t>()};

    std::vector<ip::index> fields;
    for (usize i{0}; i < ut.field_names.size(); ++i) {
        const std::array field{
            info_field{"name", info_name(ut.field_names[i])},
            info_field{"type", a_.interned_type(ut.type_at(i))},
            info_field{"markers",
                       info_types(i < ut.field_markers.size()
                                      ? ut.field_markers[i]
                                      : gsl::span<const gsl::not_null<types::type*>>{})},
            info_field{"is_flattened", info_bool(ut.is_field_flattened(i))},
        };
        fields.emplace_back(TRY(info_struct("UnionFieldInfo", field, src)));
    }

    const std::array info{
        info_field{"fields", TRY(info_slice("UnionFieldInfo", std::move(fields), src))},
        info_field{"is_extern", info_bool(ut.is_c_abi)},
        info_field{"is_packed", info_bool(ut.is_packed)},
        info_field{"tagged", info_bool(!ut.is_untagged)},
        info_field{"tag_type",
                   TRY(info_option(
                       "UnionInfo",
                       "tag_type",
                       ut.tag_enum.transform([&](types::type& t) { return a_.interned_type(t); }),
                       src))},
    };
    return info_union("union", TRY(info_struct("UnionInfo", info, src)), src);
}

auto reflection::field_default_value(types::type& type, usize index, const source& src)
    -> result<stdx::option<ip::index>> {
    // A default that can't be folded reports none
    const auto defaults{TRY(initializers{a_}.field_defaults(type))};
    if (index >= defaults.size() || !defaults[index].present()) { return stdx::none; }
    const auto scope{a_.comptime_scope()};
    const auto value{initializers{a_}.field_default(type, index, defaults[index], src)};
    if (!value) { return stdx::none; }

    return a_.comptime_value(*value);
}

auto reflection::generic_attributes(generic_fn& g, const source& src)
    -> result<sema::resolved_attributes> {
    if (g.attributes) { return *g.attributes; }
    if (!a_.comp_.enter_attributes(g)) {
        return a_.comp_.report(a_.u_,
                               src,
                               sema::error::CYCLIC_DEPENDENCY,
                               fmt::format("'{}' is used during its own resolution", g.name));
    }
    const auto    done{gsl::finally([&] { a_.comp_.leave_attributes(g); })};
    const auto&   m{*g.owner->uir};
    record_reader rec{m, m.data_of(g.func).pl.extra};
    rec.skip_body().skip_body();
    const auto body{rec.body_field()};
    rec.skip_u32().skip_u32();
    const auto attrs{rec.body_field()};

    // Outside an instance a parameter-dependent attribute has no value
    for (const auto inst : attrs) {
        if (m.tag_of(inst) != tag::attribute) { continue; }
        record_reader item{m, m.data_of(inst).pl.extra};
        const auto    kind{static_cast<ast::attribute_kind>(item.u32_field())};
        if ((item.skip_refs().u32_field() & flags::ATTR_READS_PARAMS) == 0) { continue; }
        return a_.comp_.report(
            a_.u_,
            src,
            sema::error::ILLEGAL_ATTRIBUTE,
            fmt::format("Attribute '{}' depends on the function's parameters, so "
                        "it has a value only within an instantiation",
                        ast::attribute_spec_of(kind).name));
    }

    analyzer sig{a_.comp_, *g.owner};
    sig.enter(member_context{.captures      = g.captures,
                             .pack_captures = g.pack_captures,
                             .self_type     = g.self_type,
                             .scope         = g.scope,
                             .impl          = g.impl,
                             .bounds        = g.bounds});
    const auto& d{m.decl_at(g.decl)};
    auto        folded{TRY(attributes{sig}.fold_attributes(
        attrs,
        {.target = ast::attribute_target::FN,
         .declared_by =
             declares_literal(m, d, g.func) ? stdx::option<const decl&>{d} : stdx::none}))};

    // A body that starts with `@branchHint(.cold)` makes its function cold
    folded.cold = sig.branch_hint_of(body) == ast::branch_hint::COLD;
    if (!g.sealed) { g.attributes.emplace(folded); }
    return folded;
}

auto reflection::builtin_type_info(gsl::span<const ref> args, const source& src)
    -> result<operand> {
    TRY(a_.expect_arity(args, 1, src));
    const auto value{TRY(a_.resolve_value(args.front(), src))};

    // A function passed by name reflects its declaration's attributes too
    if (const auto fn{value.as_opt<function_ref>()}) {
        // A body not yet analyzed hasn't folded them, so they are folded here
        stdx::option<sema::resolved_attributes> folded_here;
        if (!fn->fn->attributes) {
            auto&       f{*fn->fn};
            const auto& m{*f.owner->uir};
            const auto& d{m.decl_at(f.decl)};
            // An `extern` function has only its declaration's
            gsl::span<const inst_id> body;
            gsl::span<const inst_id> attrs;
            if (!f.is_extern()) {
                record_reader rec{m, m.data_of(f.func).pl.extra};
                rec.skip_body().skip_body();
                body = rec.body_field();
                rec.skip_u32().skip_u32();
                attrs = rec.body_field();
            }
            analyzer sig{a_.comp_, *f.owner};
            sig.enter(
                member_context{.captures = f.captures, .self_type = f.self_type, .scope = f.scope});
            auto folded{TRY(attributes{sig}.fold_attributes(
                attrs,
                {.target       = ast::attribute_target::FN,
                 .returns_void = f.return_type->get_kind() == types::type_kind::VOID_,
                 .declared_by  = f.is_extern() || declares_literal(m, d, f.func)
                                     ? stdx::option<const decl&>{d}
                                     : stdx::none}))};
            folded.cold = sig.branch_hint_of(body) == ast::branch_hint::COLD;
            if (f.sealed) {
                folded_here.emplace(folded);
            } else {
                f.attributes.emplace(folded);
            }
        }

        return operand{TRY(type_info(
            *fn->fn->type, fn->fn->attributes ? *fn->fn->attributes : *folded_here, src))};
    }

    // A generic inside its own instance reflects that instance's attributes
    if (const auto generic{value.as_opt<generic_ref>()}) {
        auto&      g{*generic->fn};
        const bool own_instance{a_.fn_ && a_.fn_->owner.get() == g.owner.get() &&
                                a_.fn_->func == g.func};
        if (own_instance && a_.fn_->attributes) {
            return operand{TRY(type_info(*a_.fn_->type, *a_.fn_->attributes, src))};
        }

        const auto attrs{TRY(generic_attributes(g, a_.arg_src(src, 0).value_or(src)))};
        auto&      type{*TRY(a_.comp_.generic_value_type(g))};
        return operand{TRY(type_info(type, attrs, src))};
    }

    auto&      type{*TRY(a_.denoted_type(value, src))};
    const auto info{TRY(type_info(type, stdx::none, src))};
    if (type.get_kind() != types::type_kind::STAND_IN) { return operand{info}; }

    // A bounded parameter may be any kind of type
    auto& pool{a_.comp_.constants()};
    return operand{pool.intern(ip::undefined_value{}, *pool.value_at(info).type)};
}

} // namespace ghoti::sema::analysis
