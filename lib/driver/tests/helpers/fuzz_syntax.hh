#pragma once

#include <array>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/ast/kind.hh"

namespace ghoti::tests::fuzz {

enum class fragment_kind : u8 {
    EXPRESSION,
    STATEMENT,
    // A top-level declaration, which moves between programs whole
    DECLARATION,
};

// Where a parsed node's text sits in its source, as byte offsets
struct node_span {
    usize          begin;
    usize          end;
    fragment_kind  kind;
    ast::node_kind node;
};

// Every node the parser built from `source`, including what it recovered around syntax errors
[[nodiscard]] auto node_spans(std::string_view source) -> std::vector<node_span>;

// Node texts from many programs, for edits that put one program's syntax into another
class fragment_pool {
  public:
    auto add(std::string_view source, const std::vector<node_span>& spans) -> void;

    // A fragment of `kind`, half the time one of the same node kind as `like` when there is one
    [[nodiscard]] auto pick(fragment_kind                kind,
                            stdx::option<ast::node_kind> like,
                            std::mt19937_64& rng) const -> stdx::option<std::string_view>;
    [[nodiscard]] auto size() const noexcept -> usize;

  private:
    std::array<std::vector<std::string>, 3>                                by_kind_;
    ankerl::unordered_dense::map<ast::node_kind, std::vector<std::string>> by_node_;
    ankerl::unordered_dense::set<std::string>                              seen_;
};

// One random edit to the syntax tree: replace, delete, duplicate, swap or wrap a node, or splice
// in a fragment from the pool. Returns the source unchanged when it has no usable nodes
[[nodiscard]] auto mutate_syntax(std::string_view              source,
                                 const std::vector<node_span>& spans,
                                 const fragment_pool&          pool,
                                 std::mt19937_64&              rng) -> std::string;

} // namespace ghoti::tests::fuzz
