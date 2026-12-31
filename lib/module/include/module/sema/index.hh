#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "ast/id.hh"
#include "support/diagnostic.hh"

namespace ghoti::mod { struct module_t; } // namespace ghoti::mod

namespace ghoti::sema::index {

// What a declared name is, as its declaration writes it
enum class symbol_kind : u8 {
    CONSTANT,
    VARIABLE,
    PARAMETER,
    FIELD,
    VARIANT,
    INTERFACE_MEMBER,
    BINDING, // a capture like `|v|`, or a name a pattern binds
    CAPTURE, // a closure's `|n = e|`
    LABEL,
    IMPORT,
};

// A name a module declares
struct symbol {
    ast::node_id                        name;
    symbol_kind                         kind;
    stdx::option<ast::node_id>          decl{};
    stdx::option<ast::explicit_type_id> annotation{};
    // The symbol whose declaration this one is written in
    stdx::option<u32> container{};
    // The scope it's declared in, none at the module's top level
    stdx::opt_size scope{};
    // Hashes the path of names down to this one, so it holds while edits only move the declaration
    u64 key{0};
};

// Every name a module's syntax declares, each under the declarations that hold it
class symbol_table {
  public:
    symbol_table() = default;
    explicit symbol_table(const mod::module_t& m);

    [[nodiscard]] auto all() const noexcept -> gsl::span<const symbol> { return symbols_; }
    [[nodiscard]] auto find(ast::node_id name) const -> stdx::option<const symbol&>;
    [[nodiscard]] auto find(u64 key) const -> stdx::option<const symbol&>;

    // The key of the symbol `name` declares, or one made of its position when it declares none
    [[nodiscard]] auto key_of(const mod::module_t& m, ast::node_id name) const -> u64;

    // `Box.new.w`: the names from the module's top level down to the symbol
    [[nodiscard]] auto path_of(const mod::module_t& m, const symbol& s) const -> std::string;

    // The symbol whose declaration holds `at` most closely, which a name at `at` is written in
    [[nodiscard]] auto enclosing(source_location at) const -> stdx::option<const symbol&>;
    // The symbols declared directly in `s`'s declaration: a type's fields and members
    [[nodiscard]] auto children(const symbol& s) const -> std::vector<gsl::not_null<const symbol*>>;
    // The symbol `s` is declared in
    [[nodiscard]] auto container(const symbol& s) const -> stdx::option<const symbol&>;
    // The names a bare identifier at `at` can stand for, the nearest scope's first
    [[nodiscard]] auto visible_at(const mod::module_t& m, source_location at) const
        -> std::vector<gsl::not_null<const symbol*>>;

  private:
    // A declaration or a block that holds names
    struct scope {
        source_span       span;    // Where it's written
        stdx::option<u32> symbol;  // The symbol it declares if it does
        stdx::opt_size    parent;  // The scope around it
        bool              ordered; // Whether a name is visible only after it's declared
    };

  private:
    std::vector<scope>                       scopes_; // by where each starts, outer before inner
    std::vector<symbol>                      symbols_;
    ankerl::unordered_dense::map<usize, u32> by_name_; // a name node's index to its symbol
    ankerl::unordered_dense::map<u64, u32>   by_key_;
};

// A declared name, in the module that declares it
struct symbol_ref {
    gsl::not_null<const mod::module_t*> owner;
    ast::node_id                        name;

    [[nodiscard]] auto operator==(const symbol_ref& other) const noexcept -> bool {
        return owner == other.owner && name.get_index() == other.name.get_index();
    }
};

// A name as it's written: an expression's identifier, or a type's
using written_name = stdx::variant<ast::node_id, ast::explicit_type_id>;

// One name in a module's text and the symbol it stands for, which a name like `.len` has none of
struct occurrence {
    written_name             written;
    source_span              span;
    stdx::option<symbol_ref> symbol{};
    // Whether it is an operator that calls the symbol, which a rename leaves as it is
    bool is_operator{false};

    [[nodiscard]] auto node() const noexcept -> stdx::option<ast::node_id> {
        return written.as_opt<ast::node_id>().transform([](const auto& id) { return id; });
    }
};

// A type's size and alignment in bytes on the analyzed target
struct shown_layout {
    u64 size;
    u64 align;
};

// What a call of an `async fn`, `gen fn` or `async gen fn` gives, as hover shows it
struct shown_future {
    std::string output;
    u64         size;
    bool        is_async;
    bool        is_stream{false};
};

// Keeps the longer of two descriptions, so the order they come in never matters
auto keep_fuller(std::string& held, std::string shown) -> void;

// What analysis found out about the names in one module
class module_index {
  public:
    // The leading arguments a call left out, after the `first` ones it does write
    struct left_out_arguments {
        usize count{0};
        usize first{0};
    };
    // What a leading parameter that a call didn't write turned out to be, and what said so
    struct settled_parameter {
        std::string name;
        std::string value;
        bool        by_default{false};

        auto operator==(const settled_parameter&) const noexcept -> bool = default;
    };

  public:
    // Records a name, replacing what an earlier record said of the same text
    auto add(occurrence found) -> void { occurrences_.emplace_back(std::move(found)); }
    // Records what the step `member` of a pattern names, which is written nowhere of its own
    auto add_step(ast::node_id member, symbol_ref symbol) -> void {
        steps_.insert_or_assign(member.get_index(),
                                occurrence{.written = member, .span = {}, .symbol = symbol});
    }

    // Orders the names by position, each kept once, and reads the module's declarations
    auto finish(const mod::module_t& m) -> void;

    // Adds the names of `older` this index has nothing at, as a module carried over an edit does
    auto adopt(std::vector<occurrence> older, const mod::module_t& m) -> void;

    [[nodiscard]] auto occurrences() const noexcept -> gsl::span<const occurrence> {
        return occurrences_;
    }
    // The name whose text holds `target`
    [[nodiscard]] auto at(source_location target) const -> stdx::option<const occurrence&>;
    // The record for the name node `id`, once the index is finished
    [[nodiscard]] auto of(ast::node_id id, const mod::module_t& m) const
        -> stdx::option<const occurrence&>;
    [[nodiscard]] auto of(ast::explicit_type_id id, const mod::module_t& m) const
        -> stdx::option<const occurrence&>;

    [[nodiscard]] auto symbols() const noexcept -> const symbol_table& { return symbols_; }

    // Records what the constant declared at the name node `name` evaluated to, as hover shows it
    auto               set_value(ast::node_id name, std::string shown) -> void;
    [[nodiscard]] auto value_of(ast::node_id name) const -> stdx::option<std::string_view>;
    // Records the layout of the type declared at the name node `name`
    auto               set_layout(ast::node_id name, shown_layout layout) -> void;
    [[nodiscard]] auto layout_of(ast::node_id name) const -> stdx::option<shown_layout>;
    // Records what a call of the `async fn` or `gen fn` declared at the name node `name` gives
    auto               set_future(ast::node_id name, shown_future future) -> void;
    [[nodiscard]] auto future_of(ast::node_id name) const -> stdx::option<const shown_future&>;
    // Records what the result of the function named at `name` borrows from, by any of its instances
    auto               set_borrows(ast::node_id name, std::string shown) -> void;
    [[nodiscard]] auto borrows_of(ast::node_id name) const -> stdx::option<std::string_view>;
    // Takes each value, layout and future of `older` this index lacks, at the node `now_at` says
    auto adopt_values(const module_index&                               older,
                      const ankerl::unordered_dense::map<usize, usize>& now_at) -> void;

    // Whether `pass` types the node: the first pass keeps it unless one `takes` it over
    [[nodiscard]] auto claim(usize node, u32 pass, bool takes = false) -> bool;

    // Records that the end of its scope drops the local declared at `node`, or only `sometimes`
    auto note_dropped(usize node, bool sometimes) -> void {
        auto& noted{dropped_.try_emplace(node, sometimes).first->second};
        noted = noted || sometimes;
    }
    // Whether the local declared at `node` is dropped only sometimes, none if it never is
    [[nodiscard]] auto dropped(usize node) const -> stdx::option<bool> {
        const auto found{dropped_.find(node)};
        return found == dropped_.end() ? stdx::none : stdx::option<bool>{found->second};
    }
    // Records them for the call whose callee is named at `node`
    auto note_settled(usize node, std::vector<settled_parameter> settled) -> void {
        settled_.insert_or_assign(node, std::move(settled));
    }
    [[nodiscard]] auto settled(usize node) const -> gsl::span<const settled_parameter> {
        const auto found{settled_.find(node)};
        return found == settled_.end() ? gsl::span<const settled_parameter>{} : found->second;
    }
    auto note_left_out(usize node, left_out_arguments left) -> void {
        left_out_.insert_or_assign(node, left);
    }
    [[nodiscard]] auto left_out(usize node) const -> left_out_arguments {
        const auto found{left_out_.find(node)};
        return found == left_out_.end() ? left_out_arguments{} : found->second;
    }
    // A name typed in a generic's instance, which another instance could type differently
    auto               note_per_instance(usize node) -> void { per_instance_.insert(node); }
    [[nodiscard]] auto per_instance(usize node) const -> bool {
        return per_instance_.contains(node);
    }

  private:
    auto order() -> void;

  private:
    std::vector<occurrence>                         occurrences_;
    ankerl::unordered_dense::map<usize, occurrence> steps_;
    symbol_table                                    symbols_;
    std::vector<u32> typed_by_; // per node, the pass that typed it, none when zero
    // Per constant's name node, the value it evaluated to
    ankerl::unordered_dense::map<usize, std::string> values_;
    ankerl::unordered_dense::set<usize>              per_instance_;
    // Per local's declaration, whether something may move it before its scope drops it
    ankerl::unordered_dense::map<usize, bool> dropped_;
    // Per call, how many leading arguments it left out
    ankerl::unordered_dense::map<usize, left_out_arguments> left_out_;
    // What each such call left to be settled, by the name it calls
    ankerl::unordered_dense::map<usize, std::vector<settled_parameter>> settled_;
    // Per type declaration's name node, its layout
    ankerl::unordered_dense::map<usize, shown_layout> layouts_;
    // Per `async fn` or `gen fn` declaration's name node, what a call gives
    ankerl::unordered_dense::map<usize, shown_future> futures_;
    // Per function declaration's name node, what its result borrows from
    ankerl::unordered_dense::map<usize, std::string> borrows_;
};

// The span a written name's own identifier covers: a `m.T` type's is its member's
[[nodiscard]] auto name_span(const mod::module_t& m, const written_name& written)
    -> stdx::option<source_span>;

} // namespace ghoti::sema::index
