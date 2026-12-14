#include "driver/package/edit.hh"

#include <algorithm>
#include <string>
#include <string_view>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/arena.hh"
#include "compiler/ast/ast.hh"
#include "compiler/ast/expression.hh"
#include "compiler/ast/id.hh"
#include "compiler/ast/statement.hh"
#include "compiler/syntax/parser.hh"
#include "support/source_file.hh"

namespace ghoti::package {

namespace {

constexpr std::string_view INDENT{"    "};

// A manifest's text with what its syntax says about where things are
class written_manifest {
  public:
    written_manifest(std::string_view text, const ast::AST& ast) : file_{text}, ast_{ast} {}

    [[nodiscard]] auto start_of(ast::node_id node) const -> usize {
        return file_.offset_of(ast_.location_of(node));
    }

    [[nodiscard]] auto end_of(ast::node_id node) const -> usize {
        return file_.offset_of(ast_.end_location_of(node));
    }

    // The blanks the line `node` starts on begins with
    [[nodiscard]] auto indent_of(ast::node_id node) const -> std::string {
        const auto line{file_.line_text(ast_.location_of(node).line).value_or(std::string_view{})};
        const auto blank{line.find_first_not_of(" \t")};
        return std::string{line.substr(0, blank == std::string_view::npos ? line.size() : blank)};
    }

    [[nodiscard]] auto line_of(ast::node_id node) const -> usize {
        return ast_.location_of(node).line;
    }

    // Where to write after `node`, past the comma that follows it when one does
    [[nodiscard]] auto after(ast::node_id node) const -> std::pair<usize, bool> {
        const std::string_view text{file_};
        const auto             end{end_of(node)};
        const auto             next{text.find_first_not_of(" \t", end)};
        if (next != std::string_view::npos && text[next] == ',') { return {next + 1, true}; }
        return {end, false};
    }

    // Where a line of its own goes after `at`: the end of that line when only blanks or a comment
    // are left on it, so a comment stays beside what it describes
    [[nodiscard]] auto line_end_after(usize at) const -> usize {
        const std::string_view text{file_};
        const auto             end{std::min(text.find('\n', at), text.size())};
        const auto             rest{text.substr(at, end - at)};
        const auto             first{rest.find_first_not_of(" \t\r")};
        const bool             only_comment{first == std::string_view::npos ||
                                            rest.substr(first).starts_with("//")};
        if (!only_comment) { return at; }
        // A carriage return before the line feed belongs to the line break
        return end > at && text[end - 1] == '\r' ? end - 1 : end;
    }

    // The initializer `node` is, with the `&` before it taken off
    [[nodiscard]] auto list_of(ast::node_id node) const
        -> stdx::option<std::pair<ast::node_id, const ast::initializer_expr&>> {
        if (const auto reference{ast_.get_as_opt<ast::reference_expr>(node)}) {
            node = ast::node_id{reference->rhs};
        }
        const auto list{ast_.get_as_opt<ast::initializer_expr>(node)};
        if (!list) { return stdx::none; }
        return std::pair<ast::node_id, const ast::initializer_expr&>{node, *list};
    }

    // The entry of `list` that sets the field `name`
    [[nodiscard]] auto field(const ast::initializer_expr& list, std::string_view name) const
        -> stdx::option<const ast::initializer_expr::initializer&> {
        for (const auto& entry : list.initializers) {
            if (entry.member &&
                ast_.get_as<ast::identifier_expr>(
                        ast_.get_as<ast::implicit_access_expr>(*entry.member).member)
                        .name == name) {
                return entry;
            }
        }
        return stdx::none;
    }

  private:
    source_file     file_;
    const ast::AST& ast_;
};

} // namespace

auto with_dependency(std::string_view text, std::string_view name, std::string_view path)
    -> stdx::result<std::string, std::string> {
    syntax::parser parser{text};
    ghoti::arena   arena;
    ast::AST       ast;
    if (!parser.consume(ast, arena).empty()) {
        return stdx::err{std::string{"the manifest has syntax errors"}};
    }

    stdx::option<ast::node_id> value;
    for (const auto root : ast.get_roots()) {
        const auto decl{ast.get_as_opt<ast::decl_stmt>(root)};
        if (decl && decl->value && ast.get_as<ast::identifier_expr>(decl->name).name == "package") {
            value.emplace(ast::node_id{*decl->value});
        }
    }
    const written_manifest written{text, ast};
    const auto             package{value ? written.list_of(*value) : stdx::none};
    if (!package) { return stdx::err{std::string{"the manifest declares no package"}}; }

    const auto  entry{fmt::format(".{{ .name = \"{}\", .path = .some(\"{}\") }}", name, path)};
    std::string out{text};
    const auto  dependencies{written.field(package->second, "dependencies")};
    if (!dependencies) {
        // A new field, after the compiler requirement when the package writes one
        const auto& fields{package->second.initializers};
        if (fields.empty()) { return stdx::err{std::string{"the package has no fields"}}; }
        const auto         ghoti{written.field(package->second, "ghoti")};
        const auto&        anchor{ghoti ? *ghoti : fields.back()};
        const ast::node_id anchor_value{anchor.value};
        const auto [at, has_comma]{written.after(anchor_value)};
        // One line for the whole package keeps it one line
        if (written.line_of(package->first) == written.line_of(anchor_value)) {
            out.insert(at,
                       fmt::format("{} .dependencies = &.{{ {} }}{}",
                                   has_comma ? "" : ",",
                                   entry,
                                   has_comma ? "," : ""));
            return out;
        }
        const auto indent{written.indent_of(anchor_value)};
        out.insert(
            written.line_end_after(at),
            fmt::format(
                "\n{}.dependencies = &.{{\n{}{}{},\n{}}},", indent, indent, INDENT, entry, indent));
        if (!has_comma) { out.insert(at, ","); }
        return out;
    }

    const ast::node_id written_value{dependencies->value};
    const auto         list{written.list_of(written_value)};
    if (!list) {
        return stdx::err{std::string{"the package's dependencies aren't written as '&.{ ... }'"}};
    }
    if (list->second.initializers.empty()) {
        const auto indent{written.indent_of(written_value)};
        out.replace(written.start_of(written_value),
                    written.end_of(written_value) - written.start_of(written_value),
                    fmt::format("&.{{\n{}{}{},\n{}}}", indent, INDENT, entry, indent));
        return out;
    }

    const ast::node_id last{list->second.initializers.back().value};
    const auto [at, has_comma]{written.after(last)};
    if (written.line_of(last) == written.line_of(written_value)) {
        // A list on one line stays on it
        out.insert(written.end_of(last), fmt::format(", {}", entry));
        return out;
    }
    out.insert(written.line_end_after(at), fmt::format("\n{}{},", written.indent_of(last), entry));
    if (!has_comma) { out.insert(at, ","); }
    return out;
}

} // namespace ghoti::package
