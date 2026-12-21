#pragma once

#include <filesystem>
#include <string_view>
#include <vector>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "compiler/module/sema/error.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema {

// What an unused name declares
enum class unused_kind : u8 {
    LOCAL,
    PARAMETER,
    DECLARATION,
    IMPORT,
    UNWRITTEN, // a `mut` name nothing writes to
};

// A name nothing in its scope spells again
struct unused_name {
    std::string_view name;
    unused_kind      kind;
    source_span      named;     // the name itself
    source_span      statement; // what removing it deletes, empty for a parameter
    bool             aliased{}; // an import spelled `as name`
    // The `mut` an unwritten name's own declaration spells, up to the name
    stdx::option<source_span> mut_keyword{};
};

// The unused locals, parameters, private top-level declarations and imports of `m`
[[nodiscard]] auto unused_names(const mod::module_t& m) -> std::vector<unused_name>;

// What an unused name reports, and where the name is
struct unused_report {
    diagnostic  report;
    source_span named;
};

// A report for each unused name of `m` with the fixes that remove or discard it
[[nodiscard]] auto unused_reports(const mod::module_t& m, gsl::span<const std::string_view> kept)
    -> std::vector<unused_report>;

// Whether `path` is in the folder of a library `modules` has loaded
[[nodiscard]] auto in_library(const mod::module_manager& modules, const std::filesystem::path& path)
    -> bool;

} // namespace ghoti::sema
