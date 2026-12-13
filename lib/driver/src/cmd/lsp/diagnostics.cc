#include "driver/cmd/lsp/diagnostics.hh"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/error.hh"
#include "compiler/sema/type.hh"
#include "compiler/syntax/token.hh"
#include "compiler/syntax/token_type.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"
#include "support/source_file.hh"
#include "support/string_utils.hh"

namespace ghoti::lsp {

namespace {

// LSP DiagnosticSeverity: 1 = Error, 2 = Warning; absent lets the client pick its own default
[[nodiscard]] auto severity_of(stdx::option<diagnostic_level> level) -> stdx::option<i32> {
    return level.transform([](diagnostic_level l) { return static_cast<i32>(l); });
}

class diagnostic_converter {
  public:
    diagnostic_converter(const mod::module_t& module, const source_text_lookup& lookup)
        : module_{module}, lookup_{lookup} {}

    // `origin` is the file the primary span points into, when it isn't this module
    [[nodiscard]] auto convert(const detail::formattable_diagnostic& d,
                               stdx::option<const mod::module_t&>    origin = stdx::none) const
        -> json {
        std::string message{d.message};
        auto        related = json::array();
        if (d.span && !d.primary_label.empty()) {
            const auto& primary_path{origin ? origin->path : module_.path};
            related.push_back(related_entry(primary_path, *d.span, d.primary_label));
        }
        for (const auto& label : d.labels) {
            related.push_back(related_entry(label.at.path, label.at.span, label.text));
        }
        for (const auto& note : d.notes) {
            if (note.at) {
                related.push_back(related_entry(note.at->path, note.at->span, note.text));
            } else {
                message += fmt::format("\nnote: {}", note.text);
            }
        }

        json entry{
            {"range",
             d.span ? range_of(*d.span, module_.source) : range_of(stdx::none, module_.source)},
            {"message", std::move(message)},
            {"source", "ghoti"},
            {"code", std::string{d.error_name}},
        };
        if (const auto severity{severity_of(d.level)}) { entry.set("severity", *severity); }
        if (!related.empty()) { entry.set("relatedInformation", std::move(related)); }

        // Fixes reside in `data`, which a client sends back when it asks for code actions
        if (!d.fixes.empty() && !origin) {
            auto fixes = json::array();
            for (const auto& fix : d.fixes) {
                auto edits = json::array();
                for (const auto& edit : fix.edits) {
                    // An edit in another file is read against that file's text
                    const auto other{edit.file && lookup_ ? lookup_(*edit.file) : stdx::none};
                    if (edit.file && !other) { continue; }
                    json entry_edit = {
                        {"range", range_of(edit.span, other ? *other : module_.source)},
                        {"newText", edit.replacement},
                    };
                    if (edit.file) { entry_edit.set("uri", path_utils::path_to_uri(*edit.file)); }
                    edits.push_back(std::move(entry_edit));
                }
                fixes.push_back({
                    {"title", fix.title},
                    {"preferred", fix.applicability == fix_applicability::MACHINE},
                    {"edits", std::move(edits)},
                });
            }
            entry.set("data", {{"fixes", std::move(fixes)}});
        }
        return entry;
    }

    [[nodiscard]] auto related_entry(const std::filesystem::path& path,
                                     source_span                  span,
                                     std::string_view             message) const -> json {
        const auto source{path == module_.path ? stdx::option<const source_file&>{module_.source}
                          : lookup_            ? lookup_(path)
                                               : stdx::none};
        return {
            {"location",
             {{"uri", path_utils::path_to_uri(path)},
              {"range", range_of(span, source.value_or(empty_source()))}}},
            {"message", std::string{message}},
        };
    }

  private:
    const mod::module_t&      module_;
    const source_text_lookup& lookup_;
};

// Sorted like the terminal output, so the order analysis ran in never shows
auto sort_by_position(std::vector<json>& diagnostics) -> void {
    const auto key{[](json_view d) {
        const auto start{d.member("range").member("start")};
        return std::tuple{start.value("line", i64{0}),
                          start.value("character", i64{0}),
                          d.value("code", ""),
                          d.value("message", "")};
    }};
    std::ranges::stable_sort(diagnostics,
                             [&key](json_view a, json_view b) { return key(a) < key(b); });
}

// Top-level `const`/`let` names in `module` omitted from its AST due to syntax errors
[[nodiscard]] auto dropped_declarations(const mod::module_t& module)
    -> ankerl::unordered_dense::set<std::string_view> {
    ankerl::unordered_dense::set<std::string_view> kept;
    for (const auto root : module.ast) {
        const auto decl{module.ast.get_as_opt<ast::decl_stmt>(root)};
        const auto name{decl ? module.ast.get_as_opt<ast::identifier_expr>(decl->name)
                             : stdx::none};
        if (name) { kept.emplace(name->name); }
    }

    ankerl::unordered_dense::set<std::string_view> dropped;
    const auto                                     tokens{module.tokens()};
    usize                                          depth{0};
    for (usize i{0}; i < tokens.size(); ++i) {
        using enum syntax::token_type_t;
        const auto& token{tokens[i]};
        if (token.type == LBRACE || token.type == LPAREN || token.type == LBRACKET) {
            ++depth;
        } else if (token.type == RBRACE || token.type == RPAREN || token.type == RBRACKET) {
            depth -= depth > 0 ? 1 : 0;
        } else if (depth == 0 && (token.type == CONSTANT || token.type == LET)) {
            // Past the end reads as no name
            const auto next{
                [&] { return ++i < tokens.size() ? tokens[i] : syntax::token_t{END, {}}; }};
            auto name{next()};
            if (name.type == MUT) { name = next(); }
            if (name.type == IDENT && !kept.contains(name.slice)) { dropped.emplace(name.slice); }
        }
    }
    return dropped;
}

// The import in `module` through which `origin` is reached, directly or through other modules
[[nodiscard]] auto import_leading_to(const mod::module_t& module, const mod::module_t& origin)
    -> stdx::option<source_span> {
    const auto imports_of{[](const mod::module_t& m) {
        std::vector<std::pair<source_span, gsl::not_null<const mod::module_t*>>> out;
        for (const auto id : m.ast.nodes_of<ast::import_stmt>()) {
            const auto named{m.ast.get_as<ast::import_stmt>(id).get_name(m.ast)};
            if (!named) { continue; }
            const auto type{m.get_sema_type_opt(named->first)};
            if (!type) { continue; }
            if (const auto imported{type->get_data().as_opt<sema::types::module_t>()}) {
                out.emplace_back(source_span{m.ast.location_of(id), m.ast.end_location_of(id)},
                                 &imported->imported);
            }
        }
        return out;
    }};

    // Breadth first from each direct import, so the nearest path wins
    ankerl::unordered_dense::set<const mod::module_t*>                       seen{&module};
    std::vector<std::pair<source_span, gsl::not_null<const mod::module_t*>>> frontier{
        imports_of(module)};
    while (!frontier.empty()) {
        std::vector<std::pair<source_span, gsl::not_null<const mod::module_t*>>> next;
        for (const auto& [at, reached] : frontier) {
            if (reached.get() == &origin) { return at; }
            if (!seen.insert(reached.get()).second) { continue; }
            for (const auto& [_, further] : imports_of(*reached)) {
                next.emplace_back(at, further);
            }
        }
        frontier = std::move(next);
    }
    return stdx::none;
}

// Whether `d` is about a use of a name the parser dropped, which the user didn't get wrong
[[nodiscard]] auto names_dropped(const sema::diagnostic&                               d,
                                 const source_file&                                    source,
                                 const ankerl::unordered_dense::set<std::string_view>& dropped)
    -> bool {
    const auto loc{d.location()};
    if (!loc || dropped.empty()) { return false; }

    // The name itself, or the callee of a call reported at its argument list
    const std::string_view text{source};
    auto                   start{offset_of(source, *loc)};
    if (start < text.size() && text[start] == '(') {
        while (start > 0 && string_utils::is_word(text[start - 1])) { --start; }
    }
    auto end{start};
    while (end < text.size() && string_utils::is_word(text[end])) { ++end; }
    return end > start && dropped.contains(stdx::string::substr(text, start, end - start));
}

} // namespace

auto to_lsp_diagnostics(const mod::module_t& module, const source_text_lookup& lookup) -> json {
    return to_lsp_diagnostics(module, lookup, layer_reports{});
}

auto to_lsp_diagnostics(const mod::module_t&      module,
                        const source_text_lookup& lookup,
                        const layer_reports&      more) -> json {
    PROFILE_FUNCTION();
    std::vector<json>          out;
    const diagnostic_converter converter{module, lookup};

    // module.parse_diagnostics is a permanent record of syntax errors found at parse time
    for (const auto& d : module.parse_diagnostics) {
        out.emplace_back(converter.convert(d.to_formattable()));
    }
    const auto dropped{module.parse_diagnostics.empty()
                           ? ankerl::unordered_dense::set<std::string_view>{}
                           : dropped_declarations(module)};
    const auto tagged{[](json entry, sema::error code) {
        if (code == sema::error::UNUSED_DECLARATION) {
            entry.set("tags", json::array({diagnostic_tag::UNNECESSARY}));
        }
        if (code == sema::error::DEPRECATED_USE) {
            entry.set("tags", json::array({diagnostic_tag::DEPRECATED_USE}));
        }
        return entry;
    }};
    const auto show_error{[&](const sema::diagnostic& d) {
        const auto origin{d.origin()};
        if (!origin || origin.get() == &module) {
            if (names_dropped(d, module.source, dropped)) { return; }
            out.emplace_back(tagged(converter.convert(d.to_formattable()), d.get_error()));
            return;
        }
        // An error inside another module's code is that file's to show, if it shows it
        if (origin->reports(d)) { return; }
        auto       entry = converter.convert(d.to_formattable(), *origin);
        const auto loc{d.location().value_or(source_location{0, 0})};
        const auto message{fmt::format("{}:{}:{}: {}",
                                       path_utils::display(origin->path),
                                       loc.line + 1,
                                       loc.column + 1,
                                       entry.value("message", ""))};

        // Shown where this file's code made the instance it's in,  with the actual place related
        stdx::option<source_span> called;
        for (const auto& note : d.get_notes()) {
            if (note.at && note.at->path == module.path) { called = note.at->span; }
        }
        const auto via{called ? stdx::option<source_span>{} : import_leading_to(module, *origin)};
        entry.set("range",
                  called ? range_of(*called, module.source)
                  : via  ? range_of(*via, module.source)
                         : range_of(source_location{0, 0}, module.source));
        auto related = json::array();
        if (const auto& span{d.get_span()}) {
            related.push_back(
                converter.related_entry(origin->path, *span, entry.value("message", "")));
        }
        for (const auto item : json_view{entry}.member("relatedInformation")) {
            related.push_back(json{item});
        }
        entry.set("relatedInformation", std::move(related));
        entry.set("message", message);
        out.emplace_back(std::move(entry));
    }};
    const auto show_warning{[&](const sema::diagnostic& warning) {
        out.emplace_back(tagged(converter.convert(warning.to_formattable()), warning.get_error()));
    }};

    if (const auto sema_diags{module.diagnostics.as_opt<sema::diagnostics>()}) {
        for (const auto& d : *sema_diags) { show_error(d); }
    }
    for (const auto& d : more.errors) {
        if (!module.reports(d)) { show_error(d); }
    }
    for (const auto& warning : module.warnings) { show_warning(warning); }
    for (const auto& warning : more.warnings) { show_warning(warning); }

    sort_by_position(out);
    return json::array(std::move(out));
}

auto range_of(stdx::option<source_location> loc, const source_file& source) -> json {
    return range_of(source_span::point(loc.value_or(source_location{0, 0})), source);
}

auto range_of(source_span span, const source_file& source) -> json {
    return {
        {"start", client_position(source, span.start)},
        {"end", client_position(source, span.end)},
    };
}

} // namespace ghoti::lsp
