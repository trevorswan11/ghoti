#include "compiler/gir/instruction.hh"

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <gsl/span>
#include <magic_enum/magic_enum.hpp>
#include <stdx/enum.hh>
#include <stdx/fixed/enum_map.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/types/ip/pool.hh"
#include "compiler/types/numbers.hh"
#include "compiler/types/type.hh"
#include "support/float128.hh"
#include "support/string_utils.hh"

namespace ghoti::gir {

auto asm_template(std::string_view src) -> std::string {
    std::string out;
    out.reserve(src.size());
    for (usize i{0}; i < src.size(); ++i) {
        const char c{src[i]};
        if (c == '$') {
            out += "$$";
            continue;
        }
        if (c == '%' && i + 1 < src.size()) {
            const char next{src[i + 1]};
            if (next == '%') {
                out += '%';
                ++i;
                continue;
            }
            if (next >= '0' && next <= '9') {
                out += '$';
                continue;
            }
        }
        out += c;
    }
    return out;
}

auto value::constant(ip::pool& pool, ip::value_data payload, stdx::option<types::type&> t)
    -> value {
    if (auto f{payload.as_opt<f128>()}; f && t) { *f = types::fit_float(*f, *t); }
    return value{pool.intern(std::move(payload), t), t};
}

auto value::type_constant(ip::pool&                  pool,
                          stdx::option<types::type&> denoted,
                          stdx::option<types::type&> t) -> value {
    if (denoted) { return value{denoted->get_ip_index(), t}; }
    return value{pool.intern(ip::no_type_value{}, t), t};
}

auto value::retyped(ip::pool& pool, stdx::option<types::type&> t) const -> value {
    if (is_local() || pool.is_type(constant_index())) { return value{data, t}; }
    return constant(pool, pool.value_at(constant_index()).data, t);
}

namespace {

constexpr auto INSTRUCTION_KIND_NAMES{[] {
    stdx::fixed::enum_map<instruction_kind, string_utils::fixed_str<32>> map{};
    for (const auto kind : stdx::enum_range<instruction_kind>()) {
        map[kind] = string_utils::lowercase_str<32>(magic_enum::enum_name(kind));
    }
    return map;
}()};

} // namespace

auto instruction_kind_name(instruction_kind kind) noexcept -> std::string_view {
    return INSTRUCTION_KIND_NAMES[kind].view();
}

auto instruction_draft::settle(ghoti::arena& arena) const -> instruction {
    const auto given{operands.view()};
    const auto kept{make_uninit_span<value>(arena, given.size())};
    std::ranges::uninitialized_copy(given, kept);

    stdx::option<std::string_view> name;
    if (callee_name) {
        const auto text{arena.make_span<char>(callee_name->size())};
        std::ranges::copy(*callee_name, text.begin());
        name = std::string_view{text.data(), text.size()};
    }

    stdx::option<const inline_asm&> assembly;
    if (asm_info) { assembly = *arena.make<inline_asm>(*asm_info); }

    return {
        .kind              = kind,
        .type              = type,
        .result            = result,
        .operands          = gsl::span<value>{kept.data(), kept.size()},
        .target_segment    = target_segment,
        .true_segment      = true_segment,
        .false_segment     = false_segment,
        .callee_name       = name,
        .destination       = destination,
        .location          = location,
        .scope             = scope,
        .asm_info          = assembly,
        .is_const          = is_const,
        .is_initializer    = is_initializer,
        .is_checked        = is_checked,
        .is_saturating     = is_saturating,
        .align             = align,
        .explicit_volatile = explicit_volatile,
        .atomic_op         = atomic_op,
        .atomic_order      = atomic_order,
        .atomic_fail_order = atomic_fail_order,
        .alignment         = alignment,
        .lane_op           = lane_op,
        .variant           = variant,
    };
}

} // namespace ghoti::gir
