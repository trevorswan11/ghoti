#pragma once

#include <string_view>
#include <vector>

#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema {

// What an unused name declares
enum class unused_kind : u8 {
    LOCAL,
    PARAMETER,
    DECLARATION,
    IMPORT,
};

// A name nothing in its scope spells again
struct unused_name {
    std::string_view name;
    unused_kind      kind;
    source_span      named;     // the name itself
    source_span      statement; // what removing it deletes, empty for a parameter
    bool             aliased{}; // an import spelled `as name`
};

// The unused locals, parameters, private top-level declarations and imports of `m`. Read from its
// tokens, so a use in an inactive `@cfg` arm or a test counts, and a name after a `.` doesn't. A
// name starting with `_` is never unused, and neither is anything `pub`, `extern`, `export` or
// `weak`, nor an import of std
[[nodiscard]] auto unused_names(const mod::module_t& m) -> std::vector<unused_name>;

} // namespace ghoti::sema
