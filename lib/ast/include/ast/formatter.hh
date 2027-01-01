#pragma once

#include <functional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "ast/ast.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "ast/traits.hh"
#include "ast/type.hh"
#include "support/diagnostic.hh"
#include "syntax/doc.hh"

namespace ghoti::ast {

class formatter {
  public:
    explicit formatter(const AST&       ast,
                       std::ostream&    out,
                       u16              max_width     = 100,
                       u16              indent_spaces = 4,
                       std::string_view source        = {}) noexcept
        : out_{out}, ast_{ast}, max_width_{max_width}, indent_spaces_{indent_spaces},
          source_{source} {
        init_trivia();
    }

    auto format() -> void;

    // `ast`, parsed from `source`, formatted to what formatting its own output would leave as is
    [[nodiscard]] static auto
    settled(const AST& ast, std::string_view source, u16 max_width = 100, u16 indent_spaces = 4)
        -> std::string;
    // The same, found by parsing and formatting the output until it stops changing
    [[nodiscard]] static auto settled_by_reparsing(const AST&       ast,
                                                   std::string_view source,
                                                   u16              max_width = 100,
                                                   u16 indent_spaces          = 4) -> std::string;

  private:
    // Whether a list is kept broken, with the source's list a layout names if it breaks it
    struct list_break {
        bool                               forced{false};
        stdx::option<syntax::written_list> list{};

        list_break(bool forced = false, stdx::option<syntax::written_list> list = {}) noexcept
            : forced{forced}, list{std::move(list)} {}
        operator bool() const noexcept { return forced; }
    };

    using broken_lists =
        ankerl::unordered_dense::set<syntax::written_list, syntax::written_list::hasher>;

    struct comment_item {
        std::string_view text;
        usize            line;
        usize            col;
        bool             is_trailing{false};
        bool             is_leading_blank{false};
        bool             is_trailing_blank{false}; // a blank line before the token after it
        bool             consumed{false};
    };

    // A source's comments and line starts, which every layout of it reads alike
    struct trivia {
        std::vector<comment_item> comments;
        std::vector<usize>        line_starts;
    };

    // A `delimited` list's items with their comments, `trailers` lining up with `items`
    struct commented_items {
        std::vector<syntax::doc_id> items;
        std::vector<syntax::doc_id> trailers;
        bool                        has_comments{false}; // or kept blank lines, which break it too
    };

    // A `// ghoti fmt: off` region over a run of list items, kept as its original source lines
    struct verbatim_region {
        syntax::doc_id doc;      // leading comments, the author's blank line, then the source
        usize          items;    // list items it covers, starting at the one it was found before
        usize          end_line; // last source line it covers
    };

    // How a call's arguments may hug its parentheses
    struct call_hug {
        bool lone_aggregate{false}; // The only argument ends in an aggregate literal
        bool lone_bracket{false};   // The only argument opens with a bracket
        bool last_aggregate{false}; // Several arguments, the last ending in an aggregate literal
    };

  private:
    // Formats with `reused` in place of lexing `source` for its comments again
    formatter(const AST&       ast,
              std::ostream&    out,
              u16              max_width,
              u16              indent_spaces,
              std::string_view source,
              trivia           reused) noexcept
        : out_{out}, ast_{ast}, max_width_{max_width}, indent_spaces_{indent_spaces},
          source_{source}, comments_{std::move(reused.comments)},
          line_starts_{std::move(reused.line_starts)} {}

    // This layout's trivia, as it was before any comment was placed
    [[nodiscard]] auto take_trivia() noexcept -> trivia {
        for (auto& comment : comments_) { comment.consumed = false; }
        return {std::move(comments_), std::move(line_starts_)};
    }

    // A list's trailing comma as the source wrote it, or as an earlier layout would have
    [[nodiscard]] auto written(const bool& trailing_comma) const -> list_break {
        const syntax::written_list list{trailing_comma};
        return {trailing_comma || (kept_broken_ && kept_broken_->contains(list)), list};
    }

    template <IndexableID ID> auto format(ID id) -> syntax::doc_id {
        // NOLINTNEXTLINE(misc-const-correctness): only node ids take the branch that reassigns it
        auto doc{ast_[id].visit([&](const auto& data) { return this->visit(id, data); })};
        if constexpr (IndexableNodeID<ID>) {
            for (u8 depth{ast_.paren_depth_of(id)}; depth != 0; --depth) {
                doc = doc_manager_.concat({doc_manager_.text("("), doc, doc_manager_.text(")")});
            }
        }
        return doc;
    }

    [[nodiscard]] auto with_modifier(explicit_type_id id, syntax::doc_id base) -> syntax::doc_id;
    // `<'a, 'b>` after a type's name, or `<'a, 'b: 'a>` after a keyword, nil for none
    [[nodiscard]] auto region_args_doc(gsl::span<const region_name> args) -> syntax::doc_id;
    [[nodiscard]] auto region_params_doc(gsl::span<const region_param> params) -> syntax::doc_id;
    [[nodiscard]] auto with_region_args(syntax::doc_id name, gsl::span<const region_name> args)
        -> syntax::doc_id;
    // `keyword` with the list that may follow it, then `tail`
    [[nodiscard]] auto keyword_doc(std::string_view              keyword,
                                   gsl::span<const region_param> params,
                                   std::string_view              tail = {}) -> syntax::doc_id;
    [[nodiscard]] auto format_callconv(calling_convention conv, bool is_explicit) -> syntax::doc_id;
    [[nodiscard]] auto blank_line_between(node_id before, node_id after) const -> bool;
    // As `blank_line_between`, but measured from the end of an off region when `previous` closed
    // one
    [[nodiscard]] auto blank_line_after(node_id                    previous,
                                        const stdx::option<usize>& region_end,
                                        node_id                    next) const -> bool;
    // Whether the source leaves a line blank between lines `above` and `below`
    [[nodiscard]] auto blank_line_within(usize above, usize below) const -> bool;
    [[nodiscard]] auto is_function_or_aggregate_node(node_id id) const -> bool;

    // Shared layout of `struct` / `union`; `keyword` is the head before the body, like `struct `
    template <typename Node, typename FieldItem, typename FieldEndLine>
    auto format_field_aggregate(const Node&    node,
                                usize          close_line,
                                syntax::doc_id keyword,
                                FieldItem&&    field_item,
                                FieldEndLine&& field_end_line) -> syntax::doc_id;

    [[nodiscard]] auto format_struct(const struct_expr& node, usize close_line) -> syntax::doc_id;
    [[nodiscard]] auto format_union(const union_expr& node, usize close_line) -> syntax::doc_id;
    [[nodiscard]] auto format_enum(const enum_expr& node, usize close_line) -> syntax::doc_id;
    // `expr` formatted where an operator or a postfix follows it
    [[nodiscard]] auto operand(node_id id) -> syntax::doc_id;
    // The object of a `.` access, kept apart from the `.`
    [[nodiscard]] auto member_object(node_id id) -> syntax::doc_id;
    // ` where T: A + B, (cond)`, or nothing for an empty clause
    [[nodiscard]] auto where_doc(const std::vector<where_item>& items) -> syntax::doc_id;
    [[nodiscard]] auto format_interface(const interface_expr& node, usize close_line)
        -> syntax::doc_id;

    // The members, with the aggregate's `test` blocks placed among them by line
    auto format_members(std::vector<syntax::doc_id>&                      entries,
                        const member_list&                                members,
                        const std::vector<cfg_item_group<member_handle>>& cfg_groups,
                        gsl::span<const stmt_handle>                      tests) -> void;

    // A `@cfg` group whose items stand on lines of their own, without commas
    template <typename Group, typename ItemFmt, typename ItemStart, typename ItemEnd>
    [[nodiscard]] auto format_cfg_members(const Group&         group,
                                          stdx::option<usize>& previous_end,
                                          const ItemFmt&       item_fmt,
                                          const ItemStart&     item_start,
                                          const ItemEnd&       item_end) -> syntax::doc_id;
    // `previous_end` is the last line of the entry before, which becomes the group's own
    [[nodiscard]] auto format_member_cfg_group(const cfg_item_group<member_handle>& group,
                                               stdx::option<usize>& previous_end) -> syntax::doc_id;
    [[nodiscard]] auto aggregate_body(std::vector<syntax::doc_id> entries,
                                      usize                       comma_count,
                                      list_break force_break = {}) -> syntax::doc_id;

    // A field or variant `@cfg` group, `item_start` / `item_end` giving an item's source lines
    template <typename Group, typename ItemFmt, typename ItemStart, typename ItemEnd>
    [[nodiscard]] auto format_aggregate_cfg_group(const Group&         group,
                                                  stdx::option<usize>& previous_end,
                                                  ItemFmt&&            item_fmt,
                                                  ItemStart&&          item_start,
                                                  ItemEnd&&            item_end) -> syntax::doc_id;

    // `a, b, c => ` heading a match or `@cfgValue` arm, `force_break` from a trailing comma
    [[nodiscard]] auto alternatives_head(std::vector<syntax::doc_id>  alternatives,
                                         list_break                   force_break,
                                         stdx::option<syntax::doc_id> guard = stdx::none,
                                         std::string_view arrow = "=> ") -> syntax::doc_id;
    // `@cfg (pred) ` before an arm, or ` else ` / ` else @cfg (pred) ` after the first
    [[nodiscard]] auto cfg_arm_head(bool first, const stdx::option<expr_handle>& predicate)
        -> syntax::doc_id;
    // The comments of a body-less braced arm, or `{}` when it has none
    [[nodiscard]] auto empty_cfg_arm(const stdx::option<source_location>& close) -> syntax::doc_id;
    // Surrounds a `@cfg` group with the comments before its first line and after its last
    template <typename Group, typename Render>
    [[nodiscard]] auto with_cfg_group_comments(const Group&               group,
                                               usize                      end_line,
                                               const stdx::option<usize>& previous_end,
                                               Render&&                   render) -> syntax::doc_id;

    [[nodiscard]] auto decl_prefix(const decl_stmt& node) -> syntax::doc_id;
    [[nodiscard]] auto attribute_list_doc(const attribute_list& list) -> syntax::doc_id;

    // Keeps `@[...]` beside `head` when both fit on one line, otherwise puts it on its own line
    [[nodiscard]] auto with_attributes(const stdx::option<attribute_list>& attributes,
                                       syntax::doc_id                      head) -> syntax::doc_id;
    // A run of calls on one value, `a.b(x).c(y)`, taken apart where its lines may break
    struct call_chain {
        syntax::doc_id              head;  // What the first of them is called on
        std::vector<syntax::doc_id> links; // `.b(x)`, with any `?`, `!` or `[i]` after it
        syntax::doc_id              tail;  // `.c` not called yet, nil for none
        // Whether a comment stands before `tail`, or before any link, which keeps it on its line
        bool tail_commented{false};
        bool commented{false};
    };
    // The calls `doc` was built from, `doc` itself being all there is to one that isn't a chain
    [[nodiscard]] auto chain_of(syntax::doc_id doc) const -> call_chain;
    // `chain` as one doc, `plain` unless a comment in it has to end a line
    [[nodiscard]] auto keep_chain(call_chain chain, syntax::doc_id plain) -> syntax::doc_id;
    // `plain`, which is the chain `object` and then `suffix`
    [[nodiscard]] auto with_suffix(syntax::doc_id plain,
                                   syntax::doc_id object,
                                   syntax::doc_id suffix) -> syntax::doc_id;
    // Whether `callee`, the first called in a chain, reads as one name with what it is called on
    [[nodiscard]] auto joins_head(const dot_expr& callee) -> bool;
    // `doc`, free to break before each of its calls when they are a chain
    [[nodiscard]] auto chained(syntax::doc_id doc) -> syntax::doc_id;
    // The body `stmt` of `owner`'s head, which moves to its own line before it splits
    [[nodiscard]] auto moved_body(stdx::option<node_id> owner, node_id stmt) -> syntax::doc_id;
    // Whether `stmt` is an assignment that may split between its `=` and its value's end
    [[nodiscard]] auto is_assignment(node_id stmt) const -> bool;
    // Statement bodies ending `owner` or match arms defer `;` to any enclosing statement
    [[nodiscard]] auto tail_clause(stdx::option<node_id> owner, node_id stmt) -> syntax::doc_id;
    // `doc()` formatted for `expr`, which a `;` follows, so a body ending it leaves that `;` out
    [[nodiscard]] auto format_before_semicolon(node_id                                expr,
                                               const std::function<syntax::doc_id()>& doc)
        -> syntax::doc_id;
    // ` = value` with `=` on `operator_line`, breaking multiline strings so lines align
    [[nodiscard]] auto assigned_value(usize operator_line, node_id value) -> syntax::doc_id;
    // First line of a parenthesized operator chain (`(` + first operand), staying inline if able
    [[nodiscard]] auto chain_head(syntax::doc_id operand) -> stdx::option<syntax::doc_id>;
    // `|v|` / `|&mut v|`, with a trailing space when a body follows on the same line
    [[nodiscard]] auto format_capture(const capture_t& capture, bool trailing_space = false)
        -> syntax::doc_id;

    auto visit(node_id, const array_expr&) -> syntax::doc_id;
    auto visit(node_id, const asm_expr&) -> syntax::doc_id;
    auto visit(node_id, const call_expr&) -> syntax::doc_id;
    auto visit(node_id, const do_while_loop_expr&) -> syntax::doc_id;
    auto visit(node_id, const enum_expr&) -> syntax::doc_id;
    auto visit(node_id, const for_loop_expr&) -> syntax::doc_id;
    auto visit(node_id, const function_expr&) -> syntax::doc_id;
    auto visit(node_id, const identifier_expr&) -> syntax::doc_id;
    auto visit(node_id, const if_expr&) -> syntax::doc_id;
    auto visit(node_id, const index_expr&) -> syntax::doc_id;
    auto visit(node_id, const infinite_loop_expr&) -> syntax::doc_id;
    auto visit(node_id, const assignment_expr&) -> syntax::doc_id;
    auto visit(node_id, const binary_expr&) -> syntax::doc_id;
    auto visit(node_id, const dot_expr&) -> syntax::doc_id;
    // The name after a `.`
    auto        member_name(identifier_handle member) -> syntax::doc_id;
    auto        visit(node_id, const range_expr&) -> syntax::doc_id;
    auto        visit(node_id, const initializer_expr&) -> syntax::doc_id;
    auto        visit(node_id, const label_expr&) -> syntax::doc_id;
    auto        visit(node_id, const match_expr&) -> syntax::doc_id;
    auto        visit(node_id, const reference_expr&) -> syntax::doc_id;
    auto        visit(node_id, const address_of_expr&) -> syntax::doc_id;
    auto        visit(node_id, const dereference_expr&) -> syntax::doc_id;
    auto        visit(node_id, const comptime_expr&) -> syntax::doc_id;
    auto        visit(node_id, const move_expr&) -> syntax::doc_id;
    auto        visit(node_id, const unary_expr&) -> syntax::doc_id;
    auto        visit(node_id, const unwrap_expr&) -> syntax::doc_id;
    auto        visit(node_id, const await_expr&) -> syntax::doc_id;
    auto        visit(node_id, const with_expr&) -> syntax::doc_id;
    auto        visit(node_id, const step_expr&) -> syntax::doc_id;
    auto        visit(node_id, const capture_pattern_expr&) -> syntax::doc_id;
    auto        visit(node_id, const bound_pattern_expr&) -> syntax::doc_id;
    auto        visit(node_id, const implicit_access_expr&) -> syntax::doc_id;
    auto        visit(node_id, const string_expr&) -> syntax::doc_id;
    auto        visit(node_id, const int_literal_expr&) -> syntax::doc_id;
    auto        visit(node_id, const float_literal_expr&) -> syntax::doc_id;
    auto        visit(node_id, const bool_expr&) -> syntax::doc_id;
    auto        visit(node_id, const void_expr&) -> syntax::doc_id;
    auto        visit(node_id, const undefined_expr&) -> syntax::doc_id;
    auto        visit(node_id, const nullptr_expr&) -> syntax::doc_id;
    auto        visit(node_id, const unreachable_expr&) -> syntax::doc_id;
    static auto visit(node_id, const error_expr&) -> syntax::doc_id;
    auto        visit(node_id, const type_expr&) -> syntax::doc_id;
    auto        visit(node_id, const struct_expr&) -> syntax::doc_id;
    auto        visit(node_id, const union_expr&) -> syntax::doc_id;
    auto        visit(node_id, const interface_expr&) -> syntax::doc_id;
    auto        visit(node_id, const while_loop_expr&) -> syntax::doc_id;
    auto        visit(node_id, const cfg_value_expr&) -> syntax::doc_id;
    auto        visit(node_id, const block_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const break_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const cfg_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const continue_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const decl_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const defer_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const errdefer_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const discard_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const expr_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const impl_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const import_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const return_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const test_stmt&) -> syntax::doc_id;
    auto        visit(node_id, const yield_stmt&) -> syntax::doc_id;
    auto        visit(node_id, stdx::monostate) -> syntax::doc_id;

    auto visit(explicit_type_id, const identifier_expr&) -> syntax::doc_id;
    auto visit(explicit_type_id, const dot_expr&) -> syntax::doc_id;
    auto visit(explicit_type_id, const call_expr&) -> syntax::doc_id;
    auto visit(explicit_type_id, const explicit_function_type&) -> syntax::doc_id;
    auto visit(explicit_type_id, const explicit_type_id&) -> syntax::doc_id;
    auto visit(explicit_type_id, const struct_expr&) -> syntax::doc_id;
    auto visit(explicit_type_id, const enum_expr&) -> syntax::doc_id;
    auto visit(explicit_type_id, const union_expr&) -> syntax::doc_id;
    auto visit(explicit_type_id, const interface_expr&) -> syntax::doc_id;
    auto visit(explicit_type_id, const explicit_array_type&) -> syntax::doc_id;
    auto visit(explicit_type_id, const explicit_dyn_type&) -> syntax::doc_id;
    auto visit(explicit_type_id, const explicit_aligned_type&) -> syntax::doc_id;
    auto visit(explicit_type_id, const explicit_expr_type&) -> syntax::doc_id;

    auto init_trivia() -> void;
    auto consume_leading_comments(usize before_line, bool allow_leading_blank = false)
        -> syntax::doc_id;
    auto consume_trailing_comment(usize line) -> syntax::doc_id;
    // The comment ending line `end`, unless what follows, on line `next`, starts there too
    auto consume_own_trailing(usize end, stdx::opt_size next) -> syntax::doc_id;
    // Comments before the closing brace at (`brace_line`, `brace_col`); one after it is trailing
    auto consume_dangling_comments(usize brace_line, stdx::opt_size brace_col = stdx::none)
        -> syntax::doc_id;
    auto consume_remaining_comments() -> syntax::doc_id;
    // The line `expr` begins on, where a call or a field is placed at what follows its object
    [[nodiscard]] auto first_line(node_id expr) const -> usize;
    // The comment ending `operator_line` when the operand `rhs` starts below it, as in `a + // c`
    auto consume_operator_comment(usize operator_line, node_id rhs) -> syntax::doc_id;
    // What separates an operator from its operand: `line()`, or the operator's comment and a
    // hard break
    auto operand_break(syntax::doc_id operator_comment) -> syntax::doc_id;

    // Index of the first unconsumed own-line `// ghoti fmt: <state>` comment before `before_line`
    [[nodiscard]] auto find_fmt_marker(usize from, usize before_line, std::string_view state) const
        -> stdx::option<usize>;
    // Whether a type's source text ends in `"`, as a raw identifier `@"..."` does
    [[nodiscard]] auto written_raw(explicit_type_id id) const -> bool;
    // Whether the source puts a `.` right after the operator `op` that follows `from`
    [[nodiscard]] auto dot_follows(const source_location& from, std::string_view op) const -> bool;
    // Whether more expression follows the `;` ending a terminated expression statement
    [[nodiscard]] auto continues_after_semicolon(const expr_stmt& stmt) const -> bool;
    // Lines `first` through `last` of the source, without the final line break
    [[nodiscard]] auto source_lines(usize first, usize last) const -> std::string_view;
    // `text` up to the first bracket that closes one opened before it
    [[nodiscard]] static auto before_unopened_close(std::string_view text) -> std::string_view;

    // Takes the off region opening before list item `first`, if any. It covers items up to
    // `boundary` that start before its `// ghoti fmt: on`, and reaches that marker when it sits
    // before the next item, or before `limit_line` once the region runs to `boundary`
    template <typename StartLine, typename EndLine>
    auto take_verbatim_region(usize       first,
                              usize       boundary,
                              StartLine&& start_line,
                              EndLine&&   end_line,
                              usize       limit_line,
                              bool        allow_leading_blank) -> stdx::option<verbatim_region>;
    // True if `expr` ends in an aggregate literal (`.{...}`, `[_]T{...}`, or trailing chain)
    [[nodiscard]] auto ends_with_aggregate(expr_handle expr) const -> bool;
    // Whether an expression's first line ends in an opening bracket when it breaks
    [[nodiscard]] auto opens_bracket(expr_handle expr) const -> bool;
    // Renders `count` comma-separated items that close on `close_line`
    // - Each keeps the own-line comments above it
    // - The comment ending its line goes after its comma
    // - Comments left before the closing delimiter follow the last item
    // - `keep_blanks` keeps a blank line the source leaves between two items
    template <typename StartLine, typename EndLine, typename Render>
    auto format_commented_items(usize       count,
                                usize       close_line,
                                StartLine&& start_line,
                                EndLine&&   end_line,
                                Render&&    render,
                                bool        keep_blanks = false) -> commented_items;
    // `delimited` over commented items, broken whenever any comment is kept
    auto commented_delimited(std::string_view open,
                             std::string_view close,
                             commented_items  list,
                             bool             pad,
                             bool             trailing_comma,
                             list_break       force_break) -> syntax::doc_id;
    // Whether an item always breaks, as a block does, which breaks its list from the first pass
    [[nodiscard]] auto any_item_breaks(const commented_items& list) const -> bool;
    // `callee(args)`, hugging the parentheses as `hug` allows: `f(.{`, `f(g(`, or `f(a, .{`
    auto call_arguments(syntax::doc_id  callee,
                        commented_items args,
                        call_hug        hug,
                        bool            trailing_comma,
                        list_break      force_break) -> syntax::doc_id;
    // A parameter's type, with an `impl` bound in place of the `auto` it desugared to
    auto format_param_type(explicit_type_id type, syntax::doc_id bound) -> syntax::doc_id;
    // A function type spelled with `keyword`, as `Fn` is among an `impl`'s bounds
    auto callable_doc(explicit_type_id              id,
                      const explicit_function_type& node,
                      std::string_view              keyword) -> syntax::doc_id;

  private:
    std::ostream&       out_;
    const AST&          ast_;
    syntax::doc_manager doc_manager_;
    u16                 max_width_;
    u16                 indent_spaces_;
    std::string_view    source_;
    // The lists an earlier layout broke, read as though the source had their trailing commas
    stdx::option<const broken_lists&> kept_broken_;
    // The lists this layout broke on its own
    std::vector<syntax::written_list> newly_broken_;
    std::vector<comment_item>         comments_;
    usize                             comment_idx_{0};
    std::vector<usize>                line_starts_;
    // An `impl` parameter's bound, rendered where its desugared `auto` sits (`[]impl I`)
    stdx::option<syntax::doc_id> auto_replacement_;
    // A labeled `comptime` block, whose `comptime` goes before its label (`comptime blk: {`)
    bool label_wrote_comptime_{false};
    // End of the formatted statement's expression when it emits `;` (bodies defer to it)
    stdx::option<source_location>                            semicolon_after_{};
    ankerl::unordered_dense::map<syntax::doc_id, call_chain> chains_;
    // The names imports bind, once a chain has asked
    stdx::option<ankerl::unordered_dense::set<std::string_view>> imported_;
    // The end of an `if` this formatter is putting parentheses around
    stdx::option<source_location> closed_after_{};
    // Inside an `impl` head, whose types take no parentheses (`impl 0 .X`)
    bool in_impl_head_{false};
    // The body of the label being formatted, a statement whose `;` its tail clause may write
    stdx::option<node_id> label_body_;
};

} // namespace ghoti::ast
