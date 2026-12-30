#include "driver/cmd/lsp/import_completion.hh"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "driver/cmd/lsp/cfg_hints.hh"
#include "driver/cmd/lsp/completion.hh"
#include "driver/cmd/lsp/completion_context.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/resolve.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "module/module.hh"
#include "sema/context.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"

namespace ghoti::lsp {

namespace {

// LSP's `CompletionItemKind` for a file and a folder
constexpr i32 KIND_FILE{17};
constexpr i32 KIND_FOLDER{19};
// The most items one answer holds, past which the client asks again as the word grows
constexpr usize MAX_ITEMS{200};
// The fewest letters typed before every loaded module is searched for them
constexpr usize            MIN_IMPORTABLE_WORD{2};
constexpr std::string_view SOURCE_EXTENSION{".gh"};

[[nodiscard]] auto lowered(char c) noexcept -> char {
    return static_cast<char>(std::tolower(static_cast<u8>(c)));
}

[[nodiscard]] auto starts_with_word(std::string_view name, std::string_view word) noexcept -> bool {
    return name.size() >= word.size() &&
           std::ranges::equal(
               stdx::string::substr(name, 0, word.size()), word, {}, lowered, lowered);
}

// Whether the letters of `word` appear in `label` in order, whatever their case
[[nodiscard]] auto matches(std::string_view label, std::string_view word) noexcept -> bool {
    usize at{0};
    for (const char c : label) {
        if (at < word.size() && lowered(c) == lowered(word[at])) { ++at; }
    }
    return at == word.size();
}

// The module an `import ... as name` of `m` brings in, when it's loaded
[[nodiscard]] auto imported_by(const mod::module_manager& manager,
                               const mod::module_t&       m,
                               const ast::import_stmt&    import_node)
    -> stdx::option<std::pair<std::string_view, gsl::not_null<const mod::module_t*>>> {
    const auto named{import_node.get_name(m.ast)};
    if (!named) { return stdx::none; }
    const auto found{imported_module(manager, m, import_node)};
    if (!found) { return stdx::none; }
    return std::pair{named->second, gsl::not_null<const mod::module_t*>{found.get()}};
}

using build_context = stdx::option<const sema::context&>;
using module_paths = ankerl::unordered_dense::map<gsl::not_null<const mod::module_t*>, std::string>;

// Every module `from` reaches from `root` through `pub import`s, by the path that reaches it
auto add_reachable(const mod::module_manager& manager,
                   const mod::module_t&       from,
                   const mod::module_t&       root,
                   const std::string&         path,
                   module_paths&              out,
                   build_context              ctx) -> void {
    if (!out.try_emplace(&root, path).second) { return; }
    for (const auto id : root.ast.get_roots()) {
        const auto import_node{root.ast.get_as_opt<ast::import_stmt>(id)};
        if (!import_node || !manager.reaches(ast::import_stmt::access(id), root, from) ||
            (ctx && is_left_out(root, id, *ctx))) {
            continue;
        }
        if (const auto next{imported_by(manager, root, *import_node)}) {
            add_reachable(
                manager, from, *next->second, fmt::format("{}.{}", path, next->first), out, ctx);
        }
    }
}

// Where a new `import` goes in `module`: the line after its last one, or its first line
[[nodiscard]] auto import_line(const mod::module_t& module) -> usize {
    usize line{0};
    for (const auto id : module.ast.get_roots()) {
        if (module.ast.get_as_opt<ast::import_stmt>(id)) {
            line = std::max(line, module.ast.end_location_of(id).line + 1);
        }
    }
    return line;
}

} // namespace

auto import_path_completions(const mod::module_t& module, const completion_context& context)
    -> json {
    PROFILE_FUNCTION();
    const std::string_view source{module.source};
    const json             replaced = {{"start", client_position(source, context.replaced.start)},
                                       {"end", client_position(source, context.replaced.end)}};
    auto                   out      = json::array();
    const auto             add{[&](std::string name, i32 kind) {
        out.push_back({
            {"label", name},
            {"kind", kind},
            {"textEdit", {{"range", replaced}, {"newText", name}}},
        });
    }};

    std::error_code ec;
    const auto      folder{(module.parent_path / context.import_folder).lexically_normal()};
    for (const auto& entry : std::filesystem::directory_iterator{folder, ec}) {
        const auto name{entry.path().filename().string()};
        if (name.starts_with('.')) { continue; }
        if (entry.is_directory(ec)) {
            add(name + "/", KIND_FOLDER);
        } else if (entry.path().extension() == SOURCE_EXTENSION && entry.path() != module.path) {
            add(name, KIND_FILE);
        }
    }
    return out;
}

auto import_name_completions(const mod::module_manager& manager, const mod::module_t& module)
    -> json {
    PROFILE_FUNCTION();
    auto       out = json::array();
    const auto add{[&](std::string name) {
        out.push_back({{"label", std::move(name)}, {"kind", completion_kind::MODULE}});
    }};
    // `std` is the one library every build has
    add("std");
    const auto package{manager.package_of(module.path)};
    if (package) {
        for (const auto& [name, root] : package->imports) { add(name); }
    }
    const bool too_early{package && std::ranges::contains(package->read_before, module.path)};
    if (!too_early && manager.package_root(module.parent_path)) {
        add(std::string{mod::PACKAGE_IMPORT});
    }

    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator{module.parent_path, ec}) {
        const auto name{entry.path().filename().string()};
        // A folder that a library or the package hides isn't what its name imports
        if (name != mod::PACKAGE_IMPORT && !manager.hidden_module(name, module.parent_path) &&
            path_utils::is_file(entry.path() / path_utils::DIRECTORY_MODULE)) {
            add(name);
        }
    }
    return out;
}

auto importable_completions(const mod::module_manager& manager,
                            const mod::module_t&       module,
                            const completion_context&  context,
                            build_context              ctx) -> json {
    PROFILE_FUNCTION();
    auto out = json::array();
    if (context.word.size() < MIN_IMPORTABLE_WORD) { return out; }
    const bool types_only{context.place == completion_place::TYPE};

    // What the file already names stays what it names, and what it imports is reached by alias
    ankerl::unordered_dense::set<std::string_view> taken;
    module_paths                                   reached;
    for (const auto id : module.ast.get_roots()) {
        if (const auto import_node{module.ast.get_as_opt<ast::import_stmt>(id)}) {
            if (const auto imported{imported_by(manager, module, *import_node)}) {
                taken.insert(imported->first);
                if (ctx && is_left_out(module, id, *ctx)) { continue; }
                add_reachable(
                    manager, module, *imported->second, std::string{imported->first}, reached, ctx);
            }
        } else if (const auto decl{module.ast.get_as_opt<ast::decl_stmt>(id)}) {
            if (const auto name{module.ast.get_as_opt<ast::identifier_expr>(decl->name)}) {
                taken.insert(name->name);
            }
        }
    }

    // The standard library's modules are named through `std`, which the file may still import
    module_paths in_std;
    const auto   std_root{manager.find_loaded_library_module("std")};
    if (std_root) { add_reachable(manager, module, *std_root, "std", in_std, ctx); }
    const auto std_folder{std_root ? std_root->parent_path : std::filesystem::path{}};

    // What the file's package depends on is named through the dependency, as `std` is
    module_paths in_dependencies;
    const auto   package{manager.package_of(module.path)};
    if (package) {
        for (const auto& [name, root] : package->imports) {
            if (const auto loaded{manager.find_loaded(root)}) {
                add_reachable(manager, module, *loaded, name, in_dependencies, ctx);
            }
        }
    }

    // A file above this one or beside its folder is named through the package's root, if it can be
    module_paths in_package;
    const bool   too_early{package && std::ranges::contains(package->read_before, module.path)};
    // A parameter or a local of that name would clash with the import wherever it is
    bool named{false};
    for (const auto id : module.ast.nodes_of<ast::identifier_expr>()) {
        named = named || module.ast.get_as<ast::identifier_expr>(id).name == mod::PACKAGE_IMPORT;
    }
    if (!too_early && !named) {
        const auto root{
            manager.find_loaded_library_module(mod::PACKAGE_IMPORT, module.parent_path)};
        if (root && root.get() != &module) {
            add_reachable(
                manager, module, *root, std::string{mod::PACKAGE_IMPORT}, in_package, ctx);
        }
    }

    const std::string_view source{module.source};
    const source_location  top{import_line(module), 0};
    const auto             importing{[&](std::string statement) {
        const json at = client_position(source, top);
        return json::array({json{{"range", {{"start", at}, {"end", at}}},
                                 {"newText", fmt::format("{}\n", statement)}}});
    }};

    manager.each_module([&](const std::filesystem::path& path, const mod::module_t& other) {
        if (&other == &module || other.is_start ||
            (manager.has_builtin_module() && &other == &manager.builtin_module())) {
            return;
        }

        // How the module is named from here, and the import that needs when there is none yet
        std::string        prefix;
        stdx::option<json> edits;
        if (const auto alias{reached.find(&other)}; alias != reached.end()) {
            prefix = alias->second;
        } else if (const auto found{in_std.find(&other)}; found != in_std.end()) {
            if (taken.contains("std")) { return; }
            prefix = found->second;
            edits  = importing("import std;");
        } else if (const auto reach{in_dependencies.find(&other)}; reach != in_dependencies.end()) {
            const auto dependency{stdx::string::substr(reach->second, 0, reach->second.find('.'))};
            if (taken.contains(dependency)) { return; }
            prefix = reach->second;
            edits  = importing(fmt::format("import {};", dependency));
        } else {
            // Another package's file is reached through that package, never by a path into it
            const auto owner{manager.package_of(path)};
            if (owner && (!package || owner.get() != package.get())) { return; }
            const auto relative{path.lexically_relative(module.parent_path)};
            const auto climbs{relative.native().starts_with(std::filesystem::path{".."}.native())};
            const auto through{climbs ? in_package.find(&other) : in_package.end()};
            const auto inside_std{!std_folder.empty() &&
                                  !path.lexically_relative(std_folder)
                                       .native()
                                       .starts_with(std::filesystem::path{".."}.native())};
            prefix = path_utils::module_name(path);
            if (through != in_package.end()) {
                prefix = through->second;
            } else if (relative.empty() || inside_std || taken.contains(prefix)) {
                return;
            }
            // The folder `prefix` beside this file is imported by its name, unless a library has it
            const bool by_name{relative ==
                                   std::filesystem::path{prefix} / path_utils::DIRECTORY_MODULE &&
                               prefix != mod::PACKAGE_IMPORT &&
                               !manager.hidden_module(prefix, module.parent_path)};
            edits = importing(
                through != in_package.end() ? fmt::format("import {};", mod::PACKAGE_IMPORT)
                : by_name ? fmt::format("import {};", prefix)
                          : fmt::format("import \"{}\" as {};", relative.generic_string(), prefix));
        }

        for (const auto id : other.ast.get_roots()) {
            const auto decl{other.ast.get_as_opt<ast::decl_stmt>(id)};
            if (!decl || decl->is_synthesized || !manager.reaches(decl->access(), other, module)) {
                continue;
            }
            const auto name{other.ast.get_as_opt<ast::identifier_expr>(decl->name)};
            if (!name || !starts_with_word(name->name, context.word) ||
                (types_only && !declares_type(other, *decl))) {
                continue;
            }

            const auto full{fmt::format("{}.{}", prefix, name->name)};
            json       item = {
                {"label", std::string{name->name}},
                {"kind", std::to_underlying(completion_kind_of(other, *decl))},
                {"detail", full},
                {"filterText", std::string{name->name}},
                {"insertText", full},
            };
            if (edits) { item.set("additionalTextEdits", json{edits->view()}); }
            attach_symbol(item, {.owner = &other, .name = ast::node_id{decl->name}});
            out.push_back(ranked(std::move(item), completion_rank::IMPORTABLE));
        }
    });
    return out;
}

auto completion_list(json_view items, std::string_view word, bool incomplete) -> json {
    if (items.size() <= MAX_ITEMS) {
        return {{"isIncomplete", incomplete}, {"items", json{items}}};
    }

    // Too many to send: the ones the word can match, the nearest first
    std::vector<std::pair<std::string, json_view>> kept;
    for (const auto item : items) {
        auto label{item.value("filterText", item.value("label", ""))};
        if (label.starts_with('@')) { label.erase(0, 1); }
        if (matches(label, word)) { kept.emplace_back(item.value("sortText", label), item); }
    }
    std::ranges::stable_sort(kept, {}, &std::pair<std::string, json_view>::first);

    auto out = json::array();
    for (usize i{0}; i < kept.size() && i < MAX_ITEMS; ++i) { out.push_back(json{kept[i].second}); }
    return {{"isIncomplete", true}, {"items", std::move(out)}};
}

} // namespace ghoti::lsp
