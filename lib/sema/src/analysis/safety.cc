#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "gir/checks.hh"
#include "gir/instruction.hh"
#include "module/sema/error.hh"
#include "reflection.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/helpers.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "support/diagnostic.hh"
#include "types/ip/pool.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

namespace { constexpr std::string_view SOURCE_LOCATION{"SourceLocation"}; } // namespace

auto analyzer::usize_constant(u64 value) -> gir::value {
    auto& usize_type{builtin(types::type_kind::USIZE)};
    return constant(comp_.constants().intern(value, usize_type), usize_type);
}

auto analyzer::length_value(const types::element_count& len) -> ip::index {
    auto& usize_type{builtin(types::type_kind::USIZE)};
    if (const auto known{len.known()}) { return comp_.constants().intern(u64{*known}, usize_type); }
    return intern_length(comp_.constants(), len, usize_type);
}

auto analyzer::length_constant(const types::element_count& len) -> gir::value {
    return constant(length_value(len), builtin(types::type_kind::USIZE));
}

auto analyzer::known_length(const types::element_count& len) -> result<usize> {
    const auto known{len.known()};
    if (!known) { return stdx::err{stop::POISON}; }
    return *known;
}

auto analyzer::check_excluded(const ranged_field& field,
                              const operand&      value,
                              types::type&        type,
                              const source&       src) -> result<void> {
    const auto domain{domain_of(type)};
    const auto [lo, hi]{reflection{*this}.excluded_of(field.valid, type)};
    auto& pool{comp_.constants()};
    if (const auto known{comptime_value(value)}) {
        const auto held{pool.is_type(*known) ? stdx::none : int_of(pool, *known)};
        if (!held || *held < lo || hi < *held) { return {}; }
        return comp_.report(
            u_,
            src,
            sema::error::VALUE_EXCLUDED,
            fmt::format("Field '{}' excludes the value {}", field.name, held->to_string()),
            diagnostic_note{.text = lo == hi ? fmt::format("its `@[excludes({})]` "
                                                           "leaves that value out",
                                                           lo.to_string())
                                             : fmt::format("its `@[excludes({}..={})]` "
                                                           "leaves those values out",
                                                           lo.to_string(),
                                                           hi.to_string()),
                            .at   = stdx::none});
    }

    if (!runtime_safety()) { return {}; }
    auto&      bool_type{builtin(types::type_kind::BOOL)};
    const auto held{TRY(as_runtime(value, src))};
    const auto beyond{[&](gir::instruction_kind kind, const big_int& limit) {
        return gir::value{builder_.emit_binary(
                              kind, held, constant(intern_int(pool, limit, type), type), bool_type),
                          bool_type};
    }};
    const bool has_below{lo != big_int::min_of(domain.bits, domain.is_signed)};
    const bool has_above{hi != big_int::max_of(domain.bits, domain.is_signed)};
    const auto ok{[&] {
        if (!has_above) { return beyond(gir::instruction_kind::LT, lo); }
        if (!has_below) { return beyond(gir::instruction_kind::GT, hi); }
        return gir::value{builder_.emit_binary(gir::instruction_kind::OR,
                                               beyond(gir::instruction_kind::LT, lo),
                                               beyond(gir::instruction_kind::GT, hi),
                                               bool_type),
                          bool_type};
    }()};
    return guard(ok, gir::checks::excluded_value(field.name), src);
}

auto analyzer::checked_field(types::type&   type,
                             usize          index,
                             const operand& value,
                             const source&  src) -> result<operand> {
    const auto st{type.get_data().as_opt<types::struct_t>()};
    const auto valid{st ? st->valid_of(index) : stdx::none};
    if (!valid) { return value; }
    TRY(check_excluded(
        {.valid = *valid, .name = st->field_names[index]}, value, st->type_at(index), src));
    return value;
}

auto analyzer::active_variant(const gir::value& address) -> gir::value {
    auto& i32_type{comp_.ctx().get_int(32, true)};
    return gir::value{builder_.emit_union_tag(address, i32_type), i32_type};
}

auto analyzer::is_active_variant(const gir::value& address, u64 variant) -> gir::value {
    auto&      i32_type{comp_.ctx().get_int(32, true)};
    auto&      bool_type{builtin(types::type_kind::BOOL)};
    const auto wanted{
        constant(comp_.constants().intern(static_cast<i64>(variant), i32_type), i32_type)};
    return gir::value{
        builder_.emit_binary(gir::instruction_kind::EQ, active_variant(address), wanted, bool_type),
        bool_type};
}

auto analyzer::union_payload(const gir::value& address, u64 variant, types::type& payload_type)
    -> gir::value {
    return gir::value{
        builder_.emit_union_payload_ptr(address, static_cast<u32>(variant), payload_type),
        payload_type};
}

auto analyzer::string_slice(std::string_view text, types::type& slice_type) -> gir::value {
    // The text may live in the constant pool, which interning it below can move
    const std::string owned{text};
    auto&             ctx{comp_.ctx()};
    const auto&       slice{slice_type.get_data().as<types::slice>()};

    // The field address is mutable whatever the slice's own mutability
    auto& elem_ptr_type{ctx.get_pointer(types::mut::MUTABLE, slice.underlying)};
    return assemble_slice(constant(comp_.constants().intern(owned, elem_ptr_type), elem_ptr_type),
                          usize_constant(owned.size()),
                          slice_type);
}

auto analyzer::string_as_slice(std::string_view text, types::type& slice_type) -> gir::value {
    // A constant slice reads the string in place, a mutable one gets a buffer of its own
    if (slice_type.is_constant()) { return string_slice(text, slice_type); }
    const std::string owned{text};
    auto&             ctx{comp_.ctx()};
    const auto&       slice{slice_type.get_data().as<types::slice>()};
    auto&      arr_type{ctx.get_array(types::mut::MUTABLE, true, owned.size(), slice.underlying)};
    const auto slot{builder_.emit_alloca(arr_type)};
    builder_
        .emit_store(gir::value{slot, arr_type},
                    constant(comp_.constants().intern(owned, arr_type), arr_type))
        .is_initializer = true;
    auto&      ptr_type{ctx.get_pointer(types::mut::MUTABLE, slice.underlying)};
    auto&      view_type{ctx.get_slice(types::mut::MUTABLE, true, slice.underlying)};
    auto&      usize_type{builtin(types::type_kind::USIZE)};
    const auto view{builder_.emit_alloca(view_type)};
    const auto elem0{
        builder_.emit_get_element_ptr(gir::value{slot, arr_type}, {usize_constant(0)}, ptr_type)};
    const auto ptr_field{builder_.emit_get_element_ptr(
        gir::value{view, view_type}, {usize_constant(SLICE_PTR_FIELD)}, ptr_type)};
    builder_.emit_store(gir::value{ptr_field, ptr_type}, gir::value{elem0, ptr_type})
        .is_initializer = true;
    const auto len_field{builder_.emit_get_element_ptr(
        gir::value{view, view_type}, {usize_constant(SLICE_LEN_FIELD)}, usize_type)};
    builder_.emit_store(gir::value{len_field, usize_type}, usize_constant(owned.size()))
        .is_initializer = true;
    return gir::value{builder_.emit_load(gir::value{view, view_type}, view_type), slice_type};
}

auto analyzer::emit_panic(std::string_view message, const source& src) -> result<void> {
    auto& ctx{comp_.ctx()};
    auto& message_type{ctx.get_slice(types::mut::CONSTANT, true, ctx.get_int(8, false))};
    return emit_panic(
        string_slice(message, message_type), comp_.location_of(u_, src).one_based(), src);
}

auto analyzer::emit_panic(const gir::value& message, source_location at, const source& src)
    -> result<void> {
    TRY(call_handler(PANIC_HANDLER, message, at, src));
    builder_.emit_unreachable();
    return {};
}

auto analyzer::call_handler(std::string_view  name,
                            const gir::value& message,
                            source_location   at,
                            const source&     src) -> result<void> {
    return call_handler(name, message, TRY(location_at(at, src)), src);
}

auto analyzer::call_handler(std::string_view  name,
                            const gir::value& message,
                            gir::value        location,
                            const source&     src) -> result<void> {
    const auto&             handler{*TRY(comp_.prelude_function(name, u_, src))};
    std::vector<gir::value> args;

    // Known text has no slice of its own yet
    const auto text{message.literal_opt<std::string>(comp_.constants())};
    args.emplace_back(text ? string_slice(*text, *message.type) : message);
    args.emplace_back(location);
    DISCARD(builder_.emit_call(handler.symbol, std::move(args), *handler.return_type));
    return {};
}

auto analyzer::location_at(source_location at, const source& src) -> result<gir::value> {
    auto& ctx{comp_.ctx()};
    auto& location_type{*TRY(comp_.prelude_type(SOURCE_LOCATION, u_, src))};
    auto& pool{comp_.constants()};
    auto& u32_type{ctx.get_int(32, false)};

    auto& path_type{ctx.get_slice(types::mut::CONSTANT, false, ctx.get_int(8, false))};
    std::vector<gir::value> location_args;
    location_args.emplace_back(
        constant(pool.intern(u_.source->path.string(), path_type), path_type));
    location_args.emplace_back(constant(pool.intern(u64{at.line}, u32_type), u32_type));
    location_args.emplace_back(constant(pool.intern(u64{at.column}, u32_type), u32_type));
    const auto location{
        builder_.emit_builtin_call("@src", std::move(location_args), location_type)};
    return gir::value{*location, location_type};
}

auto analyzer::guard(gir::value ok, std::string_view message, const source& src) -> result<void> {
    const auto pass{new_segment()};
    const auto fail{new_segment()};
    builder_.emit_cond_goto(std::move(ok), pass, fail);
    switch_to(fail);
    TRY(emit_panic(message, src));
    switch_to(pass);
    return {};
}

auto analyzer::check_not_null(const gir::value& ptr, const source& src) -> result<void> {
    if (!runtime_safety() || !ptr.type || ptr.type->get_kind() != types::type_kind::POINTER) {
        return {};
    }

    auto&      bool_type{builtin(types::type_kind::BOOL)};
    auto&      null_type{builtin(types::type_kind::NULLPTR)};
    const auto is_null{builder_.emit_binary(
        gir::instruction_kind::EQ,
        ptr,
        constant(comp_.constants().intern(ip::nullptr_value{}, null_type), null_type),
        bool_type)};
    // The failing edge comes first here
    const auto fail{new_segment()};
    const auto pass{new_segment()};
    builder_.emit_cond_goto(gir::value{is_null, bool_type}, fail, pass);
    switch_to(fail);
    TRY(emit_panic(gir::checks::NULL_DEREFERENCE, src));
    switch_to(pass);
    return {};
}

auto analyzer::check_active_field(const gir::value& union_address,
                                  u64               field,
                                  std::string_view  name,
                                  const source&     src) -> result<void> {
    if (!runtime_safety()) { return {}; }
    return guard(is_active_variant(union_address, field), gir::checks::inactive_field(name), src);
}

} // namespace ghoti::sema::analysis
