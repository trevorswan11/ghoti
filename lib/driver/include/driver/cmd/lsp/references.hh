#pragma once

#include <filesystem>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/span>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/module/module.hh"
#include "compiler/sema/index.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// The symbol as `manager` holds it now: one declared in a module since revised is found again in
// the revision, by its key
[[nodiscard]] auto current_symbol(const mod::module_manager&     manager,
                                  const sema::index::symbol_ref& symbol)
    -> stdx::option<sema::index::symbol_ref>;

// The symbol the name at `target` stands for
[[nodiscard]] auto symbol_at(const mod::module_manager& manager,
                             const mod::module_t&       module,
                             source_location target) -> stdx::option<sema::index::symbol_ref>;

// Where a symbol's name is written
[[nodiscard]] auto location_of(const sema::index::symbol_ref& symbol) -> located_span;

// Resolves the name at `target` to where its symbol is declared. A name that stands for no
// symbol, like `.len`, is its own
[[nodiscard]] auto definition_location_at(const mod::module_t& module, source_location target)
    -> stdx::option<located_span>;

// The same in the text each file has in `manager`, which a module under a revision may not hold
[[nodiscard]] auto definition_location_at(const mod::module_manager& manager,
                                          const mod::module_t&       module,
                                          source_location target) -> stdx::option<located_span>;

// Every use of each symbol in a module graph, found in one pass over its names
class reference_index {
  public:
    explicit reference_index(const mod::module_manager& manager);

    // The references to `symbol`, not including its declaration, each listed once
    [[nodiscard]] auto uses_of(const sema::index::symbol_ref& symbol) const
        -> gsl::span<const located_span>;
    // The same for the symbol whose name is written at `definition`
    [[nodiscard]] auto uses_of(const mod::module_manager& manager,
                               const located_span&        definition) const
        -> gsl::span<const located_span>;

  private:
    // A symbol whatever module object holds it: its file and its key there
    struct symbol_id {
        std::filesystem::path path;
        u64                   key;

        [[nodiscard]] auto operator==(const symbol_id&) const noexcept -> bool = default;
    };

    struct symbol_id_hash {
        [[nodiscard]] static auto operator()(const symbol_id& id) noexcept -> u64 {
            return stdx::hasher{std::filesystem::hash_value(id.path)}.combine(id.key).finalize();
        }
    };

  private:
    [[nodiscard]] static auto id_of(const sema::index::symbol_ref& symbol) -> symbol_id;

  private:
    ankerl::unordered_dense::map<symbol_id, std::vector<located_span>, symbol_id_hash> uses_;
};

// Every reference to `symbol` across every module in `manager`, not including the declaration
// itself. A query that asks more than once should build a `reference_index`
[[nodiscard]] auto find_references(const mod::module_manager&     manager,
                                   const sema::index::symbol_ref& symbol)
    -> std::vector<located_span>;

// The same for the symbol whose name is written at `definition`
[[nodiscard]] auto find_references(const mod::module_manager& manager,
                                   const located_span& definition) -> std::vector<located_span>;

} // namespace ghoti::lsp
