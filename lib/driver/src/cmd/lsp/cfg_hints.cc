#include "driver/cmd/lsp/cfg_hints.hh"

#include <utility>
#include <vector>

#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/ast.hh"
#include "ast/attributes.hh"
#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/statement.hh"
#include "driver/cmd/lsp/diagnostics.hh"
#include "driver/cmd/lsp/json.hh"
#include "module/module.hh"
#include "module/sema/error.hh"
#include "sema/cfg_evaluator.hh"
#include "sema/context.hh"
#include "support/diagnostic.hh"

namespace ghoti::lsp {

namespace {

// LSP's `DiagnosticSeverity.Hint`, which a client shows without listing it as a problem
constexpr i32 SEVERITY_HINT{4};

// Gathers the hints of one module, an arm at a time
class hint_writer {
  public:
    hint_writer(const mod::module_t& module, const sema::context& ctx)
        : module_{module}, cx_{sema::cfg_context::from(ctx)}, evaluator_{module, cx_, scratch_} {
        std::vector<ast::node_id> roots;
        for (const auto root : module.ast.get_roots()) { roots.emplace_back(root); }
        evaluator_.gather_cfg_values(roots);
        evaluator_.select_arms_only();
    }

    [[nodiscard]] auto take() -> json { return std::move(out_); }

    // Hints every arm of `arms` but the one chosen, whose items each start where `start_of` says
    template <typename Arm, typename StartOf>
    auto add_chain(const std::vector<Arm>& arms, const StartOf& start_of) -> void {
        const auto chosen{evaluator_.select_arm_of(arms)};
        // A chain with no arm chosen may be one whose predicates are wrong, which errors say
        if (!chosen && !evaluator_.is_ok()) { return; }
        for (const auto& arm : arms) {
            if ((chosen && &arm == &*chosen) || arm.items.empty() || !arm.close) { continue; }
            add(source_span{start_of(arm.items.front()), *arm.close});
        }
    }

    // Hints the statement `id` when its `@[testing]` or `@[cfg(...)]` leaves it out
    auto add_gated(ast::node_id id) -> void {
        if (!leaves_out(id)) { return; }
        add(source_span{module_.ast.location_of(id), module_.ast.end_location_of(id)});
    }
    [[nodiscard]] auto leaves_out(ast::node_id id) -> bool {
        const auto& tree{module_.ast};
        if (!cx_.testing && ast::is_test_only(tree, id)) { return true; }
        const auto predicate{
            ast::attribute_arg(ast::gating_attributes(tree, id), ast::attribute_kind::CFG)};
        const auto kept{predicate ? evaluator_.eval_predicate(*predicate) : stdx::none};
        return kept && !*kept;
    }

  private:
    auto add(source_span left_out) -> void {
        out_.push_back({
            {"range", range_of(left_out, module_.source)},
            {"message", "Left out of the configuration being built"},
            {"source", "ghoti"},
            {"code", "INACTIVE_CFG_ARM"},
            {"severity", SEVERITY_HINT},
            {"tags", json::array({std::to_underlying(diagnostic_tag::UNNECESSARY)})},
        });
    }

  private:
    const mod::module_t& module_;
    sema::cfg_context    cx_;
    sema::diagnostics    scratch_; // A predicate's own errors are reported by analysis
    sema::cfg_evaluator  evaluator_;
    json                 out_ = json::array();
};

} // namespace

auto is_left_out(const mod::module_t& module, ast::node_id id, const sema::context& ctx) -> bool {
    // Most are not gated at all, which takes no evaluator to tell
    if (!ast::gating_attributes(module.ast, id)) { return false; }
    return hint_writer{module, ctx}.leaves_out(id);
}

auto inactive_cfg_hints(const mod::module_t& module, const sema::context& ctx) -> json {
    PROFILE_FUNCTION();
    const auto& tree{module.ast};
    hint_writer hints{module, ctx};
    const auto  of_node{[&](const auto& item) { return tree.location_of(ast::node_id{item}); }};
    const auto of_name{[&](const auto& item) { return tree.location_of(ast::node_id{item.name}); }};

    for (const auto id : tree.nodes_of<ast::cfg_stmt>()) {
        hints.add_chain(tree.get_as<ast::cfg_stmt>(id).arms, of_node);
    }
    // A declaration, an import or an impl gates itself with `@[testing]` or `@[cfg(...)]`
    for (const auto id : tree.nodes_of<ast::decl_stmt>()) { hints.add_gated(id); }
    for (const auto id : tree.nodes_of<ast::import_stmt>()) { hints.add_gated(id); }
    for (const auto id : tree.nodes_of<ast::impl_stmt>()) { hints.add_gated(id); }
    // An aggregate gates its fields, variants and members in groups of its own
    const auto add_groups{[&](const auto& aggregate, const auto& items) {
        for (const auto& group : items) { hints.add_chain(group.arms, of_name); }
        for (const auto& group : aggregate.member_cfg_groups) {
            hints.add_chain(group.arms, of_node);
        }
    }};
    for (const auto id : tree.nodes_of<ast::struct_expr>()) {
        const auto& aggregate{tree.get_as<ast::struct_expr>(id)};
        add_groups(aggregate, aggregate.cfg_groups);
    }
    for (const auto id : tree.nodes_of<ast::union_expr>()) {
        const auto& aggregate{tree.get_as<ast::union_expr>(id)};
        add_groups(aggregate, aggregate.cfg_groups);
    }
    for (const auto id : tree.nodes_of<ast::enum_expr>()) {
        const auto& aggregate{tree.get_as<ast::enum_expr>(id)};
        add_groups(aggregate, aggregate.cfg_groups);
    }
    for (const auto id : tree.nodes_of<ast::impl_stmt>()) {
        for (const auto& group : tree.get_as<ast::impl_stmt>(id).member_cfg_groups) {
            hints.add_chain(group.arms, of_node);
        }
    }
    for (const auto id : tree.nodes_of<ast::interface_expr>()) {
        for (const auto& group : tree.get_as<ast::interface_expr>(id).cfg_groups) {
            hints.add_chain(group.arms, of_node);
        }
    }
    return hints.take();
}

} // namespace ghoti::lsp
