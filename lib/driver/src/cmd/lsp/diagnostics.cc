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
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>
#include <stdx/variant.hh>

#include "compiler/ast/expression.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/sema/error.hh"
#include "compiler/syntax/lexer.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"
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
        : module_{module}, text_{module.source}, lookup_{lookup} {}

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
            {"range", d.span ? range_of(*d.span, text_) : range_of(stdx::none, text_)},
            {"message", std::move(message)},
            {"source", "ghoti"},
            {"code", std::string{d.error_name}},
        };
        if (const auto severity{severity_of(d.level)}) { entry.set("severity", *severity); }
        if (!related.empty()) { entry.set("relatedInformation", std::move(related)); }
        return entry;
    }

  private:
    [[nodiscard]] auto related_entry(const std::filesystem::path& path,
                                     source_span                  span,
                                     std::string_view             message) const -> json {
        const auto text{path == module_.path ? stdx::option<std::string_view>{text_}
                        : lookup_            ? lookup_(path)
                                             : stdx::option<std::string_view>{}};
        return {
            {"location",
             {{"uri", path_utils::path_to_uri(path)},
              {"range", range_of(span, text.value_or(std::string_view{}))}}},
            {"message", std::string{message}},
        };
    }

  private:
    const mod::module_t&      module_;
    std::string_view          text_;
    const source_text_lookup& lookup_;
};

// Sorted like the terminal output, so the order analysis ran in never shows
auto sort_by_position(std::vector<json>& diagnostics) -> void {
    const auto key{[](json_view d) {
        const auto start{d.at("range").at("start")};
        return std::tuple{start.at("line").get<i64>(),
                          start.at("character").get<i64>(),
                          d.at("code").get<std::string>(),
                          d.at("message").get<std::string>()};
    }};
    std::ranges::stable_sort(diagnostics,
                             [&key](json_view a, json_view b) { return key(a) < key(b); });
}

// The names of top-level `const` and `let` declarations written in `module` that its tree lacks,
// since the parser drops a whole top-level statement holding a syntax error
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
    syntax::lexer                                  lexer{std::string_view{module.source}};
    usize                                          depth{0};
    for (auto token{lexer.advance()}; token.type != syntax::token_type_t::END;
         token = lexer.advance()) {
        using enum syntax::token_type_t;
        if (token.type == LBRACE || token.type == LPAREN || token.type == LBRACKET) {
            ++depth;
        } else if (token.type == RBRACE || token.type == RPAREN || token.type == RBRACKET) {
            depth -= depth > 0 ? 1 : 0;
        } else if (depth == 0 && (token.type == CONSTANT || token.type == LET)) {
            auto name{lexer.advance()};
            if (name.type == MUT) { name = lexer.advance(); }
            if (name.type == IDENT && !kept.contains(name.slice)) { dropped.emplace(name.slice); }
        }
    }
    return dropped;
}

// Whether `d` is about a use of a name the parser dropped, which the user didn't get wrong
[[nodiscard]] auto names_dropped(const sema::diagnostic&                               d,
                                 std::string_view                                      text,
                                 const ankerl::unordered_dense::set<std::string_view>& dropped)
    -> bool {
    const auto loc{d.location()};
    if (!loc || dropped.empty()) { return false; }

    // The name itself, or the callee of a call reported at its argument list
    auto start{offset_of(text, *loc)};
    if (start < text.size() && text[start] == '(') {
        while (start > 0 && string_utils::is_word(text[start - 1])) { --start; }
    }
    auto end{start};
    while (end < text.size() && string_utils::is_word(text[end])) { ++end; }
    return end > start && dropped.contains(text.substr(start, end - start));
}

} // namespace

auto to_lsp_diagnostics(const mod::module_t& module, const source_text_lookup& lookup) -> json {
    PROFILE_FUNCTION();
    std::vector<json>          out;
    const diagnostic_converter converter{module, lookup};

    // module.parse_diagnostics is a permanent record of syntax errors found at parse time
    for (const auto& d : module.parse_diagnostics) {
        out.push_back(converter.convert(d.to_formattable()));
    }
    const auto dropped{module.parse_diagnostics.empty()
                           ? ankerl::unordered_dense::set<std::string_view>{}
                           : dropped_declarations(module)};
    if (const auto sema_diags{module.diagnostics.as_opt<sema::diagnostics>()}) {
        for (const auto& d : *sema_diags) {
            const auto origin{d.origin()};
            if (!origin || origin.get() == &module) {
                if (names_dropped(d, std::string_view{module.source}, dropped)) { continue; }
                out.push_back(converter.convert(d.to_formattable()));
                continue;
            }
            // An error inside another module's code is that file's to show, if it shows it
            if (origin->reports(d)) { continue; }
            auto       entry = converter.convert(d.to_formattable(), *origin);
            const auto loc{d.location().value_or(source_location{0, 0})};
            const auto message{fmt::format("{}:{}:{}: {}",
                                           path_utils::display(origin->path),
                                           loc.line + 1,
                                           loc.column + 1,
                                           entry.at("message").get<std::string>())};
            entry.set("range", range_of(source_location{0, 0}, std::string_view{module.source}));
            entry.set("message", message);
            out.push_back(std::move(entry));
        }
    }
    for (const auto& warning : module.warnings) {
        auto entry = converter.convert(warning.to_formattable());
        // LSP DiagnosticTag 2 = Deprecated, which clients render as a strikethrough
        if (warning.get_error() == sema::error::DEPRECATED_USE) {
            entry.set("tags", json::array({2}));
        }
        out.push_back(std::move(entry));
    }

    sort_by_position(out);
    return json::array(std::move(out));
}

auto range_of(stdx::option<source_location> loc, std::string_view text) -> json {
    return range_of(source_span::point(loc.value_or(source_location{0, 0})), text);
}

auto range_of(source_span span, std::string_view text) -> json {
    return {
        {"start", client_position(text, span.start)},
        {"end", client_position(text, span.end)},
    };
}

} // namespace ghoti::lsp
