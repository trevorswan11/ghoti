#include "sema/unused.hh"

#include <algorithm>
#include <array>
#include <deque>
#include <filesystem>
#include <limits>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "sema/suppressions.hh"
#include "support/diagnostic.hh"
#include "syntax/builtins.hh"
#include "syntax/token.hh"
#include "syntax/token_type.hh"

namespace ghoti::sema {

namespace {

// Where each identifier is spelled, a member after a `.` and a module after `import` left out
class spellings {
  public:
    explicit spellings(gsl::span<const syntax::token_t> tokens) {
        auto previous{syntax::token_type_t::END};
        for (const auto& token : tokens) {
            if (token.type == syntax::token_type_t::IDENT &&
                previous != syntax::token_type_t::IMPORT) {
                // `@"name"` uses the name it spells
                const std::string_view name{
                    token.is_raw_identifier()
                        ? std::string_view{owned_.emplace_back(token.materialize_raw_identifier())}
                        : token.slice};
                if (previous == syntax::token_type_t::DOT) {
                    members_.emplace(name);
                } else {
                    at_[name].emplace_back<source_location>({token.line, token.column});
                }
            }
            previous = token.type;
        }
    }

    // Whether `name` is spelled in `[from, to)` anywhere but at `declared`
    [[nodiscard]] auto used(std::string_view name,
                            source_location  declared,
                            source_location  from,
                            source_location  to) const -> bool {
        const auto found{at_.find(name)};
        if (found == at_.end()) { return false; }
        // Lexed in order, so a name's spellings are sorted
        const auto& spots{found->second};
        for (auto at{std::ranges::lower_bound(spots, from)}; at != spots.end() && *at < to; ++at) {
            if (*at != declared) { return true; }
        }
        return false;
    }

    // Whether `name` is spelled after a `.` anywhere in the file
    [[nodiscard]] auto used_as_member(std::string_view name) const -> bool {
        return members_.contains(name);
    }

  private:
    ankerl::unordered_dense::map<std::string_view, std::vector<source_location>> at_;
    ankerl::unordered_dense::set<std::string_view>                               members_;
    std::deque<std::string>                                                      owned_;
};

// The builtins that write to an operand they take as it is, with no `&mut` at the call
constexpr std::array<std::string_view, 17> WRITING_BUILTINS{
    "@field",
    "@memcpy",
    "@memset",
    "@memmove",
    "@maskedStore",
    "@scatter",
    "@atomicStore",
    "@atomicRmw",
    "@cmpxchgWeak",
    "@cmpxchgStrong",
    "@cVaStart",
    "@cVaArg",
    "@cVaCopy",
    "@cVaEnd",
    "@export",
    "@call",
};

// The tokens of a file in order, for telling what may write to a name from what only reads it
class writes {
  public:
    explicit writes(gsl::span<const syntax::token_t> tokens) {
        tokens_.reserve(tokens.size());
        for (const auto& token : tokens) {
            if (token.type != syntax::token_type_t::COMMENT) { tokens_.emplace_back(token); }
        }
    }

    // The `mut` right before the name at `named`, which removing makes the name immutable
    [[nodiscard]] auto mut_before(source_location named) const -> stdx::option<source_span> {
        const auto at{first_at(named)};
        if (at == 0 || at >= tokens_.size() || tokens_[at - 1].type != syntax::token_type_t::MUT) {
            return stdx::none;
        }
        const auto& mut{tokens_[at - 1]};
        return source_span{{mut.line, mut.column}, named};
    }

    // Whether anything in `[from, to)` may write to `name`
    [[nodiscard]] auto to(std::string_view name, source_location from, source_location to) const
        -> bool {
        using enum syntax::token_type_t;
        const auto first{first_at(from)};
        const auto inside{[&](usize i) {
            return i < tokens_.size() && source_location{tokens_[i].line, tokens_[i].column} < to;
        }};

        // A capture by `&mut` anywhere in the scope may alias whatever its construct takes apart
        bool aliasing{false};
        for (usize i{first}; inside(i) && !aliasing; ++i) {
            if (tokens_[i].type == ASM) { return true; }
            aliasing = tokens_[i].type == BW_OR && inside(i + 1) && takes_mutably(tokens_[i + 1]);
        }

        // Each open `(`, and whether it holds what a `match`, `if` or loop takes apart
        std::vector<bool> operands;
        usize             open_operands{0};
        for (usize i{first}; inside(i); ++i) {
            const auto& token{tokens_[i]};
            const auto  previous{i == 0 ? END : tokens_[i - 1].type};
            if (token.type == LPAREN) {
                const bool writes_field{
                    i > 0 && std::ranges::contains(WRITING_BUILTINS, tokens_[i - 1].slice)};
                const bool taken{previous == MATCH || previous == IF || previous == WHILE ||
                                 previous == FOR ||
                                 (previous == COMPTIME && i > 1 && tokens_[i - 2].type == MATCH)};
                operands.emplace_back(writes_field || (taken && aliasing) ||
                                      (previous == FOR && awaits_stream(i)));
                open_operands += operands.back() ? 1 : 0;
                continue;
            }
            if (token.type == RPAREN && !operands.empty()) {
                open_operands -= operands.back() ? 1 : 0;
                operands.pop_back();
                continue;
            }
            if (token.type != IDENT || token.slice != name || previous == DOT) { continue; }
            if (open_operands != 0 || (aliasing && previous == ASSIGN)) { return true; }
            if (i > 0 && takes_mutably(tokens_[i - 1])) { return true; }
            if (written_through(i + 1)) { return true; }
        }
        return false;
    }

  private:
    [[nodiscard]] static auto takes_mutably(const syntax::token_t& token) -> bool {
        using enum syntax::token_type_t;
        return token.type == AND_MUT || token.type == CARET_MUT || token.type == AND_MUT_POLY ||
               token.type == CARET_MUT_POLY;
    }

    // Whether the `(` at `open` starts a `for (s) |x| .await`, whose stream it borrows by `&mut`
    [[nodiscard]] auto awaits_stream(usize open) const -> bool {
        using enum syntax::token_type_t;
        const auto type{[&](usize i) { return i < tokens_.size() ? tokens_[i].type : END; }};
        usize      at{open};
        for (usize depth{0}; at < tokens_.size(); ++at) {
            depth += type(at) == LPAREN ? 1 : 0;
            depth -= type(at) == RPAREN ? 1 : 0;
            if (depth == 0) { break; }
        }
        ++at;
        if (type(at) != BW_OR) { return false; }
        ++at;
        while (at < tokens_.size() && type(at) != BW_OR) { ++at; }
        return type(at + 1) == DOT && type(at + 2) == AWAIT;
    }

    // Whether the fields, elements and calls after a name end in a write to it
    [[nodiscard]] auto written_through(usize at) const -> bool {
        using enum syntax::token_type_t;
        const auto type{[&](usize i) { return i < tokens_.size() ? tokens_[i].type : END; }};
        while (true) {
            if (type(at) == DOT) {
                // `.await` polls a future where it is, through `&mut`
                if (type(at + 1) == AWAIT) { return true; }

                // A method may take its receiver by `&mut`
                if (type(at + 1) == IDENT && type(at + 2) == LPAREN) { return true; }
                // A mutable array's `.ptr` is a `^mut` its user may write through
                if (type(at + 1) == IDENT && at + 1 < tokens_.size() &&
                    tokens_[at + 1].slice == "ptr") {
                    return true;
                }
                at += 2;
                continue;
            }
            if (type(at) == LBRACKET) {
                usize depth{0};
                bool  slices{false};
                for (; at < tokens_.size(); ++at) {
                    depth += type(at) == LBRACKET ? 1 : 0;
                    depth -= type(at) == RBRACKET ? 1 : 0;
                    slices =
                        slices || (depth == 1 && (type(at) == DOT_DOT || type(at) == DOT_DOT_EQ));
                    if (depth == 0) { break; }
                }
                // A slice of a mutable array may be a `[]mut` its user writes through
                if (slices) { return true; }
                ++at;
                continue;
            }
            break;
        }
        return type(at) == ASSIGN || syntax::token_type::get_compound_base_op(type(at)).has_value();
    }

    // The first token at or after `at`
    [[nodiscard]] auto first_at(source_location at) const -> usize {
        const auto found{
            std::ranges::lower_bound(tokens_, at, {}, [](const syntax::token_t& token) {
                return source_location{token.line, token.column};
            })};
        return static_cast<usize>(found - tokens_.begin());
    }

  private:
    std::vector<syntax::token_t> tokens_;
};

[[nodiscard]] auto exempt(std::string_view name) -> bool {
    return name.empty() || name.starts_with('_');
}

// Builds the list for one module
class finder {
  public:
    explicit finder(const mod::module_t& m)
        : tree_{m.ast}, index_{m.index}, spelled_{m.tokens()}, written_{m.tokens()} {
        collect_members();
    }

    auto run() -> std::vector<unused_name> {
        for (const auto root : tree_) { top_level(root); }
        functions();
        // A probe's block is never run, so what it leaves unused is no one's to fix
        const auto probed{probe_blocks()};
        std::erase_if(out_, [&](const unused_name& found) {
            return std::ranges::any_of(probed, [&](const source_span& block) {
                return block.start <= found.named.start && found.named.end <= block.end;
            });
        });
        return std::move(out_);
    }

  private:
    [[nodiscard]] auto span_of(ast::node_id id) const -> source_span {
        return {tree_.location_of(id), tree_.end_location_of(id)};
    }

    // The block each `@compiles` and `@compileErrors` is given
    [[nodiscard]] auto probe_blocks() const -> std::vector<source_span> {
        std::vector<source_span> blocks;
        for (const auto id : tree_.nodes_of<ast::call_expr>()) {
            const auto& call{tree_.get_as<ast::call_expr>(id)};
            const auto  builtin{ast::node_id{call.function}.get_builtin()};
            const bool  probes{builtin == syntax::builtin_t::COMPILES ||
                               builtin == syntax::builtin_t::COMPILE_ERRORS};
            const auto  code{probes && !call.arguments.empty()
                                 ? call.arguments.front().as_opt<ast::expr_handle>()
                                 : stdx::none};
            if (code) { blocks.emplace_back(span_of(ast::node_id{*code})); }
        }
        return blocks;
    }

    // A type's or an impl's member declarations, which aren't locals however deep they sit
    auto collect_members() -> void {
        const auto add{[&](const auto& list) {
            for (const auto member : list) { members_.insert(ast::node_id{member}.get_index()); }
        }};
        const auto add_groups{[&](const auto& groups) {
            for (const auto& group : groups) {
                for (const auto& arm : group.arms) { add(arm.items); }
            }
        }};
        for (const auto id : tree_.nodes_of<ast::struct_expr>()) {
            const auto& st{tree_.get_as<ast::struct_expr>(id)};
            add(st.members);
            add_groups(st.member_cfg_groups);
        }
        for (const auto id : tree_.nodes_of<ast::union_expr>()) {
            const auto& un{tree_.get_as<ast::union_expr>(id)};
            add(un.members);
            add_groups(un.member_cfg_groups);
        }
        for (const auto id : tree_.nodes_of<ast::enum_expr>()) {
            const auto& en{tree_.get_as<ast::enum_expr>(id)};
            add(en.members);
            add_groups(en.member_cfg_groups);
        }
        for (const auto id : tree_.nodes_of<ast::impl_stmt>()) {
            const auto& impl{tree_.get_as<ast::impl_stmt>(id)};
            add(impl.members);
            add_groups(impl.member_cfg_groups);
        }
    }

    auto report(std::string_view name, unused_kind kind, source_span named, source_span statement)
        -> void {
        out_.emplace_back<unused_name>(
            {.name = name, .kind = kind, .named = named, .statement = statement});
    }

    // Reports an import nothing before `end` names, where a `test` runs the tests of a `tested` one
    auto unused_import(ast::node_id id, source_location end, bool tested) -> void {
        const auto& import{tree_.get_as<ast::import_stmt>(id)};
        const auto  named{import.get_name(tree_)};
        if (!named || exempt(named->second) ||
            ast::import_stmt::access(id) != ast::access_level::FILE) {
            return;
        }

        // Loading std alone brings its panic handlers and test runner
        const auto library{tree_.get_as_opt<ast::identifier_expr>(import.payload)};
        if (library && (library->name == "std" || (tested && !import.alias))) { return; }

        const auto at{span_of(ast::node_id{named->first})};
        const bool local{end != file_end_};
        if (spelled_.used(named->second, at.start, local ? at.start : source_location{0, 0}, end)) {
            return;
        }
        // A type's own import is reached through the type too
        if (members_.contains(id.get_index()) && spelled_.used_as_member(named->second)) { return; }
        report(named->second, unused_kind::IMPORT, at, tested ? source_span{} : span_of(id));
        out_.back().aliased = import.alias.has_value();
    }

    // A private top-level declaration or an import nothing else in the file names
    auto top_level(ast::node_id id) -> void {
        if (const auto cfg{tree_.get_as_opt<ast::cfg_stmt>(id)}) {
            for (const auto& arm : cfg->arms) {
                for (const auto item : arm.items) { top_level(ast::node_id{item}); }
            }
            return;
        }
        if (tree_.get_as_opt<ast::import_stmt>(id)) { return unused_import(id, file_end_, false); }

        const auto decl{tree_.get_as_opt<ast::decl_stmt>(id)};
        if (!decl || decl->is_synthesized || decl->destructure) { return; }
        using enum ast::decl_modifiers;
        if (decl->access() != ast::access_level::FILE || decl->has_modifier(EXTERN) ||
            decl->has_modifier(EXPORT) || decl->has_modifier(WEAK)) {
            return;
        }
        const auto name{tree_.get_as_opt<ast::identifier_expr>(decl->name)};
        if (!name || exempt(name->name)) { return; }
        const auto at{span_of(ast::node_id{decl->name})};
        if (!spelled_.used(name->name, at.start, {0, 0}, file_end_)) {
            report(name->name, unused_kind::DECLARATION, at, span_of(id));
        }
    }

    // Each function's parameters and locals, and each test's locals
    auto functions() -> void {
        std::vector<source_span> bodies;
        for (const auto id : tree_.nodes_of<ast::function_expr>()) {
            const auto& fn{tree_.get_as<ast::function_expr>(id)};
            if (!fn.body) { continue; }
            bodies.emplace_back(span_of(ast::node_id{*fn.body}));
            // A naked function's assembly reads its parameters from where the caller put them
            if (is_naked(fn)) { continue; }
            // A parameter is in scope over later parameters, the return type and the body
            const auto inside{span_of(id)};
            for (const auto& param : fn.parameters) {
                const auto name{tree_.get_as_opt<ast::identifier_expr>(ast::node_id{param.name})};
                if (!name || exempt(name->name)) { continue; }
                const auto at{span_of(ast::node_id{param.name})};
                if (!spelled_.used(name->name, at.start, inside.start, inside.end)) {
                    report(name->name, unused_kind::PARAMETER, at, {});
                }
            }
        }
        for (const auto id : tree_.nodes_of<ast::test_stmt>()) {
            bodies.emplace_back(span_of(ast::node_id{tree_.get_as<ast::test_stmt>(id).block}));
        }

        // A local is in scope from its declaration to the end of the body around it
        struct local {
            ast::node_id              id;
            source_span               statement;
            stdx::option<source_span> around{};
        };
        std::vector<local> locals;
        for (const auto id : tree_.nodes_of<ast::decl_stmt>()) {
            if (members_.contains(id.get_index())) { continue; }
            const auto& decl{tree_.get_as<ast::decl_stmt>(id)};
            if (decl.is_synthesized || decl.destructure) { continue; }
            locals.emplace_back<local>({.id = id, .statement = span_of(id)});
        }
        innermost_bodies(bodies, locals);

        for (const auto& [id, statement, around] : locals) {
            if (!around) { continue; }
            const auto& decl{tree_.get_as<ast::decl_stmt>(id)};
            const auto  name{tree_.get_as_opt<ast::identifier_expr>(decl.name)};
            if (!name || exempt(name->name)) { continue; }
            const auto at{span_of(ast::node_id{decl.name})};
            if (!spelled_.used(name->name, at.start, at.start, around->end)) {
                // One with something to drop is kept for what that does, as a lock's guard is
                if (index_.dropped(id.get_index())) { continue; }
                report(name->name, unused_kind::LOCAL, at, statement);
                continue;
            }
            if (decl.has_modifier(ast::decl_modifiers::MUT)) { unwritten(name->name, at, *around); }
        }
        imports(bodies);
        captures(std::move(bodies));
    }

    // An import in a body, or a private one among a type's members
    auto imports(const std::vector<source_span>& bodies) -> void {
        struct imported {
            ast::node_id              id;
            source_span               statement;
            stdx::option<source_span> around{};
        };
        std::vector<source_span> tests;
        for (const auto id : tree_.nodes_of<ast::test_stmt>()) { tests.emplace_back(span_of(id)); }
        const auto tested{[&](const source_span& statement) {
            return std::ranges::any_of(tests, [&](const source_span& test) {
                return test.start <= statement.start && statement.end <= test.end;
            });
        }};

        std::vector<imported> found;
        for (const auto id : tree_.nodes_of<ast::import_stmt>()) {
            if (members_.contains(id.get_index())) {
                unused_import(id, file_end_, tested(span_of(id)));
            } else {
                found.emplace_back<imported>({.id = id, .statement = span_of(id)});
            }
        }
        innermost_bodies(bodies, found);

        for (const auto& [id, statement, around] : found) {
            if (around) { unused_import(id, around->end, tested(statement)); }
        }
    }

    // Whether a function literal is `@[naked]`, itself or through the declaration it initializes
    [[nodiscard]] auto is_naked(const ast::function_expr& fn) const -> bool {
        const auto naked{[](const stdx::option<ast::attribute_list>& attributes) {
            return attributes && attributes->find(ast::attribute_kind::NAKED);
        }};
        if (naked(fn.attributes)) { return true; }
        const auto decl{fn.declaring_decl ? tree_.get_as_opt<ast::decl_stmt>(*fn.declaring_decl)
                                          : stdx::none};
        return decl && naked(decl->attributes);
    }

    // A `mut` name nothing in its scope may write to
    auto unwritten(std::string_view name, source_span at, source_span around) -> void {
        constexpr u64 LINE_SHIFT{32};
        const auto    key{(static_cast<u64>(at.start.line) << LINE_SHIFT) | at.start.column};
        if (exempt(name) || !checked_.insert(key).second) { return; }
        if (written_.to(name, at.end, around.end)) { return; }
        report(name, unused_kind::UNWRITTEN, at, {});
        out_.back().mut_keyword = written_.mut_before(at.start);
    }

    // Each `|mut x|` capture of a match arm, an `if`, a `while` or a `for`
    auto captures(std::vector<source_span> bodies) -> void {
        struct captured {
            ast::node_id              name;
            source_span               statement;
            stdx::option<source_span> around{};
        };
        std::vector<captured> found;
        const auto            add{[&](const ast::capture_t& capture) {
            const ast::node_id name{capture.payload};
            if (!capture.is_mut || !name.is<ast::identifier_expr>()) { return; }
            found.emplace_back<captured>({.name = name, .statement = span_of(name)});
        }};
        const auto            add_opt{[&](const stdx::option<ast::capture_t>& capture) {
            if (capture) { add(*capture); }
        }};
        for (const auto id : tree_.nodes_of<ast::capture_pattern_expr>()) {
            add(tree_.get_as<ast::capture_pattern_expr>(id).capture);
        }
        for (const auto id : tree_.nodes_of<ast::bound_pattern_expr>()) {
            add(tree_.get_as<ast::bound_pattern_expr>(id).capture);
        }
        for (const auto id : tree_.nodes_of<ast::if_expr>()) {
            const auto& node{tree_.get_as<ast::if_expr>(id)};
            add_opt(node.payload_capture);
            add_opt(node.else_capture);
        }
        for (const auto id : tree_.nodes_of<ast::while_loop_expr>()) {
            const auto& node{tree_.get_as<ast::while_loop_expr>(id)};
            add_opt(node.payload_capture);
            add_opt(node.else_capture);
        }
        for (const auto id : tree_.nodes_of<ast::for_loop_expr>()) {
            for (const auto& capture : tree_.get_as<ast::for_loop_expr>(id).captures) {
                add(capture);
            }
        }
        innermost_bodies(std::move(bodies), found);

        // In source order, so the reports read top to bottom
        std::ranges::sort(found, [](const captured& a, const captured& b) {
            return a.statement.start < b.statement.start;
        });
        for (const auto& [name, at, around] : found) {
            if (!around) { continue; }
            unwritten(tree_.get_as<ast::identifier_expr>(name).name, at, *around);
        }
    }

    // Sets each local's innermost body holding its statement
    static auto innermost_bodies(std::vector<source_span> bodies, auto& locals) -> void {
        // Bodies nest or don't meet, so one walk in source order keeps the open ones on a stack
        std::ranges::sort(bodies, [](const source_span& a, const source_span& b) {
            return a.start != b.start ? a.start < b.start : b.end < a.end;
        });
        std::vector<usize> order(locals.size());
        for (usize i{0}; i < order.size(); ++i) { order[i] = i; }
        std::ranges::sort(order, [&](usize a, usize b) {
            return locals[a].statement.start < locals[b].statement.start;
        });

        std::vector<source_span> open;
        usize                    next{0};
        for (const auto i : order) {
            auto& at{locals[i]};
            for (; next < bodies.size() && bodies[next].start <= at.statement.start; ++next) {
                while (!open.empty() && open.back().end <= bodies[next].start) { open.pop_back(); }
                open.emplace_back(bodies[next]);
            }
            while (!open.empty() && open.back().end <= at.statement.start) { open.pop_back(); }
            for (const auto& held : open | std::views::reverse) {
                if (at.statement.end <= held.end) {
                    at.around = held;
                    break;
                }
            }
        }
    }

  private:
    const ast::AST&                  tree_;
    const sema::index::module_index& index_;
    spellings                        spelled_;
    writes                           written_;
    // The `mut` names looked at, as a destructuring's capture is also the declaration it makes
    ankerl::unordered_dense::set<u64> checked_;
    // Past every position in the file
    source_location                     file_end_{std::numeric_limits<usize>::max(), 0};
    ankerl::unordered_dense::set<usize> members_;
    std::vector<unused_name>            out_;
};

// The edit that has the pattern binding the name at `named` bind nothing there, if one does
[[nodiscard]] auto discarded_capture(const mod::module_t& m, const source_span& named)
    -> stdx::option<fix_edit> {
    const auto& tree{m.ast};
    for (const auto id : tree.nodes_of<ast::initializer_expr>()) {
        for (const auto& entry : tree.get_as<ast::initializer_expr>(id).initializers) {
            const auto bound{tree.get_as_opt<ast::capture_pattern_expr>(ast::node_id{entry.value})};
            if (!bound || tree.location_of(ast::node_id{*bound->capture.payload}) != named.start) {
                continue;
            }
            const auto end{tree.end_location_of(ast::node_id{entry.value})};
            if (!entry.shorthand || !entry.member) {
                return fix_edit{.span        = {tree.location_of(ast::node_id{entry.value}), end},
                                .replacement = "_"};
            }
            // All up to the closing `|`, for a name written like `@"a b"`
            const source_location closing{end.line, end.column - 1};
            const auto            held{m.source_between(named.start, closing)};
            const auto            written{held.substr(0, held.find_last_not_of(" \t\r\n") + 1)};
            return fix_edit{.span        = {tree.location_of(ast::node_id{*entry.member}), end},
                            .replacement = fmt::format(".{} = _", written)};
        }
    }
    return stdx::none;
}

} // namespace

auto unused_names(const mod::module_t& m) -> std::vector<unused_name> {
    PROFILE_FUNCTION();
    return finder{m}.run();
}

auto unused_reports(const mod::module_t& m, gsl::span<const std::string_view> kept)
    -> std::vector<unused_report> {
    // A file with syntax errors has names cut off from their uses, so it waits until it parses
    if (m.is_start || !m.parse_diagnostics.empty()) { return {}; }

    std::vector<unused_report> reports;
    const auto                 nolint{suppressions::of(std::string_view{m.source})};
    for (const auto& found : unused_names(m)) {
        if (found.kind == unused_kind::DECLARATION &&
            std::ranges::find(kept, found.name) != kept.end()) {
            continue;
        }
        if (found.kind == unused_kind::UNWRITTEN) {
            if (nolint.suppresses(found.named.start.line, error::UNUSED_MUT)) { continue; }
            diagnostic d{fmt::format("'{}' is declared `mut` but nothing writes to it", found.name),
                         error::UNUSED_MUT,
                         found.named};
            d.set_origin(m);
            if (found.mut_keyword) {
                d.with_fix("Remove `mut`", {{.span = *found.mut_keyword, .replacement = ""}});
            } else {
                d.with_note("`let mut` makes every name of its pattern mutable; write `|mut name|` "
                            "on the ones that change and drop the `mut` after `let`");
            }
            reports.emplace_back<unused_report>({std::move(d), found.named});
            continue;
        }
        if (nolint.suppresses(found.named.start.line, error::UNUSED_DECLARATION)) { continue; }
        const auto what{[&] {
            switch (found.kind) {
            case unused_kind::LOCAL:       return "Local";
            case unused_kind::PARAMETER:   return "Parameter";
            case unused_kind::DECLARATION: return "Declaration";
            case unused_kind::IMPORT:      return "Import";
            case unused_kind::UNWRITTEN:   break;
            }
            return "Name";
        }()};
        diagnostic d{fmt::format("{} '{}' is never used", what, found.name),
                     error::UNUSED_DECLARATION,
                     found.named};
        d.set_origin(m);
        // A name a pattern binds goes from the pattern, whatever it is a name of stays
        if (const auto dropped{discarded_capture(m, found.named)}) {
            d.with_fix("Discard it with `_`", {*dropped});
            reports.emplace_back<unused_report>({std::move(d), found.named});
            continue;
        }
        if (found.statement != source_span{}) {
            d.with_fix(fmt::format("Remove '{}'", found.name),
                       {{.span = found.statement, .replacement = ""}});
        }
        if (found.kind == unused_kind::IMPORT) {
            d.with_fix("Discard it with 'as _'",
                       {{.span        = found.named,
                         .replacement = found.aliased ? "_" : fmt::format("{} as _", found.name)}});
        } else {
            d.with_fix(fmt::format("Rename it '_{}'", found.name),
                       {{.span = found.named, .replacement = fmt::format("_{}", found.name)}});
        }
        reports.emplace_back<unused_report>({std::move(d), found.named});
    }
    return reports;
}

auto in_library(const mod::module_manager& modules, const std::filesystem::path& path) -> bool {
    constexpr std::array<std::string_view, 3> libraries{"std", "core", "compiler_rt"};
    return std::ranges::any_of(libraries, [&](std::string_view name) {
        const auto root{modules.find_loaded_library_module(name)};
        if (!root) { return false; }
        const auto folder{root->path.parent_path()};
        return std::ranges::mismatch(folder, path).in1 == folder.end();
    });
}

} // namespace ghoti::sema
