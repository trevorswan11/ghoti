#pragma once

#include <string>
#include <string_view>

#include <stdx/option.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/index.hh"
#include "compiler/sema/type.hh"

namespace ghoti::lsp {

// What the index knows of one symbol, gathered once for whatever renders it
struct symbol_record {
    std::string_view               name;
    sema::index::symbol_kind       kind;
    stdx::option<sema::type&>      type{};        // What analysis typed the declared name as
    stdx::option<std::string_view> value{};       // What a constant evaluated to
    stdx::option<std::string_view> doc{};         // Its `///` comment
    stdx::option<std::string>      deprecation{}; // The `@[deprecated]` message, empty with none
    std::string                    container{};   // `Box.scaled` for `by` in `Box.scaled.by`
    bool                           is_public{false};
};

// The record of `symbol`, none for a name its module's syntax doesn't declare
[[nodiscard]] auto record_of(const sema::index::symbol_ref& symbol) -> stdx::option<symbol_record>;

} // namespace ghoti::lsp
