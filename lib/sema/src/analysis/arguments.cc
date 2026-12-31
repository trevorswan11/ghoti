#include "arguments.hh"

#include <string>

#include <fmt/format.h>
#include <stdx/types.hh>

#include "sema/analysis/helpers.hh"
#include "sema/uir/uir.hh"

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
