#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/id.hh"
#include "compiler/module/text_shift.hh"
#include "compiler/syntax/token_type.hh"
#include "support/source_file.hh"

namespace ghoti::mod {

struct module_t;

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

// A body the interface fingerprint leaves out, with the declaration or test written around it
struct elided_body {
    ast::node_id owner;
    // The bytes its braces span
    usize start;
    usize end;
};

// The bodies `fingerprint` leaves out of the interface hash, in source order
[[nodiscard]] auto elided_bodies(const source_file&       source,
                                 const ast::AST&          ast,
                                 const comptime_read_set& read = {}) -> std::vector<elided_body>;

// A token of a module's text by the bytes it spans
struct lexed_token {
    syntax::token_type_t type;
    usize                start;
    usize                end;

    auto operator==(const lexed_token&) const noexcept -> bool = default;
};

using lexed_tokens = std::vector<lexed_token>;

// Every token of `text` but its comments
[[nodiscard]] auto lex_tokens(std::string_view text) -> lexed_tokens;
// The same over the tokens `module` already lexed
[[nodiscard]] auto lex_tokens(const module_t& module) -> lexed_tokens;

// The tokens of `text` given those of `old_text`, lexing only around where the two differ
[[nodiscard]] auto relex_tokens(std::string_view    old_text,
                                const lexed_tokens& old,
                                std::string_view    text) -> lexed_tokens;

// How one text of a module differs from another that holds the same interface
struct body_changes {
    // A body whose tokens differ, by the declaration or test written around it in the new AST
    struct body {
        ast::node_id owner;
        moved_body   at;
    };

    // In source order
    std::vector<body> bodies;
    // Every other token, which both texts hold
    std::vector<kept_token> kept;
};

// What changed from `before` to `after` when every token outside the bodies the interface
// fingerprint leaves out is the same. None when one differs, so the interface may have changed.
// `before_tokens` are `lex_tokens` of the old text
[[nodiscard]] auto changed_bodies(const source_file&       before,
                                  const ast::AST&          before_ast,
                                  const lexed_tokens&      before_tokens,
                                  const source_file&       after,
                                  const ast::AST&          after_ast,
                                  const comptime_read_set& read = {}) -> stdx::option<body_changes>;

// `read` names the functions whose bodies are hashed too, for being evaluated at compile time
[[nodiscard]] auto fingerprint(const source_file&       source,
                               const ast::AST&          ast,
                               const comptime_read_set& read = {}) -> fingerprints;

} // namespace ghoti::mod
