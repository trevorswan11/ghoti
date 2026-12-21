#include "compiler/types/valid_range.hh"

#include <algorithm>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/big_int.hh"
#include "support/int128.hh"

namespace ghoti::types {

auto covering_range(gsl::span<const big_int> values, u16 bits) -> stdx::option<valid_range> {
    if (values.empty() || bits == 0 || bits > 128) { return stdx::none; }
    const valid_range whole{.start = 0, .end = 0, .bits = bits};
    std::vector<u128> held;
    held.reserve(values.size());
    for (const auto& value : values) {
        const auto wide{value.to_i128()};
        const auto unsigned_wide{value.to_u128()};
        if (!wide && !unsigned_wide) { return stdx::none; }
        held.emplace_back((wide ? static_cast<u128>(*wide) : *unsigned_wide) & whole.mask());
    }
    std::ranges::sort(held);

    // The range starts just past the widest run of values the enum leaves out
    usize first{0};
    u128  widest{(held.front() - held.back() - 1) & whole.mask()};
    for (usize i{1}; i < held.size(); ++i) {
        const auto gap{held[i] - held[i - 1] - 1};
        if (gap > widest) {
            widest = gap;
            first  = i;
        }
    }

    const auto last{first == 0 ? held.size() - 1 : first - 1};
    return valid_range{.start = held[first], .end = held[last], .bits = bits};
}

} // namespace ghoti::types
