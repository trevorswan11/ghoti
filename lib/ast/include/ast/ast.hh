#pragma once

#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/iterator.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/region.hh"
#include "ast/traits.hh"
#include "ast/visitor.hh"
#include "support/arena.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "syntax/interner.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::ast {

// `pool`/`locations`/`end_locations` are arena allocated for stable references
template <IndexableID ID, typename Data> struct data_pool_base {
    std::vector<gsl::not_null<Data*>>            pool;
    std::vector<gsl::not_null<source_location*>> locations;
    std::vector<gsl::not_null<source_location*>> end_locations;

    constexpr auto clear() noexcept -> void {
        pool.clear();
        locations.clear();
        end_locations.clear();
    }

    // `end_token` is the last token consumed while parsing this types
    constexpr auto emplace_back(ghoti::arena&          arena,
                                const syntax::token_t& start_token,
                                const syntax::token_t& end_token,
                                Data&&                 data) -> u64 {
        return emplace_back(arena,
                            source_info<syntax::token_t>::get(start_token),
                            end_token,
                            std::forward<Data>(data));
    }

    // For types whose span starts earlier than the token that tags their id
    constexpr auto emplace_back(ghoti::arena&          arena,
                                const source_location& start_loc,
                                const syntax::token_t& end_token,
                                Data&&                 data) -> u64 {
        const u64 index{pool.size()};
        pool.emplace_back(arena.make<Data>(std::forward<Data>(data)));
        locations.emplace_back(arena.make<source_location>(start_loc));
        end_locations.emplace_back(
            arena.make<source_location>(end_token.line, end_token.column + end_token.slice.size()));
        return index;
    }
};

template <typename ID, typename Data> struct data_pool : public data_pool_base<ID, Data> {};
template <typename Data> struct data_pool<node_id, Data> : public data_pool_base<node_id, Data> {
    std::vector<node_id> roots;
    std::vector<u8>      paren_depths;
    std::vector<node_id> ids; // every node's id in creation order, since ids carry a tag token

    // `end_token` is the last token consumed while parsing this node
    constexpr auto emplace_back(ghoti::arena&          arena,
                                const syntax::token_t& start_token,
                                const syntax::token_t& end_token,
                                Data&&                 data) -> u64 {
        return emplace_back(arena,
                            source_info<syntax::token_t>::get(start_token),
                            end_token,
                            std::forward<Data>(data));
    }

    // For nodes whose span starts earlier than the token that tags their node_id
    constexpr auto emplace_back(ghoti::arena&          arena,
                                const source_location& start_loc,
                                const syntax::token_t& end_token,
                                Data&&                 data) -> u64 {
        paren_depths.emplace_back(u8{0});
        return data_pool_base<node_id, Data>::emplace_back(
            arena, start_loc, end_token, std::forward<Data>(data));
    }

    constexpr auto clear() noexcept -> void {
        roots.clear();
        paren_depths.clear();
        ids.clear();
        data_pool_base<node_id, Data>::clear();
    }
};

// A collection of multiple AST tree structures
class AST {
  public:
    struct data_pool_sizes {
        usize nodes_size;
        usize types_size;
    };

  public:
    MAKE_UNALIASED_ITERATOR(std::vector<node_id>, nodes_.roots)

  public:
    AST()  = default;
    ~AST() = default;
    MAKE_MOVE_ONLY(AST)

    constexpr auto add_root(node_id id) -> void { nodes_.roots.emplace_back(id); }

    [[nodiscard]] constexpr auto get_pool_sizes() const noexcept -> data_pool_sizes {
        return {.nodes_size = nodes_.pool.size(), .types_size = explicit_types_.pool.size()};
    }

    template <NodeData Data>
    [[nodiscard]] constexpr auto add_node(const syntax::token_t& start_token,
                                          const syntax::token_t& end_token,
                                          Data&&                 data) -> node_id {
        constexpr auto kind{node_kind_of<Data>::value()};
        const auto     index{
            nodes_.emplace_back(get_arena(), start_token, end_token, std::forward<Data>(data))};
        auto& id{nodes_.ids.emplace_back(kind, start_token.type, index)};
        if (const auto builtin{start_token.type == syntax::token_type_t::BUILTIN
                                   ? syntax::builtin_from_name(start_token.slice)
                                   : stdx::none}) {
            id.set_builtin(*builtin);
        }
        return id;
    }

    // For infix nodes whose operator starts after the node's true span start
    template <NodeData Data>
    [[nodiscard]] constexpr auto add_node(const source_location& span_start,
                                          const syntax::token_t& tag_token,
                                          const syntax::token_t& end_token,
                                          Data&&                 data) -> node_id {
        constexpr auto kind{node_kind_of<Data>::value()};
        const auto     index{
            nodes_.emplace_back(get_arena(), span_start, end_token, std::forward<Data>(data))};
        return nodes_.ids.emplace_back(kind, tag_token.type, index);
    }

    template <ExplicitTypeData Data>
    [[nodiscard]] constexpr auto add_type(const syntax::token_t& start_token,
                                          const syntax::token_t& end_token,
                                          type_modifier          mod,
                                          Data&&                 data) -> explicit_type_id {
        constexpr auto   kind{explicit_type_kind_of<Data>::value()};
        const auto       index{explicit_types_.emplace_back(
            get_arena(), start_token, end_token, std::forward<Data>(data))};
        explicit_type_id id{kind, mod, start_token.type, index};
        if (const auto builtin{start_token.type == syntax::token_type_t::BUILTIN
                                   ? syntax::builtin_from_name(start_token.slice)
                                   : stdx::none}) {
            id.set_builtin(*builtin);
        }
        return id;
    }

    template <IndexableID ID>
    [[nodiscard]] constexpr auto location_of(ID id) const noexcept -> const source_location& {
        if constexpr (IndexableNodeID<ID>) {
            return *nodes_.locations[id.get_index()];
        } else {
            return *explicit_types_.locations[id.get_index()];
        }
    }

    // Where the node, or the written type, stored at `index` starts, for walks over every one
    [[nodiscard]] constexpr auto node_location_at(usize index) const noexcept
        -> const source_location& {
        return *nodes_.locations[index];
    }
    [[nodiscard]] constexpr auto type_location_at(usize index) const noexcept
        -> const source_location& {
        return *explicit_types_.locations[index];
    }
    [[nodiscard]] constexpr auto type_end_location_at(usize index) const noexcept
        -> const source_location& {
        return *explicit_types_.end_locations[index];
    }

    // The position just past the node's last token; see `data_pool_base::emplace_back`
    template <IndexableID ID>
    [[nodiscard]] constexpr auto end_location_of(ID id) const noexcept -> const source_location& {
        if constexpr (IndexableNodeID<ID>) {
            return *nodes_.end_locations[id.get_index()];
        } else {
            return *explicit_types_.end_locations[id.get_index()];
        }
    }

    // The region of a written `&'r T`
    [[nodiscard]] auto borrow_region_of(explicit_type_id id) const noexcept
        -> stdx::option<const region_name&> {
        return region_in(borrow_regions_, id);
    }
    auto set_borrow_region(explicit_type_id id, region_name region) -> void {
        borrow_regions_.insert_or_assign(id.get_index(), region);
    }

    // The region of a written `[]'r T`, which may itself be borrowed
    [[nodiscard]] auto slice_region_of(explicit_type_id id) const noexcept
        -> stdx::option<const region_name&> {
        return region_in(slice_regions_, id);
    }
    auto set_slice_region(explicit_type_id id, region_name region) -> void {
        slice_regions_.insert_or_assign(id.get_index(), region);
    }

    // The regions written after a type's name, as in `Words<'a>`, or the one in `dyn (I + 'a)`
    template <IndexableID ID>
    [[nodiscard]] auto region_args_of(ID id) const noexcept -> gsl::span<const region_name> {
        const auto& written{IndexableNodeID<ID> ? node_region_args_ : type_region_args_};
        const auto  found{written.find(id.get_index())};
        if (found == written.end()) { return {}; }
        return found->second;
    }
    template <IndexableID ID> auto set_region_args(ID id, std::vector<region_name> args) -> void {
        auto& written{IndexableNodeID<ID> ? node_region_args_ : type_region_args_};
        written.insert_or_assign(id.get_index(), std::move(args));
    }

    // How many redundant `( )` pairs enclosed this node in the source.
    [[nodiscard]] constexpr auto paren_depth_of(node_id id) const noexcept -> u8 {
        return nodes_.paren_depths[id.get_index()];
    }

    // Records one more `( )` pair around an already-added node.
    constexpr auto add_parenthesization(node_id id) noexcept -> void {
        nodes_.paren_depths[id.get_index()] += 1;
    }

    // Returns the node data at the provided id. Writes go through `get_as_mut`
    template <IndexableID ID>
    [[nodiscard]] constexpr auto operator[](ID id) const noexcept -> const auto& {
        if constexpr (IndexableNodeID<ID>) {
            return *nodes_.pool[id.get_index()];
        } else {
            return *explicit_types_.pool[id.get_index()];
        }
    }

    // Returns the casted node at the requested index
    template <typename Data, IndexableID ID>
    [[nodiscard]] constexpr auto get_as(ID id) const noexcept -> const Data& {
        ASSERT(id.template is<Data>(), "Illegal node data retrieval");
        return operator[](id).template as<Data>();
    }

    // Returns the casted node data at the requested index if present
    template <typename Data, IndexableID ID>
    [[nodiscard]] constexpr auto get_as_opt(ID id) const noexcept -> stdx::option<const Data&> {
        return operator[](id).template as_opt<Data>();
    }

    // Mutable access to a node's payload. Caller asserts the stored alternative.
    template <typename Data, IndexableNodeID ID> [[nodiscard]] auto get_as_mut(ID id) -> Data& {
        ASSERT(id.template is<Data>(), "Illegal node data retrieval");
        own_node(id.get_index());
        return nodes_.pool[id.get_index()]->template as<Data>();
    }

    // A copy sharing this tree's payloads, which must outlive it. New nodes and the payloads
    // sema rewrites live in `arena`.
    [[nodiscard]] auto borrow(ghoti::arena& arena) const -> AST;

    [[nodiscard]] constexpr auto get_roots(this auto&& self) noexcept -> auto& {
        return self.nodes_.roots;
    }

    // Every node in the tree, children before the parents that hold them
    [[nodiscard]] constexpr auto all_nodes() const noexcept -> gsl::span<const node_id> {
        return nodes_.ids;
    }

    // Calls `visit` with the `Data` of every explicit type that holds it
    template <typename Data, typename Visit> constexpr auto each_type(Visit&& visit) const -> void {
        for (const auto& type : explicit_types_.pool) {
            if (const auto held{type->template as_opt<Data>()}) { visit(*held); }
        }
    }

    // Every node holding `Data`, in creation order
    template <NodeData Data> [[nodiscard]] constexpr auto nodes_of() const noexcept {
        return nodes_.ids | std::views::filter([](node_id id) { return id.template is<Data>(); });
    }

    // Attaches a `///` doc comment, keyed by the span of the declared name it documents.
    auto attach_doc(source_span name_span, std::string text) -> void {
        doc_comments_.emplace_back(name_span, std::move(text));
    }

    [[nodiscard]] auto doc_for(source_span name_span) const noexcept
        -> stdx::option<std::string_view> {
        for (const auto& doc : doc_comments_) {
            if (doc.name_span == name_span) { return std::string_view{doc.text}; }
        }
        return stdx::none;
    }

    auto               set_module_doc(std::string text) -> void { module_doc_ = std::move(text); }
    [[nodiscard]] auto module_doc() const noexcept -> std::string_view { return module_doc_; }

    // `parser::consume` calls this before it parses; it must outlive the AST.
    auto set_arena(ghoti::arena& arena) -> void { interner_.emplace(arena); }
    auto get_arena() -> ghoti::arena& { return interner_->arena(); }

    // The returned view stays valid for as long as the bound arena.
    [[nodiscard]] auto intern(std::string_view text) -> std::string_view {
        ASSERT(interner_, "AST has no arena");
        return interner_->intern(text);
    }

    auto clear() noexcept -> void {
        nodes_.clear();
        explicit_types_.clear();
        doc_comments_.clear();
        module_doc_.clear();
        borrow_regions_.clear();
        slice_regions_.clear();
        type_region_args_.clear();
        node_region_args_.clear();
        if (interner_) { interner_->clear(); }
        shared_nodes_.clear();
    }

  private:
    struct doc_comment {
        source_span name_span;
        std::string text;
    };

    using region_map = ankerl::unordered_dense::map<usize, region_name>;

  private:
    [[nodiscard]] static auto region_in(const region_map& regions, explicit_type_id id) noexcept
        -> stdx::option<const region_name&> {
        const auto found{regions.find(id.get_index())};
        if (found == regions.end()) { return stdx::none; }
        return found->second;
    }

    // Copies a node still shared with the tree this one borrowed from into this tree's arena
    auto own_node(usize index) -> void {
        if (index >= shared_nodes_.size() || !shared_nodes_[index]) { return; }
        nodes_.pool[index]   = get_arena().make<node_variant>(*nodes_.pool[index]);
        shared_nodes_[index] = false;
    }

  private:
    data_pool<node_id, node_variant>          nodes_;
    data_pool<explicit_type_id, type_variant> explicit_types_;
    std::vector<doc_comment>                  doc_comments_;
    std::string                               module_doc_;
    stdx::option<syntax::string_interner>     interner_;
    // The regions a few types name, by the type's or the node's index
    region_map                                                    borrow_regions_;
    region_map                                                    slice_regions_;
    ankerl::unordered_dense::map<usize, std::vector<region_name>> type_region_args_;
    ankerl::unordered_dense::map<usize, std::vector<region_name>> node_region_args_;
    // Per node, whether its payload belongs to the tree this one was borrowed from
    std::vector<bool> shared_nodes_;
};

} // namespace ghoti::ast
