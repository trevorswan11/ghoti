#include "driver/cmd/lsp/document_symbols.hh"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/handle.hh"
#include "ast/id.hh"
#include "ast/primitive.hh"
#include "ast/statement.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "driver/cmd/lsp/text_edit.hh"
#include "module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// LSP's `SymbolTag.Deprecated`
constexpr i32 DEPRECATED_TAG{1};

// Builds the outline of one module
class outliner {
  public:
    explicit outliner(const mod::module_t& module) : m_{module}, tree_{module.ast} {}

    // What a statement adds to the outline: one entry, several for an `@cfg` block, or none
    auto statement(ast::node_id id, std::vector<outline_node>& into) -> void {
        if (const auto decl{tree_.get_as_opt<ast::decl_stmt>(id)}) {
            if (auto node{declaration(id, *decl)}) { into.emplace_back(std::move(*node)); }
        } else if (const auto block{tree_.get_as_opt<ast::impl_stmt>(id)}) {
            into.emplace_back(impl(id, *block));
        } else if (const auto test{tree_.get_as_opt<ast::test_stmt>(id)}) {
            into.emplace_back(test_block(id, *test));
        } else if (const auto import_node{tree_.get_as_opt<ast::import_stmt>(id)}) {
            if (auto node{import_entry(id, *import_node)}) { into.emplace_back(std::move(*node)); }
        } else if (const auto cfg{tree_.get_as_opt<ast::cfg_stmt>(id)}) {
            for (const auto& arm : cfg->arms) {
                for (const auto item : arm.items) { statement(ast::node_id{item}, into); }
            }
        }
    }

  private:
    [[nodiscard]] auto span_of(ast::node_id id) const -> source_span {
        return {tree_.location_of(id), tree_.end_location_of(id)};
    }

    [[nodiscard]] auto written(auto id) const -> std::string {
        return collapse_whitespace(m_.source_of(id));
    }

    [[nodiscard]] auto name_of(ast::identifier_handle name) const -> std::string {
        return std::string{tree_.get_as<ast::identifier_expr>(name).name};
    }

    // A function's header as written: `fn(a: i32, b: i32): i32`
    [[nodiscard]] auto header_of(ast::node_id value, const ast::function_expr& fn) const
        -> std::string {
        return collapse_whitespace(m_.source_between(
            tree_.location_of(value), tree_.end_location_of(fn.explicit_return_type)));
    }

    // `struct`, `union(enum)` or `interface : A + B`, as written before the brace
    [[nodiscard]] auto head_of(ast::node_id value) const -> std::string {
        const auto source{m_.source_of(value)};
        auto       head{collapse_whitespace(source.substr(0, source.find('{')))};
        head.erase(head.find_last_not_of(' ') + 1);
        return head;
    }

    auto declaration(ast::node_id id, const ast::decl_stmt& decl) -> stdx::option<outline_node> {
        if (decl.is_synthesized || !tree_.get_as_opt<ast::identifier_expr>(decl.name)) {
            return stdx::none;
        }
        outline_node node{
            .name       = name_of(decl.name),
            .kind       = symbol_kind_of(m_, decl),
            .detail     = decl.explicit_type ? written(*decl.explicit_type) : std::string{},
            .whole      = span_of(id),
            .named      = span_of(ast::node_id{decl.name}),
            .deprecated = decl.attributes &&
                          decl.attributes->find(ast::attribute_kind::DEPRECATED).has_value(),
            .children   = {},
        };
        if (decl.value) { describe(*decl.value, node); }
        return node;
    }

    // A value's kind, detail and children: a function's header, a type's body
    auto describe(ast::node_id value, outline_node& node) -> void {
        if (const auto fn{tree_.get_as_opt<ast::function_expr>(value)}) {
            node.detail = header_of(value, *fn);
            // A type constructor outlines the type it returns
            if (node.kind == symbol_kind::CLASS) {
                if (const auto returned{returned_type(value)}) {
                    aggregate(*returned, node);
                    node.detail = header_of(value, *fn);
                }
            }
            return;
        }
        aggregate(value, node);
    }

    // The struct, union, enum or interface a constructor's body builds
    [[nodiscard]] auto returned_type(ast::node_id fn) const -> stdx::option<ast::node_id> {
        const auto span{span_of(fn)};
        for (const auto id : tree_.all_nodes()) {
            const bool type{id.is<ast::struct_expr>() || id.is<ast::union_expr>() ||
                            id.is<ast::enum_expr>() || id.is<ast::interface_expr>()};
            const auto at{tree_.location_of(id)};
            if (type && span.start < at && at < span.end) { return id; }
        }
        return stdx::none;
    }

    auto aggregate(ast::node_id value, outline_node& node) -> void {
        if (const auto st{tree_.get_as_opt<ast::struct_expr>(value)}) {
            node.detail = head_of(value);
            for (const auto& field : st->fields) { node.children.emplace_back(field_entry(field)); }
            for (const auto& group : st->cfg_groups) {
                for (const auto& arm : group.arms) {
                    for (const auto& field : arm.items) {
                        node.children.emplace_back(field_entry(field));
                    }
                }
            }
            members(st->members, st->member_cfg_groups, node);
        } else if (const auto un{tree_.get_as_opt<ast::union_expr>(value)}) {
            node.detail = head_of(value);
            for (const auto& field : un->fields) {
                node.children.emplace_back<outline_node>({
                    .name     = name_of(field.name),
                    .kind     = symbol_kind::FIELD,
                    .detail   = written(field.explicit_type),
                    .whole    = {tree_.location_of(field.name),
                                 tree_.end_location_of(field.explicit_type)},
                    .named    = span_of(ast::node_id{field.name}),
                    .children = {},
                });
            }
            members(un->members, un->member_cfg_groups, node);
        } else if (const auto en{tree_.get_as_opt<ast::enum_expr>(value)}) {
            node.detail = head_of(value);
            for (const auto& variant : en->enumerations) {
                const auto end{variant.value ? tree_.end_location_of(ast::node_id{*variant.value})
                                             : tree_.end_location_of(variant.name)};
                node.children.emplace_back<outline_node>({
                    .name   = name_of(variant.name),
                    .kind   = symbol_kind::ENUM_MEMBER,
                    .detail = variant.value ? written(ast::node_id{*variant.value}) : std::string{},
                    .whole  = {tree_.location_of(variant.name), end},
                    .named  = span_of(ast::node_id{variant.name}),
                    .children = {},
                });
            }
            members(en->members, en->member_cfg_groups, node);
        } else if (const auto iface{tree_.get_as_opt<ast::interface_expr>(value)}) {
            node.detail = head_of(value);
            requirements(*iface, node);
        }
    }

    [[nodiscard]] auto field_entry(const ast::struct_expr::field& field) const -> outline_node {
        const auto end{field.default_value
                           ? tree_.end_location_of(ast::node_id{*field.default_value})
                           : tree_.end_location_of(field.explicit_type)};
        return {
            .name     = name_of(field.name),
            .kind     = symbol_kind::FIELD,
            .detail   = written(field.explicit_type),
            .whole    = {tree_.location_of(field.name), end},
            .named    = span_of(ast::node_id{field.name}),
            .children = {},
        };
    }

    template <typename Groups>
    auto members(const ast::member_list& list, const Groups& groups, outline_node& node) -> void {
        for (const auto member : list) { statement(ast::node_id{member}, node.children); }
        for (const auto& group : groups) {
            for (const auto& arm : group.arms) {
                for (const auto member : arm.items) {
                    statement(ast::node_id{member}, node.children);
                }
            }
        }
    }

    auto requirements(const ast::interface_expr& iface, outline_node& node) -> void {
        for (const auto& method : iface.methods) {
            const auto fn{tree_.get_as_opt<ast::function_expr>(method.signature)};
            if (!fn) { continue; }
            node.children.emplace_back<outline_node>({
                .name   = name_of(method.name),
                .kind   = symbol_kind::METHOD,
                .detail = header_of(method.signature, *fn),
                .whole  = {tree_.location_of(method.name), tree_.end_location_of(method.signature)},
                .named  = span_of(ast::node_id{method.name}),
                .children = {},
            });
        }
        for (const auto& assoc : iface.assoc_types) {
            node.children.emplace_back<outline_node>({
                .name   = name_of(assoc.name),
                .kind   = symbol_kind::TYPE_PARAMETER,
                .detail = written(assoc.annotation),
                .whole  = {tree_.location_of(assoc.name), tree_.end_location_of(assoc.annotation)},
                .named  = span_of(ast::node_id{assoc.name}),
                .children = {},
            });
        }
        for (const auto& assoc : iface.assoc_consts) {
            node.children.emplace_back<outline_node>({
                .name     = name_of(assoc.name),
                .kind     = symbol_kind::CONSTANT,
                .detail   = written(assoc.explicit_type),
                .whole    = {tree_.location_of(assoc.name),
                             tree_.end_location_of(assoc.explicit_type)},
                .named    = span_of(ast::node_id{assoc.name}),
                .children = {},
            });
        }
    }

    // `impl Shape for Box`, holding its members
    auto impl(ast::node_id id, const ast::impl_stmt& block) -> outline_node {
        const auto name{block.interface_type ? fmt::format("impl {}{} for {}",
                                                           block.negative ? "!" : "",
                                                           written(*block.interface_type),
                                                           written(block.target_type))
                                             : fmt::format("impl {}", written(block.target_type))};
        outline_node node{
            .name     = name,
            .kind     = symbol_kind::NAMESPACE,
            .detail   = {},
            .whole    = span_of(id),
            .named    = {tree_.location_of(block.target_type),
                         tree_.end_location_of(block.target_type)},
            .children = {},
        };
        for (const auto member : block.members) { statement(ast::node_id{member}, node.children); }
        return node;
    }

    // A test named by its string, or by the declaration it's under
    auto test_block(ast::node_id id, const ast::test_stmt& test) -> outline_node {
        const auto description{
            test.description ? tree_.get_as_opt<ast::string_expr>(ast::node_id{*test.description})
                             : stdx::none};
        auto name{description ? std::string{description->value} : std::string{"test"}};
        if (test.subject) {
            name = fmt::format("{} {}", written(ast::node_id{*test.subject}), name);
        }
        const auto named{test.description ? span_of(ast::node_id{*test.description})
                         : test.subject   ? span_of(ast::node_id{*test.subject})
                                          : span_of(id)};
        return {
            .name     = std::move(name),
            .kind     = symbol_kind::FUNCTION,
            .detail   = "test",
            .whole    = span_of(id),
            .named    = named,
            .children = {},
        };
    }

    auto import_entry(ast::node_id id, const ast::import_stmt& import_node)
        -> stdx::option<outline_node> {
        const auto named{import_node.get_name(tree_)};
        if (!named) { return stdx::none; }
        return outline_node{
            .name     = std::string{named->second},
            .kind     = symbol_kind::MODULE,
            .detail   = written(ast::node_id{import_node.payload}),
            .whole    = span_of(id),
            .named    = span_of(ast::node_id{named->first}),
            .children = {},
        };
    }

    const mod::module_t& m_;
    const ast::AST&      tree_;
};

auto to_json(const outline_node& node, const mod::module_t& module) -> json {
    json out = {
        {"name", node.name},
        {"kind", std::to_underlying(node.kind)},
        {"range", range_of(node.whole, module.source)},
        {"selectionRange", range_of(node.named, module.source)},
    };
    if (!node.detail.empty()) { out.set("detail", node.detail); }
    if (node.deprecated) { out.set("tags", json::array({DEPRECATED_TAG})); }
    if (!node.children.empty()) {
        auto children = json::array();
        for (const auto& child : node.children) { children.push_back(to_json(child, module)); }
        out.set("children", std::move(children));
    }
    return out;
}

// `node` and everything under it as `SymbolInformation`, each naming the entry holding it
auto flatten(const outline_node&  node,
             const mod::module_t& module,
             std::string_view     uri,
             std::string_view     container,
             json&                out) -> void {
    json entry = {
        {"name", node.name},
        {"kind", std::to_underlying(node.kind)},
        {"location", {{"uri", uri}, {"range", range_of(node.whole, module.source)}}},
    };
    if (!container.empty()) { entry.set("containerName", container); }
    if (node.deprecated) { entry.set("tags", json::array({DEPRECATED_TAG})); }
    out.push_back(std::move(entry));
    for (const auto& child : node.children) { flatten(child, module, uri, node.name, out); }
}

} // namespace

auto symbol_kind_of(const mod::module_t& module, const ast::decl_stmt& decl) -> symbol_kind {
    const auto& tree{module.ast};
    if (decl.value) {
        const auto value{*decl.value};
        if (const auto fn{tree.get_as_opt<ast::function_expr>(value)}) {
            // `fn(comptime T: type): type` builds a type
            if (module.source_of(fn->explicit_return_type) == "type") { return symbol_kind::CLASS; }
            return fn->self ? symbol_kind::METHOD : symbol_kind::FUNCTION;
        }
        if (tree.get_as_opt<ast::interface_expr>(value)) { return symbol_kind::INTERFACE; }
        if (tree.get_as_opt<ast::enum_expr>(value)) { return symbol_kind::ENUM; }
        if (const auto un{tree.get_as_opt<ast::union_expr>(value)}) {
            return un->tag == ast::union_expr::tag_kind::INFERRED ? symbol_kind::ENUM
                                                                  : symbol_kind::STRUCT;
        }
        if (tree.get_as_opt<ast::struct_expr>(value)) { return symbol_kind::STRUCT; }
    }
    return decl.has_modifier(ast::decl_modifiers::MUT) ? symbol_kind::VARIABLE
                                                       : symbol_kind::CONSTANT;
}

auto outline_of(const mod::module_t& module) -> std::vector<outline_node> {
    PROFILE_FUNCTION();
    outliner                  build{module};
    std::vector<outline_node> out;
    for (const auto root : module.ast) { build.statement(root, out); }
    return out;
}

auto flat_document_symbols(const mod::module_t& module, std::string_view uri) -> json {
    PROFILE_FUNCTION();
    auto out = json::array();
    for (const auto& node : outline_of(module)) { flatten(node, module, uri, {}, out); }
    return out;
}

auto document_symbols(const mod::module_t& module) -> json {
    PROFILE_FUNCTION();
    auto out = json::array();
    for (const auto& node : outline_of(module)) { out.push_back(to_json(node, module)); }
    return out;
}

} // namespace ghoti::lsp
