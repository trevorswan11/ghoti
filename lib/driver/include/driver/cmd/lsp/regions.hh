#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/rename.hh"
#include "module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// A region as its list declares it, and each place that names it
struct declared_region {
    std::string_view              name; // without its `'`
    source_span                   at;
    source_span                   scope;    // what its list is in force over
    std::vector<std::string_view> bounds{}; // what it outlives
    std::vector<source_span>      uses{};
};

// The regions of one file, read from its tokens so that a file still being typed has them
class region_table {
  public:
    explicit region_table(std::string_view source);

    // The declared region written at `target`, which may be right after it
    [[nodiscard]] auto declared_at(source_location target) const
        -> stdx::option<const declared_region&>;
    // Whether `'static` or `'self` is written there, which no list declares
    [[nodiscard]] auto reserved_at(source_location target) const -> stdx::option<std::string_view>;
    // Each place that names the region written at `target`, its declaration first
    [[nodiscard]] auto written_at(source_location target) const -> std::vector<source_span>;
    // What is in force at `target`, the innermost first
    [[nodiscard]] auto in_force(source_location target) const
        -> std::vector<gsl::not_null<const declared_region*>>;
    // Whether `target` is directly in the body of a struct or a union, whose fields may own memory
    [[nodiscard]] auto among_fields(source_location target) const -> bool;
    // Why `declared` can't be called `name`, when it can't
    [[nodiscard]] auto rename_conflict(const declared_region& declared, std::string_view name) const
        -> stdx::option<std::string>;

  private:
    struct named {
        std::string_view name;
        source_span      at;
    };

  private:
    std::vector<declared_region> declared_;
    std::vector<named>           reserved_;
    std::vector<source_span>     bodies_;    // of structs and unions
    std::vector<source_span>     functions_; // the bodies of functions
};

// The regions that may be named at `target`, for a completion whose place is a `REGION`
[[nodiscard]] auto region_completions(const mod::module_t&      module,
                                      source_location           target,
                                      const completion_context& context) -> json;

// The highlights of the region written at `target`, null when none is
[[nodiscard]] auto region_highlights(const mod::module_t& module, source_location target) -> json;

// The region a rename is of, by its name without the `'`
struct region_rename {
    std::string              name;
    source_span              origin; // the name under the cursor
    source_location          declared;
    std::vector<source_span> written{};
};
// The region at `target`, none for anything else, or why it can't be renamed
[[nodiscard]] auto region_rename_at(const mod::module_t& module, source_location target)
    -> stdx::result<stdx::option<region_rename>, std::string>;
// The edits calling it `new_name`, which may be written with its `'`
[[nodiscard]] auto region_rename_edits(const mod::module_t& module,
                                       const region_rename& region,
                                       std::string_view     new_name)
    -> stdx::result<std::vector<rename_edit>, std::string>;

// What `'static` and `'self` stand for
[[nodiscard]] auto reserved_region_doc(std::string_view name) noexcept -> std::string_view;

} // namespace ghoti::lsp
