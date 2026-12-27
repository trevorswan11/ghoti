#pragma once

#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "ast/access_level.hh"
#include "ast/ast.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/region.hh"
#include "support/arena.hh"
#include "support/counter.hh"
#include "support/diagnostic.hh"
#include "syntax/error.hh"
#include "syntax/lexer.hh"
#include "syntax/precedence.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::ast {

class parser {
  public:
    using prefix_fn = stdx::result<expr_handle, syntax::diagnostic> (*)(parser&);
    using infix_fn  = stdx::result<expr_handle, syntax::diagnostic> (*)(parser&, expr_handle);

    class checkpoint {
      public:
        explicit checkpoint(const parser& parser) noexcept
            : snapshot_{parser.lexer_}, current_{parser.current_token_}, peek_{parser.peek_token_},
              pending_docs_len_{parser.pending_docs_.size()},
              pending_module_docs_len_{parser.pending_module_docs_.size()},
              delimiter_depth_{parser.delimiter_depth_},
              synthesized_len_{parser.synthesized_stmts_.size()},
              recovered_len_{parser.recovered_.size()},
              expression_errors_{parser.expression_errors_} {}

      private:
        syntax::lexer::snapshot snapshot_;
        syntax::token_t         current_;
        syntax::token_t         peek_;
        usize                   pending_docs_len_;
        usize                   pending_module_docs_len_;
        usize                   delimiter_depth_;
        usize                   synthesized_len_;
        usize                   recovered_len_;
        usize                   expression_errors_;

        friend class parser;
    };

    // What an `impl (A + B + 'a)` type asks of the type it stands for
    struct impl_requirement {
        std::vector<explicit_type_id> interfaces{};
        std::vector<region_name>      regions{};
    };

    // An RAII checkpoint-rollback transaction
    class transaction {
      public:
        explicit transaction(parser& parser) noexcept : parser_{parser}, checkpoint_{parser} {
            ++parser_.speculation_depth_;
        }
        ~transaction() {
            --parser_.speculation_depth_;
            if (!committed_) { parser_.rollback(checkpoint_); }
        }

        // Prevent a rollback from happening at the end of the transaction
        void commit() noexcept { committed_ = true; }

      private:
        parser&    parser_;
        checkpoint checkpoint_;
        bool       committed_{false};
    };

    // Per function literal: the names its compile-time positions read, for implicit `comptime`
    // params in a `const`-declared function (a nested literal gets its own frame)
    struct compile_time_read {
        std::string_view name;
        node_id          at;
        bool             in_const_initializer;
    };

    struct comptime_param_frame {
        bool infer{false};
        u32  compile_time_depth{0};
        // Inside an array length, which reads its names at compile time without being a
        // compile-time position (`comptime` there isn't redundant)
        u32                            array_length_depth{0};
        u32                            const_initializer_depth{0};
        std::vector<compile_time_read> compile_time_names;
        // Names the body assigns to or takes the address of
        std::vector<std::string_view> written_names;
    };

    class function_scope {
      public:
        explicit function_scope(parser& p) : parser_{p} {
            p.comptime_param_frames_.emplace_back(comptime_param_frame{
                .infer                   = std::exchange(p.infer_next_fn_params_, false),
                .compile_time_depth      = 0,
                .array_length_depth      = 0,
                .const_initializer_depth = 0,
                .compile_time_names      = {},
                .written_names           = {},
            });
        }
        ~function_scope() { parser_.comptime_param_frames_.pop_back(); }
        MAKE_PINNED(function_scope);

        [[nodiscard]] auto frame() const noexcept -> const comptime_param_frame& {
            return parser_.comptime_param_frames_.back();
        }

      private:
        parser& parser_;
    };

    // Marks an array length or a type constructor's arguments, whose parameter reads make those
    // parameters `comptime`
    class array_length_scope {
      public:
        explicit array_length_scope(parser& p) noexcept : parser_{p} {
            if (!p.comptime_param_frames_.empty()) {
                frame_ = p.comptime_param_frames_.size() - 1;
                ++p.comptime_param_frames_[*frame_].array_length_depth;
            }
        }
        ~array_length_scope() {
            if (frame_) { --parser_.comptime_param_frames_[*frame_].array_length_depth; }
        }
        MAKE_PINNED(array_length_scope);

      private:
        parser&        parser_;
        stdx::opt_size frame_;
    };

    // Ends a type expression's operators at a `{` or an assignment at its own bracket depth, so
    // `fn(): if (c) A else B { ... }` keeps its body and `let x: if (c) A else B = v` its value
    class type_expression_scope {
      public:
        explicit type_expression_scope(parser& p) noexcept
            : parser_{p}, saved_{std::exchange(p.type_expression_depth_, p.delimiter_depth_)} {}
        ~type_expression_scope() { parser_.type_expression_depth_ = saved_; }
        MAKE_PINNED(type_expression_scope);

      private:
        parser&        parser_;
        stdx::opt_size saved_;
    };

    // Marks a position holding a pattern, where `|` opens a capture instead of a bitwise or.
    // Brackets and blocks nested in a pattern hold plain expressions again.
    class pattern_scope {
      public:
        pattern_scope(parser& p, bool enabled) noexcept
            : parser_{p}, saved_{std::exchange(p.in_pattern_, enabled)} {}
        ~pattern_scope() { parser_.in_pattern_ = saved_; }
        MAKE_PINNED(pattern_scope);

      private:
        parser& parser_;
        bool    saved_;
    };

    // Marks the body of a block, where a declaration is local rather than module-level
    class block_scope {
      public:
        explicit block_scope(parser& p) noexcept : parser_{p} { ++parser_.block_depth_; }
        ~block_scope() { --parser_.block_depth_; }
        MAKE_PINNED(block_scope);

      private:
        parser& parser_;
    };

    // Marks a position evaluated at compile time: an `if`/`match comptime` or `unroll` header,
    // a `comptime` block or label, or a `const` declaration's initializer
    class compile_time_scope {
      public:
        compile_time_scope(parser& p, bool enabled, bool const_initializer = false) noexcept
            : parser_{p}, const_initializer_{const_initializer} {
            if (!enabled) { return; }
            if (p.comptime_param_frames_.empty()) {
                outside_functions_ = true;
                ++p.compile_time_depth_outside_functions_;
            } else {
                frame_ = p.comptime_param_frames_.size() - 1;
                ++p.comptime_param_frames_[*frame_].compile_time_depth;
                if (const_initializer_) {
                    ++p.comptime_param_frames_[*frame_].const_initializer_depth;
                }
            }
        }
        ~compile_time_scope() {
            if (frame_) {
                --parser_.comptime_param_frames_[*frame_].compile_time_depth;
                if (const_initializer_) {
                    --parser_.comptime_param_frames_[*frame_].const_initializer_depth;
                }
            }
            if (outside_functions_) { --parser_.compile_time_depth_outside_functions_; }
        }
        MAKE_PINNED(compile_time_scope);

      private:
        parser&        parser_;
        bool           const_initializer_;
        stdx::opt_size frame_;
        bool           outside_functions_{false};
    };

    // While alive, code is runtime code wherever it is written, as a probe's block is
    class runtime_code_scope {
      public:
        explicit runtime_code_scope(parser& p) noexcept
            : parser_{p}, outside_{std::exchange(p.compile_time_depth_outside_functions_, 0)} {
            ++p.runtime_code_depth_;
            if (p.comptime_param_frames_.empty()) { return; }
            auto& frame{p.comptime_param_frames_.back()};
            frame_.emplace(p.comptime_param_frames_.size() - 1);
            depth_        = std::exchange(frame.compile_time_depth, 0);
            array_length_ = std::exchange(frame.array_length_depth, 0);
            initializer_  = std::exchange(frame.const_initializer_depth, 0);
        }
        ~runtime_code_scope() {
            --parser_.runtime_code_depth_;
            parser_.compile_time_depth_outside_functions_ = outside_;
            if (!frame_) { return; }
            auto& frame{parser_.comptime_param_frames_[*frame_]};
            frame.compile_time_depth      = depth_;
            frame.array_length_depth      = array_length_;
            frame.const_initializer_depth = initializer_;
        }
        MAKE_PINNED(runtime_code_scope);

      private:
        parser&        parser_;
        u32            outside_;
        stdx::opt_size frame_;
        u32            depth_{0};
        u32            array_length_{0};
        u32            initializer_{0};
    };

    // While alive, a `:` ends an expression instead of starting a label
    class colon_ends_scope {
      public:
        explicit colon_ends_scope(parser& p)
            : parser_{p}, outer_{std::exchange(p.colon_ends_, true)} {}
        ~colon_ends_scope() { parser_.colon_ends_ = outer_; }
        MAKE_PINNED(colon_ends_scope);

      private:
        parser& parser_;
        bool    outer_;
    };

    // While alive, an `impl I` type may stand for `auto`
    class impl_sugar_scope {
      public:
        explicit impl_sugar_scope(parser& p)
            : parser_{p}, outer_{std::exchange(p.impl_sugar_allowed_, true)} {}
        ~impl_sugar_scope() { parser_.impl_sugar_allowed_ = outer_; }
        MAKE_PINNED(impl_sugar_scope);

      private:
        parser& parser_;
        bool    outer_;
    };

  public:
    parser() noexcept = default;
    explicit parser(std::string_view input) noexcept { reset(input); }

    auto reset(std::string_view input = {}) noexcept -> void;

    // Advances the parser, returning the resulting current token.
    // This is a no-op at end of stream.
    auto advance(u8 times = 1) noexcept -> const syntax::token_t&;

    // Fills the AST with the parser's output, clearing it before use
    auto consume(AST& ast, ghoti::arena& arena) -> syntax::diagnostics;

    [[nodiscard]] auto get_current_token() const noexcept -> const syntax::token_t& {
        return current_token_;
    }
    [[nodiscard]] auto get_peek_token() const noexcept -> const syntax::token_t& {
        return peek_token_;
    }

    // Args failing both expr and type parses report here rather than reparsing each level
    [[nodiscard]] auto failed_argument(const syntax::token_t& start) const
        -> stdx::option<syntax::diagnostic> {
        const auto found{failed_arguments_.find(start.slice.data())};
        if (found == failed_arguments_.end()) { return stdx::none; }
        return found->second;
    }
    auto note_failed_argument(const syntax::token_t& start, const syntax::diagnostic& error)
        -> void {
        failed_arguments_.insert_or_assign(start.slice.data(), error);
    }
    [[nodiscard]] auto in_pattern() const noexcept -> bool { return in_pattern_; }
    [[nodiscard]] auto in_function_body() const noexcept -> bool { return block_depth_ > 0; }
    // A name for a value a destructuring takes apart, which no source can spell
    [[nodiscard]] auto next_hidden_name() -> std::string_view;

    [[nodiscard]] auto current_token_is(syntax::token_type_t t) const noexcept -> bool {
        return current_token_.type == t;
    }
    // Whether the peeked token ends an open type expression at its own bracket depth
    [[nodiscard]] auto ends_type_expression() const noexcept -> bool;
    [[nodiscard]] auto peek_token_is(syntax::token_type_t t) const noexcept -> bool {
        return peek_token_.type == t;
    }

    // Advances the cursor tokens only if the expected token type matches the actual peek token.
    [[nodiscard]] auto expect_peek(syntax::token_type_t expected)
        -> stdx::result<void, syntax::diagnostic>;

    // Takes the `>` ending a list of regions, leaving the `=` of a `>=` to be read next
    [[nodiscard]] auto expect_closing_angle() -> stdx::result<void, syntax::diagnostic>;

    // Checks for a semicolon in either the current or peak token and advances state accordingly
    //
    // Only use this over `expect_peek` when a potentially-block expr has just been parsed
    [[nodiscard]] auto expect_semicolon() -> stdx::result<void, syntax::diagnostic>;

    // Indiscriminately returns an error citing the peek token.
    [[nodiscard]] auto peek_error(syntax::token_type_t expected) -> syntax::diagnostic;

    [[nodiscard]] auto get_current_precedence() const noexcept
        -> std::pair<syntax::bind_precedence, stdx::option<syntax::binding>>;
    // The peek token's precedence, where a `++` nothing can follow is a postfix increment
    [[nodiscard]] auto peek_binding_precedence() -> syntax::bind_precedence;
    // Whether the `++` at the peek token has no expression after it, so it increments
    [[nodiscard]] auto plus_plus_ends_expression() -> bool;
    // Whether the peek token is a `with` followed by `.{`, which `with` only is as an operator
    [[nodiscard]] auto peek_is_with() -> bool;
    [[nodiscard]] auto get_peek_precedence() const noexcept
        -> std::pair<syntax::bind_precedence, stdx::option<syntax::binding>>;

    // The level the `pub` at the current token gives, its last token current afterwards
    [[nodiscard]] auto parse_access() -> stdx::result<access_level, syntax::diagnostic>;
    // Whether the `pub` at the current token leads an `import`
    [[nodiscard]] auto at_public_import() -> bool;

    [[nodiscard]] auto
    parse_statement(syntax::semicolon_behavior behavior = syntax::semicolon_behavior::REQUIRE)
        -> stdx::result<stmt_handle, syntax::diagnostic>;
    [[nodiscard]] auto
    parse_expression(syntax::bind_precedence precedence = syntax::bind_precedence::LOWEST)
        -> stdx::result<expr_handle, syntax::diagnostic>;

    // Assumes that the current token is looking at the start of the expression.
    // The resulting statement can only be a jump, block, or expression statement.
    [[nodiscard]] auto parse_restricted_statement(
        syntax::error              error,
        syntax::semicolon_behavior behavior = syntax::semicolon_behavior::REQUIRE)
        -> stdx::result<stmt_handle, syntax::diagnostic>;

    // Parses a restricted statement only if an else token is currently looked at.
    [[nodiscard]] auto try_parse_restricted_alternate(
        syntax::error              error,
        syntax::semicolon_behavior behavior = syntax::semicolon_behavior::REQUIRE)
        -> stdx::result<stdx::option<stmt_handle>, syntax::diagnostic>;

    // Parses the `( <predicate> )` of a `@cfg` arm. Assumes the current token is `@cfg`
    // and leaves the current token on the `)`
    [[nodiscard]] auto parse_cfg_predicate() -> stdx::result<expr_handle, syntax::diagnostic>;
    // Whether `token` starts the file's first statement, the one place `@cfg(...);` may stand
    [[nodiscard]] auto starts_file(const syntax::token_t& token) const noexcept -> bool {
        return first_statement_ && first_statement_->first == token.line &&
               first_statement_->second == token.column;
    }

    static auto get_prefix_fn_opt(syntax::token_type_t tt) noexcept -> stdx::option<prefix_fn>;
    static auto get_poll_infix_fn_opt(syntax::token_type_t tt) noexcept -> stdx::option<infix_fn>;

    [[nodiscard]] auto get_ast() noexcept -> AST& { return *ast_; }

    // Attaches any pending `///` lines sitting directly above `name` and below `floor_line`, or
    // trailing on its line or the member's last line `end_line`
    auto attach_member_doc(identifier_handle name, usize floor_line, usize end_line = 0) -> void;

    template <NodeData N> [[nodiscard]] constexpr auto get_node(node_id id) -> const N& {
        return ast_->get_as<N>(id);
    }

    [[nodiscard]] auto get_location_of(node_id id) -> source_location;
    [[nodiscard]] auto get_location_of(explicit_type_id id) -> source_location;
    [[nodiscard]] auto get_span_of(node_id id) -> source_span;
    [[nodiscard]] auto get_span_of(explicit_type_id id) -> source_span;

    // Adds an expression to the ast and returns its handle
    template <NodeData Data, typename... Args>
    [[nodiscard]] constexpr auto add_expr(const syntax::token_t& start_token, Args&&... args) {
        return add_node<expr_handle, Data>(start_token, std::forward<Args>(args)...);
    }

    // For infix expressions whose span starts before the operator token that tags their node_id
    template <NodeData Data, typename... Args>
    [[nodiscard]] constexpr auto
    add_expr(const source_location& span_start, const syntax::token_t& tag_token, Args&&... args) {
        return add_node<expr_handle, Data>(span_start, tag_token, std::forward<Args>(args)...);
    }

    // An identifier the parser wrote itself. `spelled` is how much of the source at `at` it spans
    [[nodiscard]] auto add_written_identifier(const source_location& at,
                                              std::string_view       name,
                                              std::string_view       spelled = {}) -> expr_handle {
        const syntax::token_t end{syntax::token_type_t::IDENT, spelled, at.line, at.column};
        return expr_handle{ast_->add_node(at, current_token_, end, identifier_expr{name})};
    }

    // Adds a statement to the ast and returns its handle
    template <NodeData Data, typename... Args>
    [[nodiscard]] constexpr auto add_stmt(const syntax::token_t& start_token, Args&&... args) {
        return add_node<stmt_handle, Data>(start_token, std::forward<Args>(args)...);
    }

    // Adds a node to the ast and casts the result to the requested handle. `current_token_` is
    // the last token consumed for this node, since callers always add a node as their final step
    template <typename Handle, NodeData Data, typename... Args>
    [[nodiscard]] constexpr auto add_node(const syntax::token_t& start_token, Args&&... args) {
        return Handle{
            ast_->add_node(start_token, current_token_, Data{std::forward<Args>(args)...})};
    }

    template <typename Handle, NodeData Data, typename... Args>
    [[nodiscard]] constexpr auto
    add_node(const source_location& span_start, const syntax::token_t& tag_token, Args&&... args) {
        return Handle{ast_->add_node(
            span_start, tag_token, current_token_, Data{std::forward<Args>(args)...})};
    }

    // Helper for type-ast insertion, reducing a layer of call-site indirection
    template <ExplicitTypeData Data, typename... Args>
    [[nodiscard]] constexpr auto
    add_type(const syntax::token_t& start_token, type_modifier mod, Args&&... args) {
        return ast_->add_type(start_token, current_token_, mod, Data{std::forward<Args>(args)...});
    }

    // Records that `id` was wrapped in a `( )` pair the parser is about to discard.
    auto mark_parenthesized(node_id id) -> void { ast_->add_parenthesization(id); }

    // `explicit_type::parse` stashes the interface list of an `impl I` / `impl (A + B)` parameter
    // type here; `function_expr::parse` picks it up right after and associates it with the param.
    auto set_pending_impl_bound(impl_requirement bound) -> void {
        pending_impl_bound_.emplace(std::move(bound));
    }

    [[nodiscard]] auto take_pending_impl_bound() -> stdx::option<impl_requirement> {
        auto out{std::move(pending_impl_bound_)};
        pending_impl_bound_.reset();
        return out;
    }

    [[nodiscard]] auto impl_sugar_allowed() const noexcept -> bool { return impl_sugar_allowed_; }

    // The next function literal belongs to a `const` declaration
    auto arm_comptime_param_inference() noexcept -> void { infer_next_fn_params_ = true; }

    // Declarations the parser writes itself (a defaulted function's wrappers), which the statement
    // list holding the declaration that caused them takes right after it
    auto queue_synthesized(stmt_handle stmt) -> void { synthesized_stmts_.emplace_back(stmt); }
    [[nodiscard]] auto take_synthesized() -> std::vector<stmt_handle> {
        return std::exchange(synthesized_stmts_, {});
    }
    template <typename Item> auto append_synthesized(std::vector<Item>& items) -> void {
        for (const auto stmt : take_synthesized()) { items.emplace_back(Item{stmt}); }
    }

    // Parses again from `from` with `fn`, then resumes exactly where the parser was
    template <typename F> auto replay_from(const checkpoint& from, F&& fn) {
        const checkpoint resume{*this};
        auto             docs{pending_docs_};
        auto             module_docs{pending_module_docs_};
        auto             synthesized{synthesized_stmts_};
        rollback(from);
        auto result{std::forward<F>(fn)()};
        rollback(resume);
        pending_docs_        = std::move(docs);
        pending_module_docs_ = std::move(module_docs);
        synthesized_stmts_   = std::move(synthesized);
        return result;
    }

    // Wrappers for defaulted parameters are only for analysis; the formatter wants the source as is
    auto enable_default_wrappers() noexcept -> void { synthesize_default_wrappers_ = true; }
    [[nodiscard]] auto synthesizes_default_wrappers() const noexcept -> bool {
        return synthesize_default_wrappers_;
    }

    // The most recently parsed function literal with defaulted parameters, from its `fn` token
    auto note_defaulted_function(node_id fn, const checkpoint& start) -> void {
        last_defaulted_function_.emplace(fn, start);
    }
    [[nodiscard]] auto defaulted_function_start(node_id fn) const -> stdx::option<checkpoint> {
        if (!last_defaulted_function_ ||
            last_defaulted_function_->first.get_index() != fn.get_index()) {
            return stdx::none;
        }
        return last_defaulted_function_->second;
    }

    // The next function literal is an interface method, whose bodyless signature may hold defaults
    auto arm_signature_defaults() noexcept -> void { signature_defaults_armed_ = true; }
    [[nodiscard]] auto take_signature_defaults() noexcept -> bool {
        return std::exchange(signature_defaults_armed_, false);
    }

    // Inside `@TypeOf(x)` and friends only `x`'s type is read, never its value
    [[nodiscard]] auto enter_type_only_operand() noexcept -> counter<u32>::guard {
        return counter<u32>::guard{type_only_depth_};
    }

    auto note_identifier_reference(std::string_view name, node_id at) -> void {
        if (comptime_param_frames_.empty() || type_only_depth_) { return; }
        auto& frame{comptime_param_frames_.back()};
        if (frame.infer && (frame.compile_time_depth > 0 || frame.array_length_depth > 0)) {
            frame.compile_time_names.emplace_back(name, at, frame.const_initializer_depth > 0);
        }
    }

    auto note_binding_write(std::string_view name) -> void {
        if (comptime_param_frames_.empty()) { return; }
        comptime_param_frames_.back().written_names.emplace_back(name);
    }

    [[nodiscard]] auto in_test_block() const noexcept -> bool { return test_block_depth_; }

    // Whether the current position is already evaluated at compile time: a compile-time header,
    // block or `const` initializer, or anywhere outside a function or test body
    [[nodiscard]] auto in_compile_time_position() const noexcept -> bool {
        if (comptime_param_frames_.empty()) {
            return compile_time_depth_outside_functions_ > 0 ||
                   (!in_test_block() && runtime_code_depth_ == 0);
        }
        return comptime_param_frames_.back().compile_time_depth > 0;
    }
    [[nodiscard]] auto enter_test_block() noexcept -> counter<u32>::guard {
        return counter<u32>::guard{test_block_depth_};
    }

    // Rewinds to a failed top-level statement and skips it as one bracket-balanced unit
    auto skip_failed_statement(const checkpoint& stmt_start) -> void;

    // Keeps a failed statement's block and declaration in the tree, for text still being written
    auto               enable_recovery() noexcept -> void { recovers_ = true; }
    [[nodiscard]] auto recovers() const noexcept -> bool { return recovers_; }

    // The start of a statement that may fail, taken with its first token current
    [[nodiscard]] auto mark_statement() const -> stdx::option<checkpoint> {
        return recovers_ ? stdx::option<checkpoint>{checkpoint{*this}} : stdx::none;
    }

    // Reports `error`, skipping from `start` to the next statement with its last token current
    auto abandon_statement(const checkpoint& start, syntax::diagnostic error) -> void;

    // An expression statement standing for the statement abandoned from `start`
    [[nodiscard]] auto abandoned_statement(const checkpoint& start, syntax::diagnostic error)
        -> stmt_handle;

    // Reports an error the parser goes on past, unless one is already reported at its place
    auto note_recovered(syntax::diagnostic error) -> void;
    // Says the statement ends unfinished at the current token, so its missing `;` isn't reported
    auto mark_cut_short() noexcept -> void { unreadable_end_ = current_token_.slice.data(); }
    // Whether a recovering parser ends an argument list before the peek token, reporting its `)`
    [[nodiscard]] auto ends_arguments() -> bool;

    // Whether the peek token can't continue an expression
    [[nodiscard]] auto expression_ends() const noexcept -> bool;

    // Reports `error` and stands an expression for it, keeping `partial` if that much read
    [[nodiscard]] auto unreadable(syntax::diagnostic error, stdx::option<expr_handle> partial)
        -> expr_handle;

    // How many errors the statements being read went on past so far
    [[nodiscard]] auto recovered_errors() const noexcept -> usize { return recovered_.size(); }

    // Whether a recovering parser's header, such as `if (a`, ends its line before `expected`
    [[nodiscard]] auto cuts_header(syntax::token_type_t expected) const noexcept -> bool {
        return recovers_ && !peek_token_is(expected) && expression_ends();
    }

    // Whether the line after the header `opener` starts is no body of it
    [[nodiscard]] auto ends_before_body(const syntax::token_t& opener, usize errors_before) const
        -> bool;

    // Goes back to the end of the header when nothing after it read as its body, which `error` says
    [[nodiscard]] auto rewind_to_header(const checkpoint&         header_end,
                                        const syntax::diagnostic& error) -> bool;

    // Stands `header` for a construct whose body is still to be written
    [[nodiscard]] auto
    header_alone(syntax::diagnostic error, expr_handle header, usize errors_before) -> expr_handle;

    // Whether the body `opener`'s brace opened holds nothing more
    [[nodiscard]] auto at_body_end(const syntax::token_t& opener) -> bool;

    // Takes the `}` of the body `opener`'s brace opened, unless indentation ended it already
    [[nodiscard]] auto expect_body_end(const syntax::token_t& opener)
        -> stdx::result<void, syntax::diagnostic>;

    // Bounds recursive-descent depth so deep nesting reports a syntax::diagnostic
    [[nodiscard]] auto enter_nesting() -> stdx::result<counter<u32>::guard, syntax::diagnostic>;

  private:
    static constexpr u32 MAX_NESTING_DEPTH{512};
    static constexpr u32 MAX_OPERATOR_CHAIN{4'096};

  private:
    using depth_counter = counter<u32>;
    using depth_guard   = depth_counter::guard;

    // A `///` doc line awaiting attachment to the next declaration.
    struct pending_doc {
        std::string_view text;
        usize            line;
    };

  private:
    // Fills `ast` once, by the braces alone or with indentation ending the ones left open
    [[nodiscard]] auto read_all(AST& ast, ghoti::arena& arena) -> syntax::diagnostics;

    // Whether the statement being read ended unfinished at the current token
    [[nodiscard]] auto is_cut_short() const noexcept -> bool {
        return unreadable_end_ == current_token_.slice.data();
    }

    // Whether a recovering parser reads on as if `expected` stood before the peek token
    [[nodiscard]] auto inserts(syntax::token_type_t expected) const noexcept -> bool;

    // With braces matched by indentation, reports a body whose `}` is missing before the peek
    // token and answers whether it is
    [[nodiscard]] auto ends_unclosed(const syntax::token_t& opener) -> bool;

    // How far the line holding `token` is indented
    [[nodiscard]] auto line_indent(const syntax::token_t& token) const noexcept -> usize;

    [[nodiscard]] auto starts_extern_type() const noexcept -> bool;

    // Takes the `<'a, 'b>` that may follow a type's name
    [[nodiscard]] auto take_region_args(expr_handle named)
        -> stdx::result<void, syntax::diagnostic>;

    // Reverts the parser to the state from the checkpoint.
    auto rollback(const checkpoint& checkpoint) noexcept -> void {
        lexer_.restore(checkpoint.snapshot_);
        current_token_ = checkpoint.current_;
        peek_token_    = checkpoint.peek_;
        pending_docs_.resize(checkpoint.pending_docs_len_);
        pending_module_docs_.resize(checkpoint.pending_module_docs_len_);
        delimiter_depth_   = checkpoint.delimiter_depth_;
        expression_errors_ = checkpoint.expression_errors_;
        if (recovered_.size() > checkpoint.recovered_len_) {
            recovered_.erase(recovered_.begin() + static_cast<isize>(checkpoint.recovered_len_),
                             recovered_.end());
        }
        if (synthesized_stmts_.size() > checkpoint.synthesized_len_) {
            synthesized_stmts_.erase(synthesized_stmts_.begin() +
                                         static_cast<isize>(checkpoint.synthesized_len_),
                                     synthesized_stmts_.end());
        }
    }

    // Like `lexer_.advance()` but siphons off `///` / `//!` comments into the pending-doc
    // buffers and skips plain comments, so callers only see significant tokens.
    [[nodiscard]] auto next_significant_token() noexcept -> syntax::token_t;

    // Marks doc lines as attached to something that can carry them.
    auto claim_docs(gsl::span<const pending_doc> lines) -> void {
        for (const auto& line : lines) { claimed_docs_.insert(offset_of(line.text)); }
    }
    [[nodiscard]] auto offset_of(std::string_view text) const noexcept -> usize {
        return static_cast<usize>(text.data() - input_.data());
    }
    // One error per `///` / `//!` that never attached to a declaration, member, or parameter.
    auto report_misplaced_docs(syntax::diagnostics& diagnostics) const -> void;

    // Joins pending doc lines into one `\n`-separated block.
    [[nodiscard]] static auto join_docs(gsl::span<const pending_doc> lines) -> std::string {
        return fmt::to_string(fmt::join(lines | std::views::transform(&pending_doc::text), "\n"));
    }

  private:
    std::string_view   input_;
    syntax::lexer      lexer_;
    syntax::token_t    current_token_;
    syntax::token_t    peek_token_;
    stdx::option<AST&> ast_;
    depth_counter      nesting_depth_;

    stdx::option<impl_requirement> pending_impl_bound_;
    bool                           impl_sugar_allowed_{false};
    bool                           colon_ends_{false};
    depth_counter                  test_block_depth_;
    depth_counter                  type_only_depth_;

    std::vector<comptime_param_frame> comptime_param_frames_;

    std::vector<pending_doc>                     pending_docs_;
    std::vector<pending_doc>                     pending_module_docs_;
    std::vector<stmt_handle>                     synthesized_stmts_;
    stdx::option<std::pair<node_id, checkpoint>> last_defaulted_function_;

    // Every `///` (and late `//!`) seen, in source order and keyed by its offset in the input
    // since a rollback lexes them again. Whatever is never attached is misplaced.
    ankerl::unordered_dense::map<usize, syntax::token_t> doc_tokens_;
    ankerl::unordered_dense::set<usize>                  claimed_docs_;
    bool                                                 module_doc_locked_{false};
    // Where the file's first statement starts, while it's being parsed
    stdx::option<std::pair<usize, usize>> first_statement_;
    bool                                  infer_next_fn_params_{false};
    bool                                  signature_defaults_armed_{false};
    bool                                  synthesize_default_wrappers_{false};
    bool                                  in_pattern_{false};
    bool                                  recovers_{false};
    // The text ended inside a brace, and a line indented no deeper than a body's opener ends it
    bool unclosed_at_end_{false};
    bool closes_by_indentation_{false};
    u32  speculation_depth_{0};
    // How many unreadable expressions were reported and stood in for
    usize expression_errors_{0};
    usize expression_error_line_{0};
    // Where in the source the last one ended
    const char* unreadable_end_{nullptr};
    usize       block_depth_{0};
    usize       hidden_name_count_{0};
    u32         compile_time_depth_outside_functions_{0};
    // How many probe blocks enclose the code being parsed, outside any function
    u32 runtime_code_depth_{0};

    // How many `(`, `[` and `{` enclose the current token, and that depth for an open type
    // expression
    usize          delimiter_depth_{0};
    stdx::opt_size type_expression_depth_;

    // By where each starts in the source
    ankerl::unordered_dense::map<const char*, syntax::diagnostic> failed_arguments_;

    // Errors of statements the parser went on past
    std::vector<syntax::diagnostic> recovered_;
};

} // namespace ghoti::ast
