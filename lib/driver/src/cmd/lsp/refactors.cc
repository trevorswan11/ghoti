#include "driver/cmd/lsp/refactors.hh"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/kind.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/fixes.hh"
#include "compiler/sema/index.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

constexpr std::string_view EXTRACT_KIND{"refactor.extract"};
constexpr std::string_view INLINE_KIND{"refactor.inline"};
constexpr std::string_view REWRITE_KIND{"refactor.rewrite"};
constexpr std::string_view INDENT{"    "};

[[nodiscard]] auto before(source_location a, source_location b) noexcept -> bool {
    return a.line < b.line || (a.line == b.line && a.column <= b.column);
}

[[nodiscard]] auto holds(source_span outer, source_span inner) noexcept -> bool {
    return before(outer.start, inner.start) && before(inner.end, outer.end);
}

// What every refactor reads: the module, and the selection with the blanks around it cut off
class refactoring {
  public:
    refactoring(const mod::module_manager& manager,
                const sema::type_name_map& type_names,
                const mod::module_t&       module,
                const std::string&         uri,
                source_span                selection)
        : manager_{manager}, type_names_{type_names}, module_{module}, uri_{uri},
          selection_{trimmed(selection)} {}

    [[nodiscard]] auto all() -> json {
        extract_variable();
        extract_function();
        inline_variable();
        fill_fields();
        implement_members();
        if_to_match();
        return std::move(out_);
    }

  private:
    [[nodiscard]] auto tree() const noexcept -> const ast::AST& { return module_.ast; }

    // Where an expression starts, which for one written after its first operand is that operand's
    [[nodiscard]] auto start_of(ast::node_id node) const -> source_location {
        for (;;) {
            const auto first{[&]() -> stdx::option<ast::node_id> {
                if (const auto e{tree().get_as_opt<ast::call_expr>(node)}) {
                    return ast::node_id{e->function};
                }
                if (const auto e{tree().get_as_opt<ast::index_expr>(node)}) {
                    return ast::node_id{e->array};
                }
                if (const auto e{tree().get_as_opt<ast::dot_expr>(node)}) {
                    return ast::node_id{e->object};
                }
                if (const auto e{tree().get_as_opt<ast::binary_expr>(node)}) {
                    return ast::node_id{e->lhs};
                }
                if (const auto e{tree().get_as_opt<ast::assignment_expr>(node)}) {
                    return ast::node_id{e->lhs};
                }
                if (const auto e{tree().get_as_opt<ast::unwrap_expr>(node)}) {
                    return ast::node_id{e->operand};
                }
                if (const auto e{tree().get_as_opt<ast::initializer_expr>(node)}) {
                    return e->object_type.transform(
                        [](ast::expr_handle typed) { return ast::node_id{typed}; });
                }
                if (const auto e{tree().get_as_opt<ast::range_expr>(node)}) {
                    return e->lhs.transform([](ast::expr_handle low) { return ast::node_id{low}; });
                }
                return stdx::none;
            }()};
            if (!first) { return tree().location_of(node); }
            node = *first;
        }
    }

    [[nodiscard]] auto span_of(ast::node_id node) const -> source_span {
        const auto start{start_of(node)};
        const auto written{tree().location_of(node)};
        return {before(start, written) ? start : written, tree().end_location_of(node)};
    }

    [[nodiscard]] auto trimmed(source_span selection) const -> source_span {
        const std::string_view     text{module_.source};
        auto                       start{module_.source.offset_of(selection.start)};
        auto                       end{module_.source.offset_of(selection.end)};
        constexpr std::string_view BLANK{" \t\r\n"};
        while (start < end && BLANK.contains(text[start])) { ++start; }
        while (end > start && BLANK.contains(text[end - 1])) { --end; }
        return {module_.source.location_of(start), module_.source.location_of(end)};
    }

    [[nodiscard]] auto text_of(source_span span) const -> std::string_view {
        return module_.source_between(span.start, span.end);
    }

    [[nodiscard]] auto indent_of(usize line) const -> std::string_view {
        const auto text{module_.source.line_text(line).value_or("")};
        return text.substr(0, std::min(text.find_first_not_of(" \t"), text.size()));
    }

    [[nodiscard]] auto edit(source_span span, std::string text) const -> json {
        const std::string_view source{module_.source};
        return {{"range",
                 {{"start", client_position(source, span.start)},
                  {"end", client_position(source, span.end)}}},
                {"newText", std::move(text)}};
    }

    auto offer(std::string title, std::string_view kind, std::vector<json> edits) -> void {
        auto changes = json::object();
        changes.set(uri_, json::array(std::move(edits)));
        out_.push_back({
            {"title", std::move(title)},
            {"kind", kind},
            {"edit", {{"changes", std::move(changes)}}},
        });
    }

    // The expression the selection covers exactly, none when it covers nothing or only part of one
    [[nodiscard]] auto selected_expression() const -> stdx::option<ast::node_id> {
        if (selection_.start == selection_.end) { return stdx::none; }
        for (const auto node : tree().all_nodes()) {
            if (node.get_kind() < ast::node_kind::BLOCK_STATEMENT && span_of(node) == selection_) {
                return node;
            }
        }
        return stdx::none;
    }

    // The innermost node of type `Node` around the selection
    template <typename Node> [[nodiscard]] auto enclosing() const -> stdx::option<ast::node_id> {
        stdx::option<ast::node_id> found;
        for (const auto node : tree().template nodes_of<Node>()) {
            const auto span{span_of(node)};
            if (holds(span, selection_) && (!found || holds(span_of(*found), span))) {
                found = node;
            }
        }
        return found;
    }

    // The statement of the innermost block around the selection that holds it
    [[nodiscard]] auto enclosing_statement() const -> stdx::option<ast::node_id> {
        const auto block{enclosing<ast::block_stmt>()};
        if (!block) { return stdx::none; }
        for (const auto statement : tree().get_as<ast::block_stmt>(*block)) {
            if (holds(span_of(*statement), selection_)) { return ast::node_id{*statement}; }
        }
        return stdx::none;
    }

    // `stem`, or `stem2` and so on when a name in scope at the selection is already that
    [[nodiscard]] auto fresh_name(std::string_view stem) const -> std::string {
        std::vector<std::string_view> taken;
        for (const auto s : module_.index.symbols().visible_at(module_, selection_.start)) {
            taken.emplace_back(tree().get_as<ast::identifier_expr>(s->name).name);
        }
        for (const auto root : tree().get_roots()) {
            if (const auto decl{tree().get_as_opt<ast::decl_stmt>(root)}) {
                if (const auto name{tree().get_as_opt<ast::identifier_expr>(decl->name)}) {
                    taken.emplace_back(name->name);
                }
            }
        }
        std::string name{stem};
        for (usize n{2}; std::ranges::contains(taken, std::string_view{name}); ++n) {
            name = fmt::format("{}{}", stem, n);
        }
        return name;
    }

    auto extract_variable() -> void {
        const auto value{selected_expression()};
        const auto statement{enclosing_statement()};
        if (!value || !statement) { return; }
        // A statement that is all the selection has nothing left to stand where it was
        const auto whole{tree().get_as_opt<ast::expr_stmt>(*statement)};
        if (whole && span_of(ast::node_id{whole->expression}) == selection_) { return; }

        const auto        name{fresh_name("extracted")};
        const auto        at{tree().location_of(*statement)};
        const source_span here{at, at};
        offer("Extract to a variable",
              EXTRACT_KIND,
              {edit(here,
                    fmt::format("let {} = {};\n{}", name, text_of(selection_), indent_of(at.line))),
               edit(selection_, name)});
    }

    auto extract_function() -> void {
        const auto value{selected_expression()};
        const auto type{value ? module_.get_sema_type_opt(*value) : stdx::none};
        if (!type) { return; }
        // A write to a local would be to the function's own copy of it
        for (const auto node : tree().nodes_of<ast::assignment_expr>()) {
            if (holds(selection_, span_of(node))) { return; }
        }

        // Each local the selection reads is handed over, in the order it's first read
        std::vector<std::string>                               parameters, arguments;
        std::vector<gsl::not_null<const sema::index::symbol*>> seen;
        const auto&                                            symbols{module_.index.symbols()};
        for (const auto& name : module_.index.occurrences()) {
            if (!holds(selection_, name.span) || !name.symbol ||
                name.symbol->owner.get() != &module_) {
                continue;
            }
            const auto declared{symbols.find(name.symbol->name)};
            if (!declared || !declared->scope) { continue; }
            if (holds(selection_, span_of(declared->name))) { continue; }
            if (std::ranges::contains(seen, gsl::not_null{&*declared})) { continue; }
            const auto local_type{module_.get_sema_type_opt(declared->name)};
            const auto spelled{tree().get_as<ast::identifier_expr>(declared->name).name};
            // `self` is only a parameter's name in a method, which this isn't
            if (!local_type || spelled == "self") { return; }
            seen.emplace_back(&*declared);
            parameters.emplace_back(
                fmt::format("{}: {}", spelled, local_type->to_string(type_names_)));
            arguments.emplace_back(spelled);
        }

        // The function goes before the declaration the selection is in
        const auto home{std::ranges::find_if(tree().get_roots(), [&](ast::node_id root) {
            return holds(span_of(root), selection_);
        })};
        if (home == tree().get_roots().end()) { return; }
        const auto            name{fresh_name("extracted")};
        const source_location top{tree().location_of(*home).line, 0};
        offer("Extract to a function",
              EXTRACT_KIND,
              {edit({top, top},
                    fmt::format("const {} = fn({}): {} {{\n{}return {};\n}};\n\n",
                                name,
                                fmt::join(parameters, ", "),
                                type->to_string(type_names_),
                                INDENT,
                                text_of(selection_))),
               edit(selection_, fmt::format("{}({})", name, fmt::join(arguments, ", ")))});
    }

    auto inline_variable() -> void {
        const auto named{module_.index.at(selection_.start)};
        if (!named || !named->symbol || named->symbol->owner.get() != &module_) { return; }
        const auto declared{module_.index.symbols().find(named->symbol->name)};
        const auto decl{declared && declared->decl && declared->scope
                            ? tree().get_as_opt<ast::decl_stmt>(*declared->decl)
                            : stdx::none};
        if (!decl || !decl->value || decl->has_modifier(ast::decl_modifiers::MUT)) { return; }

        // Anything but a name, a literal, a call or a member keeps its grouping in parentheses
        const ast::node_id value{*decl->value};
        const auto         kind{value.get_kind()};
        const bool         atomic{
            kind == ast::node_kind::IDENTIFIER_EXPRESSION ||
            kind == ast::node_kind::CALL_EXPRESSION || kind == ast::node_kind::DOT_EXPRESSION ||
            kind == ast::node_kind::INDEX_EXPRESSION || kind == ast::node_kind::STRING_EXPRESSION ||
            kind == ast::node_kind::INT_LITERAL_EXPRESSION ||
            kind == ast::node_kind::FLOAT_LITERAL_EXPRESSION ||
            kind == ast::node_kind::BOOL_EXPRESSION};
        const auto text{text_of(span_of(value))};
        const auto written{atomic ? std::string{text} : fmt::format("({})", text)};

        std::vector<json> edits;
        const auto        own{span_of(declared->name)};
        for (const auto& use : module_.index.occurrences()) {
            if (use.symbol && *use.symbol == *named->symbol && use.span != own) {
                edits.emplace_back(edit(use.span, written));
            }
        }
        if (edits.empty()) { return; }

        // The declaration goes with its line when it has the line to itself
        const auto statement{span_of(*declared->decl)};
        const bool alone{
            text_of({{statement.start.line, 0}, statement.start}).find_first_not_of(" \t") ==
                std::string_view::npos &&
            statement.end.column ==
                module_.source.line_text(statement.end.line).value_or("").size()};
        edits.emplace_back(edit(
            alone ? source_span{{statement.start.line, 0}, {statement.end.line + 1, 0}} : statement,
            ""));
        offer(fmt::format("Inline '{}'", tree().get_as<ast::identifier_expr>(declared->name).name),
              INLINE_KIND,
              std::move(edits));
    }

    // A struct's field as an initializer sees it
    struct field {
        std::string_view name;
        bool             defaulted;
        bool             reachable; // Whether this module may name it
    };

    // The fields of the struct `node` initializes: as its type is written when it names one, since
    // an initializer missing fields is an error analysis gives no type, or else as analysis has it
    [[nodiscard]] auto fields_of(ast::node_id node) const -> std::vector<field> {
        std::vector<field> out;
        const auto&        init{tree().get_as<ast::initializer_expr>(node)};
        const auto         path{init.object_type ? path_of(tree(), ast::node_id{*init.object_type})
                                                 : stdx::none};
        const auto         found{path ? resolve_declaration(manager_, module_, *path) : stdx::none};
        const auto written{found && found->decl->value
                               ? found->owner->ast.get_as_opt<ast::struct_expr>(*found->decl->value)
                               : stdx::none};
        if (written) {
            const auto& home{*found->owner};
            for (const auto& declared : written->fields) {
                out.emplace_back<field>(
                    {.name      = home.ast.get_as<ast::identifier_expr>(declared.name).name,
                     .defaulted = declared.default_value.has_value(),
                     .reachable = &home == &module_ || declared.is_public()});
            }
            return out;
        }

        const auto type{module_.get_sema_type_opt(node)};
        const auto st{type ? type->get_data().as_opt<sema::types::struct_t>() : stdx::none};
        for (usize i{0}; st && i < st->field_names.size(); ++i) {
            out.emplace_back<field>(
                {.name = st->field_names[i],
                 .defaulted =
                     i < st->ast_fields.size() && st->ast_fields[i].default_value.has_value(),
                 .reachable = &st->enclosing == &module_ || st->is_field_public(i)});
        }
        return out;
    }

    auto fill_fields() -> void {
        const auto node{enclosing<ast::initializer_expr>()};
        if (!node) { return; }
        const auto&                   init{tree().get_as<ast::initializer_expr>(*node)};
        std::vector<std::string_view> written;
        for (const auto& entry : init.initializers) {
            if (!entry.member) { return; }
            const auto& access{tree().get_as<ast::implicit_access_expr>(*entry.member)};
            written.emplace_back(tree().get_as<ast::identifier_expr>(access.member).name);
        }

        // A field with a default is left to it, and one that can't be named from here is left out
        std::vector<std::string> missing;
        for (const auto& declared : fields_of(*node)) {
            if (!std::ranges::contains(written, declared.name) && !declared.defaulted &&
                declared.reachable) {
                missing.emplace_back(fmt::format(".{} = undefined", declared.name));
            }
        }
        if (missing.empty()) { return; }

        // They follow the last thing written before the closing brace
        const std::string_view source{module_.source};
        const auto             brace{module_.source.offset_of(tree().end_location_of(*node)) - 1};
        const auto             last{source.find_last_not_of(" \t\r\n", brace - 1)};
        if (last == std::string_view::npos || source[brace] != '}') { return; }
        const auto at{module_.source.location_of(last + 1)};
        const auto lead{source[last] == '{' || source[last] == ',' ? " " : ", "};
        const auto tail{last + 1 == brace ? " " : ""};
        offer("Fill in the missing fields",
              REWRITE_KIND,
              {edit({at, at}, fmt::format("{}{}{}", lead, fmt::join(missing, ", "), tail))});
    }

    auto implement_members() -> void {
        const auto block{enclosing<ast::impl_stmt>()};
        if (!block) { return; }
        const auto& impl{tree().get_as<ast::impl_stmt>(*block)};
        const auto  path{impl.interface_type ? type_path_of(tree(), *impl.interface_type)
                                             : stdx::none};
        const auto  found{path ? resolve_declaration(manager_, module_, *path) : stdx::none};
        if (!found || !found->decl->value) { return; }
        const auto& home{*found->owner};
        const auto  iface{home.ast.get_as_opt<ast::interface_expr>(*found->decl->value)};
        if (!iface) { return; }

        std::vector<std::string_view> written;
        for (const auto member : impl.members) {
            if (const auto decl{tree().get_as_opt<ast::decl_stmt>(member)}) {
                written.emplace_back(tree().get_as<ast::identifier_expr>(decl->name).name);
            }
        }

        // Each method the interface leaves without a body, as the interface declares it
        std::vector<std::string> lines;
        for (const auto& method : iface->methods) {
            const auto name{home.ast.get_as_opt<ast::identifier_expr>(method.name)};
            const auto fn{home.ast.get_as_opt<ast::function_expr>(method.signature)};
            if (!name || !fn || fn->body || std::ranges::contains(written, name->name)) {
                continue;
            }
            const auto start{home.ast.location_of(ast::node_id{method.name})};
            const auto line{home.source.line_text(start.line).value_or("")};
            const auto first{std::min(line.find_first_not_of(" \t"), line.size())};
            lines.emplace_back(fmt::format(
                "{} {{",
                home.source_between({start.line, first},
                                    home.ast.end_location_of(fn->explicit_return_type))));
            lines.emplace_back(fmt::format("{}unreachable;", INDENT));
            lines.emplace_back("};");
        }
        if (lines.empty()) { return; }
        const auto appended{sema::append_lines_edit(module_, *block, lines)};
        if (!appended) { return; }
        offer("Implement the missing members",
              REWRITE_KIND,
              {edit(appended->span, appended->replacement)});
    }

    // The `if` an `else` holds, written bare or as the only statement there is
    [[nodiscard]] auto chained(ast::stmt_handle alternate) const -> stdx::option<ast::node_id> {
        const ast::node_id node{*alternate};
        if (tree().get_as_opt<ast::if_expr>(node)) { return node; }
        const auto statement{tree().get_as_opt<ast::expr_stmt>(node)};
        if (statement && tree().get_as_opt<ast::if_expr>(statement->expression)) {
            return ast::node_id{statement->expression};
        }
        return stdx::none;
    }

    auto if_to_match() -> void {
        // The chain starts at the outermost `if` whose first line the selection is on
        stdx::option<ast::node_id> first;
        for (const auto node : tree().nodes_of<ast::if_expr>()) {
            const auto span{span_of(node)};
            if (span.start.line == selection_.start.line && holds(span, selection_) &&
                (!first || holds(span, span_of(*first)))) {
                first = node;
            }
        }
        if (!first) { return; }

        // Every link compares the same subject for equality, which is what a `match` does
        std::string_view          subject;
        std::vector<std::string>  arms;
        stdx::option<std::string> otherwise;
        for (stdx::option<ast::node_id> link{first}; link;) {
            const auto& test{tree().get_as<ast::if_expr>(*link)};
            if (!test.condition || test.payload_capture || test.comptime_condition) { return; }
            const ast::node_id condition{*test.condition};
            const auto         compared{tree().get_as_opt<ast::binary_expr>(condition)};
            if (!compared || condition.get_token_type() != syntax::token_type_t::EQ) { return; }
            const auto left{text_of(span_of(ast::node_id{compared->lhs}))};
            if (!subject.empty() && left != subject) { return; }
            subject = left;
            arms.emplace_back(fmt::format("{} => {},",
                                          text_of(span_of(ast::node_id{compared->rhs})),
                                          text_of(span_of(ast::node_id{*test.consequence}))));

            link = stdx::none;
            if (test.alternate) {
                link = chained(*test.alternate);
                if (!link) {
                    otherwise = std::string{text_of(span_of(ast::node_id{**test.alternate}))};
                }
            }
        }
        if (arms.size() < 2) { return; }
        arms.emplace_back(fmt::format("_ => {},", otherwise.value_or("{}")));

        const auto  span{span_of(*first)};
        const auto  indent{indent_of(span.start.line)};
        std::string text{fmt::format("match ({}) {{\n", subject)};
        for (const auto& arm : arms) { text += fmt::format("{}{}{}\n", indent, INDENT, arm); }
        text += fmt::format("{}}}", indent);
        offer("Convert to a 'match'", REWRITE_KIND, {edit(span, std::move(text))});
    }

  private:
    const mod::module_manager& manager_;
    const sema::type_name_map& type_names_;
    const mod::module_t&       module_;
    const std::string&         uri_;
    source_span                selection_;
    json                       out_ = json::array();
};

} // namespace

auto refactor_actions(const mod::module_manager& manager,
                      const sema::type_name_map& type_names,
                      const mod::module_t&       module,
                      const std::string&         uri,
                      source_span                selection) -> json {
    PROFILE_FUNCTION();
    return refactoring{manager, type_names, module, uri, selection}.all();
}

} // namespace ghoti::lsp
