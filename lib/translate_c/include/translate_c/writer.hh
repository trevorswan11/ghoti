#pragma once

#include <functional>
#include <string>
#include <string_view>

#include "translate_c/model.hh"

namespace ghoti::translate_c {

struct write_options {
    // The line the output opens with, saying what it was translated from and for
    std::string banner{};
    // The library every `extern` declaration is linked from, none named when empty
    std::string library{};
    // Whether each record's size, alignment and field offsets are asserted to be what C's are
    bool layout_checks{true};
    // Whether a name can't be written bare in ghoti, so it is quoted as `@"name"`
    std::function<bool(std::string_view)> is_reserved{};
};

// The ghoti source declaring what `translated` holds, not yet formatted
[[nodiscard]] auto write(const module_t& translated, const write_options& options) -> std::string;

} // namespace ghoti::translate_c
