#include "driver/cmd/lsp/semantic_tokens.hh"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <string_view>
#include <utility>
#include <vector>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "compiler/ast/attributes.hh"
#include "compiler/ast/statement.hh"
#include "compiler/module/module.hh"
#include "compiler/module/sema/index.hh"
#include "compiler/types/type.hh"
#include "driver/cmd/lsp/document_symbols.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/position_index.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "support/diagnostic.hh"
#include "support/path_utils.hh"

namespace ghoti::lsp {

namespace {

// Indices into the legend's `tokenTypes`
enum class token_type : u32 {
    NAMESPACE,
    TYPE,
    STRUCT,
    ENUM,
    INTERFACE,
    TYPE_PARAMETER,
    PARAMETER,
    VARIABLE,
    PROPERTY,
    ENUM_MEMBER,
    FUNCTION,
    METHOD,
    LABEL,
};

constexpr std::array TOKEN_TYPES{
    "namespace",
    "type",
    "struct",
    "enum",
    "interface",
    "typeParameter",
    "parameter",
    "variable",
    "property",
    "enumMember",
    "function",
    "method",
    "label",
};

// Bits of the legend's `tokenModifiers`; `mutable` and `comptime` are ghoti's own
enum token_modifier : u32 {
    DECLARATION     = 1U << 0,
    READONLY        = 1U << 1,
    DEPRECATED      = 1U << 2,
    DEFAULT_LIBRARY = 1U << 3,
    MUTABLE         = 1U << 4,
    COMPTIME        = 1U << 5,
};

constexpr std::array TOKEN_MODIFIERS{
    "declaration",
    "readonly",
    "deprecated",
    "defaultLibrary",
    "mutable",
    "comptime",
};

struct classified {
    token_type type;
    u32        modifiers{0};
};

// Classifies the names of one module by what each stands for
class classifier {
  public:
    classifier(const mod::module_manager& manager, const mod::module_t& module) : module_{module} {
        for (const std::string_view name : {"std", "core"}) {
            if (const auto root{manager.find_loaded_library_module(name)}) {
                libraries_.push_back(root->path.parent_path());
            }
        }
    }

    [[nodiscard]] auto of(const sema::index::occurrence& name) const -> stdx::option<classified> {
        if (!name.symbol) { return member(name); }
        const auto& owner{*name.symbol->owner};
        const auto  declared{owner.index.symbols().find(name.symbol->name)};
        if (!declared) { return stdx::none; }

        auto found{declared_as(owner, *declared)};
        if (!found) { return stdx::none; }
        if (&owner == &module_ && module_.ast.location_of(declared->name) == name.span.start) {
            found->modifiers |= DECLARATION;
        }
        if (in_library(owner)) { found->modifiers |= DEFAULT_LIBRARY; }
        return found;
    }

  private:
    // A member reached through `.`, which has no symbol: a method if it's callable
    [[nodiscard]] auto member(const sema::index::occurrence& name) const
        -> stdx::option<classified> {
        const auto type{type_of(module_, name)};
        if (!type) { return stdx::none; }
        const auto kind{type->get_kind()};
        if (kind == types::type_kind::FUNCTION || kind == types::type_kind::CLOSURE) {
            return classified{.type = token_type::METHOD};
        }
        if (kind == types::type_kind::TYPE || kind == types::type_kind::MODULE) {
            return stdx::none;
        }
        return classified{.type = token_type::PROPERTY};
    }

    [[nodiscard]] auto in_library(const mod::module_t& owner) const -> bool {
        return std::ranges::any_of(libraries_, [&](const std::filesystem::path& root) {
            return path_utils::is_within(owner.path, root);
        });
    }

    // Whether the parameter named at `name` is written `comptime`
    [[nodiscard]] static auto written_comptime(const mod::module_t&       owner,
                                               const sema::index::symbol& declared) -> bool {
        const auto at{owner.ast.location_of(declared.name)};
        const auto line{owner.source.line_text(at.line).value_or("")};
        return line.substr(0, std::min(at.column, line.size())).ends_with("comptime ");
    }

    [[nodiscard]] static auto declared_as(const mod::module_t&       owner,
                                          const sema::index::symbol& declared)
        -> stdx::option<classified> {
        using enum sema::index::symbol_kind;
        switch (declared.kind) {
        case PARAMETER: {
            const bool type_param{declared.annotation &&
                                  owner.source_of(*declared.annotation) == "type"};
            const bool comptime{type_param || written_comptime(owner, declared)};
            return classified{.type =
                                  type_param ? token_type::TYPE_PARAMETER : token_type::PARAMETER,
                              .modifiers = comptime ? u32{COMPTIME} : u32{0}};
        }
        case FIELD:            return classified{.type = token_type::PROPERTY};
        case VARIANT:          return classified{.type = token_type::ENUM_MEMBER};
        case INTERFACE_MEMBER: return classified{.type = token_type::METHOD};
        case BINDING:
        case CAPTURE:          return classified{.type = token_type::VARIABLE};
        case LABEL:            return classified{.type = token_type::LABEL};
        case IMPORT:           return classified{.type = token_type::NAMESPACE};
        case CONSTANT:
        case VARIABLE:         break;
        }

        const auto decl{declared.decl ? owner.ast.get_as_opt<ast::decl_stmt>(*declared.decl)
                                      : stdx::none};
        if (!decl) { return classified{.type = token_type::VARIABLE}; }
        classified found{.type = token_type::VARIABLE};
        switch (symbol_kind_of(owner, *decl)) {
        case symbol_kind::METHOD:    found.type = token_type::METHOD; break;
        case symbol_kind::FUNCTION:  found.type = token_type::FUNCTION; break;
        case symbol_kind::CLASS:     found.type = token_type::TYPE; break;
        case symbol_kind::INTERFACE: found.type = token_type::INTERFACE; break;
        case symbol_kind::ENUM:      found.type = token_type::ENUM; break;
        case symbol_kind::STRUCT:    found.type = token_type::STRUCT; break;
        default:                     {
            // `const Bytes = []u8;` names a type
            const auto type{owner.get_sema_type_opt(declared.name)};
            if (type && type->get_kind() == types::type_kind::TYPE) {
                found.type = token_type::TYPE;
                break;
            }
            const bool mut{decl->has_modifier(ast::decl_modifiers::MUT)};
            found.modifiers |= mut ? u32{MUTABLE} : u32{READONLY};
            if (mut && decl->has_modifier(ast::decl_modifiers::COMPTIME)) {
                found.modifiers |= COMPTIME;
            }
        }
        }
        if (decl->attributes && decl->attributes->find(ast::attribute_kind::DEPRECATED)) {
            found.modifiers |= DEPRECATED;
        }
        return found;
    }

  private:
    const mod::module_t&               module_;
    std::vector<std::filesystem::path> libraries_;
};

} // namespace

auto semantic_tokens_legend() -> json {
    auto types = json::array();
    for (const auto* type : TOKEN_TYPES) { types.push_back(type); }
    auto modifiers = json::array();
    for (const auto* modifier : TOKEN_MODIFIERS) { modifiers.push_back(modifier); }
    return {{"tokenTypes", std::move(types)}, {"tokenModifiers", std::move(modifiers)}};
}

auto semantic_tokens(const mod::module_manager& manager,
                     const mod::module_t&       module,
                     stdx::option<source_span>  range) -> std::vector<u32> {
    PROFILE_FUNCTION();
    const classifier              classify{manager, module};
    std::vector<u32>              data;
    usize                         line{0};
    usize                         character{0};
    stdx::option<source_location> last_end;
    for (const auto& name : module.index.occurrences()) {
        const auto span{name.span};
        if (span.start.line != span.end.line || (last_end && span.start < *last_end)) { continue; }
        if (range && (span.end < range->start || range->end < span.start)) { continue; }
        const auto found{classify.of(name)};
        if (!found) { continue; }

        const auto start{client_position(module.source, span.start).value("character", usize{0})};
        const auto end{client_position(module.source, span.end).value("character", usize{0})};
        if (end <= start) { continue; }
        const auto delta_line{span.start.line - line};
        data.insert(data.end(),
                    {static_cast<u32>(delta_line),
                     static_cast<u32>(delta_line == 0 ? start - character : start),
                     static_cast<u32>(end - start),
                     static_cast<u32>(found->type),
                     found->modifiers});
        line      = span.start.line;
        character = start;
        last_end  = span.end;
    }
    return data;
}

auto token_data(const std::vector<u32>& data) -> json {
    auto out = json::array();
    for (const auto number : data) { out.push_back(number); }
    return out;
}

auto semantic_token_edits(const std::vector<u32>& before, const std::vector<u32>& after) -> json {
    auto edits = json::array();
    if (before == after) { return edits; }
    const auto shorter{std::min(before.size(), after.size())};
    usize      prefix{0};
    while (prefix < shorter && before[prefix] == after[prefix]) { ++prefix; }
    usize suffix{0};
    while (suffix < shorter - prefix &&
           before[before.size() - 1 - suffix] == after[after.size() - 1 - suffix]) {
        ++suffix;
    }
    const std::vector<u32> inserted(after.begin() + static_cast<idiff>(prefix),
                                    after.end() - static_cast<idiff>(suffix));
    edits.push_back({{"start", prefix},
                     {"deleteCount", before.size() - suffix - prefix},
                     {"data", token_data(inserted)}});
    return edits;
}

} // namespace ghoti::lsp
