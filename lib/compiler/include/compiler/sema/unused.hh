#pragma once

#include <filesystem>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/error.hh"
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

// The unused locals, parameters, private top-level declarations and imports of `m`
[[nodiscard]] auto unused_names(const mod::module_t& m) -> std::vector<unused_name>;

// What an unused name reports, and where the name is
struct unused_report {
    diagnostic  report;
    source_span named;
};

// A report for each unused name of `m` with the fixes that remove or discard it, bar the
// declarations named in `kept`. None for start, or while `m` has syntax errors
[[nodiscard]] auto unused_reports(const mod::module_t& m, gsl::span<const std::string_view> kept)
    -> std::vector<unused_report>;

// Whether `path` is in the folder of a library `modules` has loaded
[[nodiscard]] auto in_library(const mod::module_manager& modules, const std::filesystem::path& path)
    -> bool;

} // namespace ghoti::sema
