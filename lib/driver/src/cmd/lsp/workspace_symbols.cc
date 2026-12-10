#include "driver/cmd/lsp/workspace_symbols.hh"

#include <string>
#include <vector>

#include <stdx/profiler.hh>

#include "compiler/module/module.hh"
#include "driver/cmd/lsp/document_symbols.hh"

namespace ghoti::lsp {

namespace {

auto flatten(const std::vector<outline_node>&     nodes,
             const std::string&                   container,
             std::vector<workspace_symbol_entry>& out) -> void {
    for (const auto& node : nodes) {
        // An import or a test isn't something to jump to by name
        const bool test{node.kind == symbol_kind::FUNCTION && node.detail == "test"};
        if (node.kind == symbol_kind::MODULE || test) { continue; }
        out.emplace_back<workspace_symbol_entry>(
            {.name = node.name, .kind = node.kind, .range = node.named, .container = container});
        flatten(node.children, node.name, out);
    }
}

} // namespace

auto module_workspace_symbols(const mod::module_t& module) -> std::vector<workspace_symbol_entry> {
    PROFILE_FUNCTION();
    std::vector<workspace_symbol_entry> out;
    flatten(outline_of(module), {}, out);
    return out;
}

} // namespace ghoti::lsp
