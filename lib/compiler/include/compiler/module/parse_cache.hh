#pragma once

#include <filesystem>
#include <iterator>
#include <string>

#include <ankerl/unordered_dense.h>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/module/fingerprint.hh"
#include "compiler/module/source_loader.hh"
#include "compiler/syntax/error.hh"
#include "support/source_file.hh"

namespace ghoti::mod {

// Parses `source` into `ast`, allocating its payloads in `arena`. With `recover`, a syntax error
// costs only the statement it is in
[[nodiscard]] auto
parse_source(const source_file& source, ast::AST& ast, ghoti::arena& arena, bool recover = false)
    -> syntax::diagnostics;

// An editor's parsed files, kept across analyses so unchanged text is not parsed again. Each is
// parsed with recovery
class parse_cache {
  public:
    // One file's text and the tree parsed from it. Trees borrowed from `ast` keep it alive.
    struct entry {
        explicit entry(std::string text) : source{std::move(text)} {}
        ~entry() = default;
        MAKE_PINNED(entry);

        source_file         source;
        ghoti::arena        arena;
        ast::AST            ast;
        syntax::diagnostics diagnostics;
        // What importers see of the file when nothing reads its bodies at compile time
        fingerprints prints;
    };

  public:
    parse_cache() noexcept = default;
    ~parse_cache()         = default;
    MAKE_MOVE_ONLY(parse_cache);

    // The parse of `path` holding exactly `text`, parsing it on a miss
    [[nodiscard]] auto get(const std::filesystem::path& path,
                           std::string                  text,
                           stdx::option<file_stamp> stamp = stdx::none) -> stdx::rc<const entry>;

    // The parse of `path` when it was read from a disk file that still has `stamp`
    [[nodiscard]] auto find(const std::filesystem::path& path, const file_stamp& stamp) const
        -> stdx::option<stdx::rc<const entry>>;

    // Drops every entry whose path `keep` rejects
    template <typename Keep> auto retain(Keep&& keep) -> void {
        for (auto it{entries_.begin()}; it != entries_.end();) {
            it = keep(it->first) ? std::next(it) : entries_.erase(it);
        }
    }

    [[nodiscard]] auto size() const noexcept -> usize { return entries_.size(); }

  private:
    struct slot {
        stdx::rc<const entry>    parsed;
        stdx::option<file_stamp> stamp;
    };

  private:
    ankerl::unordered_dense::map<std::filesystem::path, slot> entries_;
};

} // namespace ghoti::mod
