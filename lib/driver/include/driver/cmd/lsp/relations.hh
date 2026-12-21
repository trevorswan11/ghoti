#pragma once

#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/id.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "driver/cmd/lsp/references.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

// How a name is used where it's written
enum class use_kind : u8 {
    DECLARATION,
    READ,
    WRITE,
    CALL,
    TYPE,
};

// How each name of one module is used, read from its syntax
class use_kinds {
  public:
    explicit use_kinds(const mod::module_t& module);

    [[nodiscard]] auto of(const sema::index::occurrence& name) const -> use_kind;

  private:
    gsl::not_null<const mod::module_t*> module_;
    ankerl::unordered_dense::set<usize> called_;  // the name nodes a call calls
    ankerl::unordered_dense::set<usize> written_; // the name nodes an assignment or a step writes
};

// One `impl` block: the interface it implements, if it names one, and the type it's for
struct impl_block {
    gsl::not_null<const mod::module_t*>   owner;
    ast::node_id                          block;
    stdx::option<sema::index::symbol_ref> interface;
    stdx::option<sema::index::symbol_ref> target;
};

// A call of a symbol and the declaration the call is written in
struct call_site {
    located_span                          at;
    stdx::option<sema::index::symbol_ref> caller;
};

// How the symbols of a module graph relate through its `impl` blocks, found in one pass
class relation_index {
  public:
    explicit relation_index(const mod::module_manager& manager);

    // The blocks implementing the interface `symbol` declares
    [[nodiscard]] auto impls_of(const sema::index::symbol_ref& symbol) const
        -> gsl::span<const impl_block>;
    // The blocks written for the type `symbol` declares
    [[nodiscard]] auto impls_for(const sema::index::symbol_ref& symbol) const
        -> gsl::span<const impl_block>;

    // What implements `symbol`: block targets for an interface, or matching members for its items
    [[nodiscard]] auto implementations_of(const sema::index::symbol_ref& symbol) const
        -> std::vector<located_span>;
    // The method each `impl` block writes for the interface member `symbol`
    [[nodiscard]] auto implementing_members(const sema::index::symbol_ref& symbol) const
        -> std::vector<sema::index::symbol_ref>;

  private:
    using blocks = std::vector<impl_block>;

  private:
    ankerl::unordered_dense::map<symbol_id, blocks, symbol_id_hash> by_interface_;
    ankerl::unordered_dense::map<symbol_id, blocks, symbol_id_hash> by_target_;
};

// The interface member that `symbol`, a member an `impl` block writes, implements
[[nodiscard]] auto interface_member_of(const mod::module_manager&     manager,
                                       const sema::index::symbol_ref& symbol)
    -> stdx::option<sema::index::symbol_ref>;

// Where `symbol` is called, each with the declaration the call is written in
[[nodiscard]] auto callers_of(const mod::module_manager&     manager,
                              const reference_index&         references,
                              const sema::index::symbol_ref& symbol) -> std::vector<call_site>;

} // namespace ghoti::lsp
