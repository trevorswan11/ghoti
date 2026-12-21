#include "driver/cmd/lsp/file_renames.hh"

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include <gsl/span>
#include <stdx/profiler.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/primitive.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// Whether `path` is `folder` or somewhere under it
[[nodiscard]] auto is_within(const std::filesystem::path& path, const std::filesystem::path& folder)
    -> bool {
    const auto [end, at]{std::ranges::mismatch(folder, path)};
    return end == folder.end();
}

} // namespace

auto moved_to(const std::filesystem::path& path, gsl::span<const moved_path> moves)
    -> std::filesystem::path {
    for (const auto& move : moves) {
        if (path == move.from) { return move.to; }
        if (is_within(path, move.from)) { return move.to / path.lexically_relative(move.from); }
    }
    return path;
}

auto import_edits(const mod::module_manager& manager, gsl::span<const moved_path> moves)
    -> std::vector<import_edit> {
    PROFILE_FUNCTION();
    std::vector<import_edit> out;
    manager.each_module([&](const std::filesystem::path& path, const mod::module_t& m) {
        // An import inside an `@cfg` block isn't one of the roots
        const auto importer{moved_to(path, moves).parent_path()};
        for (const auto id : m.ast.nodes_of<ast::import_stmt>()) {
            const auto& import_node{m.ast.get_as<ast::import_stmt>(id)};
            const auto  file{m.ast.get_as_opt<ast::string_expr>(import_node.payload)};
            if (!file || import_node.is_c_header) { continue; }

            // The same file, named from wherever the importer ends up
            const auto target{(m.parent_path / file->value).lexically_normal()};
            const auto text{moved_to(target, moves).lexically_relative(importer).generic_string()};
            if (text.empty() || text == file->value) { continue; }

            const auto start{m.ast.location_of(ast::node_id{import_node.payload})};
            const auto end{m.ast.end_location_of(import_node.payload)};
            if (start.line != end.line || end.column < start.column + 2) { continue; }
            out.emplace_back<import_edit>(
                {.at   = {.path = path,
                          .span = {{start.line, start.column + 1}, {end.line, end.column - 1}}},
                 .text = text});
        }
    });
    return out;
}

} // namespace ghoti::lsp
