#include "arguments.hh"

#include <algorithm>
#include <ranges>
#include <string>

#include <fmt/format.h>
#include <gsl/span>
#include <stdx/types.hh>

#include "sema/analysis/helpers.hh"
#include "sema/uir/uir.hh"
#include "syntax/builtins.hh"

namespace ghoti::sema::analysis {

auto counted_arguments(const uir::module_t& m, uir::inst_id func) -> argument_count {
    argument_count count;
    record_reader  rec{m, m.data_of(func).pl.extra};
    for (const auto param : params_of(m, rec.body_field())) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str().skip_body();
        const bool defaulted{!p.body_field().empty()};
        const auto bits{p.u32_field()};
        if ((bits & flags::PARAM_SELF) != 0) { continue; }
        if ((bits & flags::PARAM_PACK) != 0) {
            count.open = true;
            continue;
        }
        ++count.most;
        if (!defaulted) { count.least = count.most; }
    }
    return count;
}

namespace {

// Whether evaluating `body` where it is declared gives what the call would have, unlike `@src()`
[[nodiscard]] auto reads_its_place(const module_t& m, gsl::span<const inst_id> body) -> bool {
    return std::ranges::any_of(body, [&](inst_id inst) {
        if (m.tag_of(inst) == tag::builtin) {
            record_reader rec{m, m.data_of(inst).pl.extra};
            const auto    which{static_cast<syntax::builtin_t>(rec.u32_field())};
            if (which == syntax::builtin_t::SRC) { return true; }
        }
        bool nested{false};
        uir::each_operand(
            m, inst, [](ref) {}, [&](auto inner) { nested = nested || reads_its_place(m, inner); });
        return nested;
    });
}

// Whether each parameter after the first `given` meets `holds`, given its default
template <typename Holds>
[[nodiscard]] auto every_left_off(const module_t& m, inst_id func, usize given, Holds&& holds)
    -> bool {
    record_reader rec{m, m.data_of(func).pl.extra};
    const auto    params{params_of(m, rec.body_field())};
    return std::ranges::all_of(params | std::views::drop(given), [&](inst_id param) {
        record_reader p{m, m.data_of(param).pl.extra};
        p.skip_str().skip_body();
        const auto fallback{p.body_field()};
        const auto bits{p.u32_field()};
        return (bits & flags::PARAM_PACK) != 0 ||
               holds(fallback, (bits & flags::PARAM_COMPTIME) != 0);
    });
}

} // namespace

auto is_literal_default(const module_t& m, gsl::span<const inst_id> body) -> bool {
    return !body.empty() && std::ranges::all_of(body, [&](inst_id inst) {
        switch (m.tag_of(inst)) {
        case tag::int_value:
        case tag::int_lit:
        case tag::float_lit:
        case tag::str:
        case tag::implicit_access:
        case tag::neg:             return true;
        case tag::yield:           {
            // One that gives an earlier parameter on isn't known before the call
            const auto given{as_inst(m.data_of(inst).un.operand)};
            return !given || std::ranges::contains(body, *given);
        }
        default: return false;
        }
    });
}

auto settles_defaults(const module_t& m, inst_id func, usize given) -> bool {
    return every_left_off(m, func, given, [&](gsl::span<const inst_id> fallback, bool known) {
        return !fallback.empty() && !reads_its_place(m, fallback) &&
               (known || is_literal_default(m, fallback));
    });
}

auto fills_defaults(const module_t& m, inst_id func, usize given) -> bool {
    return every_left_off(
        m, func, given, [](gsl::span<const inst_id> fallback, bool) { return !fallback.empty(); });
}

auto asks_its_place(const module_t& m, inst_id func, usize given) -> bool {
    return !every_left_off(m, func, given, [&](gsl::span<const inst_id> fallback, bool) {
        return !reads_its_place(m, fallback);
    });
}

auto wrong_count(const argument_count& count, usize given) -> std::string {
    const auto listed{[&] {
        if (count.open || count.least == count.most) { return fmt::format("{}", count.least); }
        const bool next{count.least + 1 == count.most};
        return fmt::format("{} {} {}", count.least, next ? "or" : "to", count.most);
    }()};
    const bool one{count.least == 1 && (count.open || count.most == 1)};
    return fmt::format("Expected {}{} argument{}, found {}",
                       count.open ? "at least " : "",
                       listed,
                       one ? "" : "s",
                       given);
}

} // namespace ghoti::sema::analysis
