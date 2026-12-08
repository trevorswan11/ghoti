#pragma once

#include <string>

#include <ankerl/unordered_dense.h>
#include <stdx/hash.hh>
#include <stdx/types.hh>

#include "compiler/ast/ast.hh"
#include "support/source_file.hh"

namespace ghoti::mod {

// The names of a module's functions whose bodies something evaluated at compile time
using comptime_read_set = ankerl::unordered_dense::
    set<std::string, stdx::string_transparent_hash, stdx::string_transparent_eq>;

// What a module's importers can see of it, hashed from its tokens so layout never matters
struct fingerprints {
    // Every token but the bodies of tests and of plain functions nothing reads at compile time
    u64 interface{0};
    // Every impl's header and every derive, which reach modules that don't import this one
    u64 impls{0};

    auto operator==(const fingerprints&) const noexcept -> bool = default;
};

// `read` names the functions whose bodies are hashed too, for being evaluated at compile time
[[nodiscard]] auto fingerprint(const source_file&       source,
                               const ast::AST&          ast,
                               const comptime_read_set& read = {}) -> fingerprints;

} // namespace ghoti::mod
