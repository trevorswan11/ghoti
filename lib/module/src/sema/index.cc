#include "module/sema/index.hh"

#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <fmt/format.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/expression.hh"
#include "ast/id.hh"
#include "ast/kind.hh"
#include "ast/statement.hh"
#include "ast/type.hh"
#include "module/module.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema::index {

namespace {

// What names are written in: a `const`/`let`, an `impl` block, a `test`, or a block of code
struct holder {
    source_span                span;
    stdx::option<ast::node_id> decl{};       // the declaration statement, when it is one
    std::string_view           label{};      // what an `impl` or `test` goes by
    bool                       block{false}; // a function, loop or block, which names no path
    stdx::opt_size             parent{};
    stdx::option<u32>          symbol{};
    u64                        key{0};
};

// Counts how many times one name was seen under one holder's key
using sibling_counts = ankerl::unordered_dense::map<u64, u32>;

[[nodiscard]] auto child_key(u64 parent, std::string_view name, sibling_counts& seen) -> u64 {
    const auto unnumbered{stdx::hasher{parent}.combine(name).finalize()};
    const auto ordinal{seen[unnumbered]++};
    return stdx::hasher{unnumbered}.combine(ordinal).finalize();
}

[[nodiscard]] auto span_of(const ast::AST& tree, ast::node_id id) -> source_span {
    return {tree.location_of(id), tree.end_location_of(id)};
}

// Collects the names a tree declares and the declarations that hold names
class collector {
  public:
    explicit collector(const mod::module_t& m) : m_{m}, tree_{m.ast} {}

    auto run() -> void {
        for (const auto id : tree_.all_nodes()) { visit(id); }
    }

    [[nodiscard]] auto symbols() -> gsl::span<symbol> { return symbols_; }
    [[nodiscard]] auto holders() -> gsl::span<holder> { return holders_; }

  private:
    template <typename Handle>
    auto declare(Handle                              name,
                 symbol_kind                         kind,
                 stdx::option<ast::node_id>          decl       = stdx::none,
                 stdx::option<ast::explicit_type_id> annotation = stdx::none) -> void {
        // A discarded name declares nothing
        if (!stdx::nullable<Handle>::is_valid(name) || !name.template is<ast::identifier_expr>()) {
            return;
        }
        symbols_.emplace_back<symbol>(
            {.name = ast::node_id{name}, .kind = kind, .decl = decl, .annotation = annotation});
    }

    auto declare(const ast::capture_t& capture) -> void {
        declare(capture.payload, symbol_kind::BINDING);
    }

    template <typename Fields, typename Groups>
    auto declare_fields(const Fields& fields, const Groups& groups, symbol_kind kind) -> void {
        const auto field{[&](const auto& f) {
            if constexpr (requires { f.explicit_type; }) {
                declare(f.name, kind, stdx::none, f.explicit_type);
            } else {
                declare(f.name, kind);
            }
        }};
        std::ranges::for_each(fields, field);
        for (const auto& group : groups) {
            for (const auto& arm : group.arms) { std::ranges::for_each(arm.items, field); }
        }
    }

    auto visit(ast::node_id id) -> void {
        using ast::node_kind;
        switch (id.get_kind()) {
        case node_kind::DECL_STATEMENT: {
            const auto& decl{tree_.get_as<ast::decl_stmt>(id)};
            // The parser's own declarations repeat text a written one already covers
            if (decl.is_synthesized) { return; }
            const bool is_const{decl.has_modifier(ast::decl_modifiers::COMPTIME) &&
                                !decl.has_modifier(ast::decl_modifiers::MUT)};
            declare(decl.name,
                    is_const ? symbol_kind::CONSTANT : symbol_kind::VARIABLE,
                    id,
                    decl.explicit_type);
            holders_.emplace_back<holder>({.span = span_of(tree_, id), .decl = id});
            return;
        }
        case node_kind::IMPL_STATEMENT: {
            const auto& impl{tree_.get_as<ast::impl_stmt>(id)};
            for (const auto& param : impl.impl_params) {
                declare(param.name, symbol_kind::PARAMETER, stdx::none, param.explicit_type);
            }
            holders_.emplace_back<holder>(
                {.span = span_of(tree_, id), .label = m_.source_of(impl.target_type)});
            return;
        }
        case node_kind::TEST_STATEMENT: {
            const auto& test{tree_.get_as<ast::test_stmt>(id)};
            const auto  label{test.description ? m_.source_of(ast::node_id{*test.description})
                              : test.subject   ? m_.source_of(ast::node_id{*test.subject})
                                               : std::string_view{}};
            holders_.emplace_back<holder>({.span = span_of(tree_, id), .label = label});
            return;
        }
        case node_kind::IMPORT_STATEMENT: {
            const auto named{tree_.get_as<ast::import_stmt>(id).get_name(tree_)};
            if (named) { declare(named->first, symbol_kind::IMPORT); }
            return;
        }
        case node_kind::BLOCK_STATEMENT:
            holders_.emplace_back<holder>({.span = span_of(tree_, id), .block = true});
            return;
        case node_kind::FUNCTION_EXPRESSION: {
            holders_.emplace_back<holder>({.span = span_of(tree_, id), .block = true});
            const auto& fn{tree_.get_as<ast::function_expr>(id)};
            if (fn.self) { declare(fn.self->name, symbol_kind::PARAMETER); }
            for (const auto& param : fn.parameters) {
                declare(param.name, symbol_kind::PARAMETER, stdx::none, param.explicit_type);
            }
            for (const auto& capture : fn.captures) {
                if (capture.init) { declare(capture.name, symbol_kind::CAPTURE); }
            }
            return;
        }
        case node_kind::STRUCT_EXPRESSION: {
            const auto& st{tree_.get_as<ast::struct_expr>(id)};
            declare_fields(st.fields, st.cfg_groups, symbol_kind::FIELD);
            return;
        }
        case node_kind::UNION_EXPRESSION: {
            const auto& un{tree_.get_as<ast::union_expr>(id)};
            declare_fields(un.fields, un.cfg_groups, symbol_kind::FIELD);
            return;
        }
        case node_kind::ENUM_EXPRESSION: {
            const auto& en{tree_.get_as<ast::enum_expr>(id)};
            declare_fields(en.enumerations, en.cfg_groups, symbol_kind::VARIANT);
            return;
        }
        case node_kind::INTERFACE_EXPRESSION: {
            const auto& iface{tree_.get_as<ast::interface_expr>(id)};
            for (const auto& type : iface.assoc_types) {
                declare(type.name, symbol_kind::INTERFACE_MEMBER, stdx::none, type.annotation);
            }
            for (const auto& constant : iface.assoc_consts) {
                declare(constant.name,
                        symbol_kind::INTERFACE_MEMBER,
                        stdx::none,
                        constant.explicit_type);
            }
            for (const auto& method : iface.methods) {
                declare(method.name, symbol_kind::INTERFACE_MEMBER);
            }
            return;
        }
        case node_kind::FOR_LOOP_EXPRESSION:
            holders_.emplace_back<holder>({.span = span_of(tree_, id), .block = true});
            std::ranges::for_each(tree_.get_as<ast::for_loop_expr>(id).captures,
                                  [&](const auto& c) { declare(c); });
            return;
        case node_kind::IF_EXPRESSION: {
            holders_.emplace_back<holder>({.span = span_of(tree_, id), .block = true});
            const auto& branch{tree_.get_as<ast::if_expr>(id)};
            if (branch.payload_capture) { declare(*branch.payload_capture); }
            if (branch.else_capture) { declare(*branch.else_capture); }
            return;
        }
        case node_kind::MATCH_EXPRESSION:
            holders_.emplace_back<holder>({.span = span_of(tree_, id), .block = true});
            return;
        case node_kind::CAPTURE_PATTERN_EXPRESSION:
            declare(tree_.get_as<ast::capture_pattern_expr>(id).capture);
            return;
        case node_kind::BOUND_PATTERN_EXPRESSION:
            declare(tree_.get_as<ast::bound_pattern_expr>(id).capture);
            return;
        case node_kind::ERRDEFER_STATEMENT: {
            const auto& deferred{tree_.get_as<ast::errdefer_stmt>(id)};
            if (deferred.capture) { declare(*deferred.capture); }
            return;
        }
        case node_kind::LABEL_EXPRESSION: {
            const auto& labeled{tree_.get_as<ast::label_expr>(id)};
            if (labeled.name) { declare(*labeled.name, symbol_kind::LABEL); }
            return;
        }
        default: return;
        }
    }

  private:
    const mod::module_t& m_;
    const ast::AST&      tree_;
    std::vector<symbol>  symbols_;
    std::vector<holder>  holders_;
};

} // namespace

symbol_table::symbol_table(const mod::module_t& m) {
    PROFILE_FUNCTION();
    const auto& tree{m.ast};
    collector   found{m};
    found.run();

    const auto name_of{
        [&](const symbol& s) { return tree.get_as<ast::identifier_expr>(s.name).name; }};
    const auto at{[&](const symbol& s) { return tree.location_of(s.name); }};
    auto       holders{found.holders()};
    std::ranges::sort(
        found.symbols(), {}, [&](const symbol& s) { return std::pair{at(s), s.name.get_index()}; });
    std::ranges::sort(holders, [](const holder& a, const holder& b) {
        return a.span.start != b.span.start ? a.span.start < b.span.start : b.span.end < a.span.end;
    });

    ankerl::unordered_dense::map<usize, usize> holder_of_decl;
    for (usize i{0}; i < holders.size(); ++i) {
        if (holders[i].decl) { holder_of_decl.emplace(holders[i].decl->get_index(), i); }
    }

    // Both lists are in source order, so one walk keeps the holders open around each name
    sibling_counts     seen;
    std::vector<usize> open;
    usize              next_holder{0};
    const auto         close_before{[&](source_location here) {
        while (!open.empty() && holders[open.back()].span.end <= here) { open.pop_back(); }
    }};
    const auto         key_under{
        [&](stdx::opt_size parent) { return parent ? holders[*parent].key : u64{0}; }};
    const auto open_until{[&](source_location here) {
        for (; next_holder < holders.size() && holders[next_holder].span.start <= here;
             ++next_holder) {
            auto& h{holders[next_holder]};
            close_before(h.span.start);
            if (!open.empty()) { h.parent = open.back(); }
            // A declaration's key is its name's, which the walk reaches next, and a block has none
            if (h.block) {
                h.key = key_under(h.parent);
            } else if (!h.decl) {
                h.key = child_key(key_under(h.parent), h.label, seen);
            }
            open.emplace_back(next_holder);
        }
        close_before(here);
    }};

    for (auto& s : found.symbols()) {
        // Wrappers a default makes repeat a parameter where it's written
        if (!symbols_.empty() && at(symbols_.back()) == at(s)) {
            // and a name a pattern declares is captured there too, which says less of it
            if (auto& kept{symbols_.back()}; s.decl && !kept.decl) {
                kept.kind       = s.kind;
                kept.decl       = s.decl;
                kept.annotation = s.annotation;
            }
            by_name_.emplace(s.name.get_index(), static_cast<u32>(symbols_.size() - 1));
            continue;
        }

        open_until(at(s));
        stdx::opt_size under{open.empty() ? stdx::opt_size{} : stdx::opt_size{open.back()}};
        const auto own{s.decl ? holder_of_decl.find(s.decl->get_index()) : holder_of_decl.end()};
        // A name opens its own declaration, even under a scope the parser wrote at it
        const bool names_holder{own != holder_of_decl.end() &&
                                std::ranges::contains(open, own->second)};
        if (names_holder) { under = holders[own->second].parent; }

        s.key   = child_key(key_under(under), name_of(s), seen);
        s.scope = under;
        for (auto up{under}; up; up = holders[*up].parent) {
            if (holders[*up].symbol) {
                s.container = holders[*up].symbol;
                break;
            }
        }

        const auto index{static_cast<u32>(symbols_.size())};
        if (names_holder) {
            holders[own->second].key    = s.key;
            holders[own->second].symbol = index;
        }
        by_name_.emplace(s.name.get_index(), index);
        by_key_.emplace(s.key, index);
        symbols_.emplace_back(s);
    }

    // The holders after the last name are placed under their parents too
    if (!holders.empty()) { open_until(holders.back().span.start); }
    scopes_.reserve(holders.size());
    for (const auto& h : holders) {
        scopes_.emplace_back<scope>(
            {.span = h.span, .symbol = h.symbol, .parent = h.parent, .ordered = h.block});
    }
}

auto symbol_table::enclosing(source_location at) const -> stdx::option<const symbol&> {
    // The last scope starting at or before the position, then outward to one that holds it
    const auto after{
        std::ranges::upper_bound(scopes_, at, {}, [](const scope& s) { return s.span.start; })};
    if (after == scopes_.begin()) { return stdx::none; }
    for (stdx::opt_size i{static_cast<usize>(after - scopes_.begin()) - 1}; i;
         i = scopes_[*i].parent) {
        const auto& held{scopes_[*i]};
        if (at < held.span.end && held.symbol) { return symbols_[*held.symbol]; }
    }
    return stdx::none;
}

auto symbol_table::children(const symbol& s) const -> std::vector<gsl::not_null<const symbol*>> {
    const auto                                index{static_cast<u32>(&s - symbols_.data())};
    std::vector<gsl::not_null<const symbol*>> held;
    for (const auto& other : symbols_) {
        if (other.container && *other.container == index) { held.emplace_back(&other); }
    }
    return held;
}

auto symbol_table::container(const symbol& s) const -> stdx::option<const symbol&> {
    if (!s.container) { return stdx::none; }
    return symbols_[*s.container];
}

auto symbol_table::visible_at(const mod::module_t& m, source_location at) const
    -> std::vector<gsl::not_null<const symbol*>> {
    // How far out each scope around the position is, the innermost at zero
    ankerl::unordered_dense::map<usize, usize> depths;
    const auto                                 after{
        std::ranges::upper_bound(scopes_, at, {}, [](const scope& s) { return s.span.start; })};
    if (after != scopes_.begin()) {
        for (stdx::opt_size i{static_cast<usize>(after - scopes_.begin()) - 1}; i;
             i = scopes_[*i].parent) {
            if (at < scopes_[*i].span.end) { depths.emplace(*i, depths.size()); }
        }
    }

    struct seen {
        usize                        depth;
        source_location              declared;
        gsl::not_null<const symbol*> name;
    };
    std::vector<seen> found;
    for (const auto& s : symbols_) {
        // A field or a variant is reached through a value, not by its bare name
        if (s.kind == symbol_kind::FIELD || s.kind == symbol_kind::VARIANT ||
            s.kind == symbol_kind::INTERFACE_MEMBER) {
            continue;
        }
        const auto declared{m.ast.location_of(s.name)};
        if (!s.scope) {
            found.emplace_back<seen>({.depth = depths.size(), .declared = declared, .name = &s});
            continue;
        }
        const auto depth{depths.find(*s.scope)};
        if (depth == depths.end() || (scopes_[*s.scope].ordered && at <= declared)) { continue; }
        // A local isn't in scope in its own initializer, unless it's a function, which calls itself
        const auto decl{s.decl ? m.ast.get_as_opt<ast::decl_stmt>(*s.decl) : stdx::none};
        if (decl && scopes_[*s.scope].ordered && at < m.ast.end_location_of(*s.decl) &&
            !(decl->value && ast::node_id{*decl->value}.is<ast::function_expr>())) {
            continue;
        }
        found.emplace_back<seen>({.depth = depth->second, .declared = declared, .name = &s});
    }

    // The nearest scope first, and in one scope the latest declared, which shadows the others
    std::ranges::sort(found, [](const seen& a, const seen& b) {
        return a.depth != b.depth ? a.depth < b.depth : b.declared < a.declared;
    });
    std::vector<gsl::not_null<const symbol*>> names;
    names.reserve(found.size());
    for (const auto& s : found) { names.emplace_back(s.name); }
    return names;
}

auto symbol_table::find(ast::node_id name) const -> stdx::option<const symbol&> {
    const auto found{by_name_.find(name.get_index())};
    if (found == by_name_.end()) { return stdx::none; }
    return symbols_[found->second];
}

auto symbol_table::find(u64 key) const -> stdx::option<const symbol&> {
    const auto found{by_key_.find(key)};
    if (found == by_key_.end()) { return stdx::none; }
    return symbols_[found->second];
}

auto symbol_table::key_of(const mod::module_t& m, ast::node_id name) const -> u64 {
    if (const auto declared{find(name)}) { return declared->key; }
    const auto at{m.ast.location_of(name)};
    return stdx::hasher{at.line}.combine(at.column).finalize();
}

auto symbol_table::path_of(const mod::module_t& m, const symbol& s) const -> std::string {
    const auto name{m.ast.get_as<ast::identifier_expr>(s.name).name};
    if (!s.container) { return std::string{name}; }
    return fmt::format("{}.{}", path_of(m, symbols_[*s.container]), name);
}

auto module_index::order() -> void {
    // The later record of a name is the one kept, and one that names a symbol over one that doesn't
    std::ranges::stable_sort(occurrences_, {}, [](const occurrence& o) { return o.span.start; });
    std::vector<occurrence> kept;
    kept.reserve(occurrences_.size());
    for (auto& found : occurrences_) {
        if (kept.empty() || kept.back().span.start != found.span.start) {
            kept.emplace_back(std::move(found));
        } else if (found.symbol || !kept.back().symbol) {
            kept.back() = std::move(found);
        }
    }
    occurrences_ = std::move(kept);
}

auto module_index::finish(const mod::module_t& m) -> void {
    PROFILE_FUNCTION();
    // A module's syntax doesn't change, so its declarations are read once
    if (symbols_.all().empty()) { symbols_ = symbol_table{m}; }
    order();
}

auto module_index::adopt(std::vector<occurrence> older, const mod::module_t& m) -> void {
    // What this index already holds is recorded last, so it's what `finish` keeps
    older.insert(older.end(),
                 std::make_move_iterator(occurrences_.begin()),
                 std::make_move_iterator(occurrences_.end()));
    occurrences_ = std::move(older);
    finish(m);
}

auto module_index::claim(usize node, u32 pass, bool takes) -> bool {
    if (node >= typed_by_.size()) { typed_by_.resize(std::max(node + 1, typed_by_.size() * 2)); }
    auto& by{typed_by_[node]};
    if (by == 0 || takes) { by = pass; }
    return by == pass;
}

auto module_index::set_value(ast::node_id name, std::string shown) -> void {
    values_.insert_or_assign(name.get_index(), std::move(shown));
}

auto module_index::value_of(ast::node_id name) const -> stdx::option<std::string_view> {
    const auto found{values_.find(name.get_index())};
    if (found == values_.end()) { return stdx::none; }
    return std::string_view{found->second};
}

auto module_index::set_layout(ast::node_id name, shown_layout layout) -> void {
    layouts_.insert_or_assign(name.get_index(), layout);
}

auto module_index::layout_of(ast::node_id name) const -> stdx::option<shown_layout> {
    const auto found{layouts_.find(name.get_index())};
    if (found == layouts_.end()) { return stdx::none; }
    return found->second;
}

auto module_index::set_future(ast::node_id name, shown_future future) -> void {
    futures_.insert_or_assign(name.get_index(), std::move(future));
}

auto module_index::future_of(ast::node_id name) const -> stdx::option<const shown_future&> {
    const auto found{futures_.find(name.get_index())};
    if (found == futures_.end()) { return stdx::none; }
    return found->second;
}

auto keep_fuller(std::string& held, std::string shown) -> void {
    const auto rank{[](const std::string& text) { return std::pair{text.size(), text}; }};
    if (rank(held) < rank(shown)) { held = std::move(shown); }
}

auto module_index::set_borrows(ast::node_id name, std::string shown) -> void {
    keep_fuller(borrows_[name.get_index()], std::move(shown));
}

auto module_index::borrows_of(ast::node_id name) const -> stdx::option<std::string_view> {
    const auto found{borrows_.find(name.get_index())};
    if (found == borrows_.end()) { return stdx::none; }
    return found->second;
}

auto module_index::adopt_values(const module_index&                               older,
                                const ankerl::unordered_dense::map<usize, usize>& now_at) -> void {
    for (const auto& [node, shown] : older.values_) {
        const auto moved{now_at.find(node)};
        if (moved != now_at.end()) { values_.try_emplace(moved->second, shown); }
    }
    for (const auto& [node, layout] : older.layouts_) {
        const auto moved{now_at.find(node)};
        if (moved != now_at.end()) { layouts_.try_emplace(moved->second, layout); }
    }
    for (const auto& [node, future] : older.futures_) {
        const auto moved{now_at.find(node)};
        if (moved != now_at.end()) { futures_.try_emplace(moved->second, future); }
    }
    for (const auto& [node, shown] : older.borrows_) {
        const auto moved{now_at.find(node)};
        if (moved != now_at.end()) { keep_fuller(borrows_[moved->second], shown); }
    }
    for (const auto& [node, settled] : older.settled_) {
        const auto moved{now_at.find(node)};
        if (moved != now_at.end()) { settled_.try_emplace(moved->second, settled); }
    }
    for (const auto& [node, count] : older.left_out_) {
        const auto moved{now_at.find(node)};
        if (moved != now_at.end()) { left_out_.try_emplace(moved->second, count); }
    }
    for (const auto& [node, step] : older.steps_) {
        const auto moved{now_at.find(node)};
        if (moved != now_at.end()) { steps_.try_emplace(moved->second, step); }
    }
    for (const auto& [node, sometimes] : older.dropped_) {
        const auto moved{now_at.find(node)};
        if (moved != now_at.end()) { dropped_.try_emplace(moved->second, sometimes); }
    }
}

auto module_index::at(source_location target) const -> stdx::option<const occurrence&> {
    const auto start_of{[](const occurrence& o) { return o.span.start; }};
    const auto after{std::ranges::upper_bound(occurrences_, target, {}, start_of)};
    if (after == occurrences_.begin()) { return stdx::none; }
    const auto& found{*std::prev(after)};
    if (found.span.start.line != target.line || target.column >= found.span.end.column) {
        return stdx::none;
    }
    return found;
}

auto module_index::of(ast::node_id id, const mod::module_t& m) const
    -> stdx::option<const occurrence&> {
    if (const auto step{steps_.find(id.get_index())}; step != steps_.end()) { return step->second; }
    const auto span{name_span(m, written_name{id})};
    return span ? at(span->start) : stdx::none;
}

auto module_index::of(ast::explicit_type_id id, const mod::module_t& m) const
    -> stdx::option<const occurrence&> {
    const auto span{name_span(m, written_name{id})};
    return span ? at(span->start) : stdx::none;
}

auto name_span(const mod::module_t& m, const written_name& written) -> stdx::option<source_span> {
    const auto& tree{m.ast};
    if (const auto node{written.as_opt<ast::node_id>()}) { return span_of(tree, *node); }

    const auto type{written.as<ast::explicit_type_id>()};
    if (const auto ident{tree.get_as_opt<ast::identifier_expr>(type)}) {
        // A type written behind `&`, `&mut` or `^` starts at its modifier, so the name is its end
        const auto            end{tree.end_location_of(type)};
        const auto            length{ident->name.size()};
        const source_location start{end.line, end.column >= length ? end.column - length : 0};
        if (end.column >= length && m.source_between(start, end) == ident->name) {
            return source_span{start, end};
        }
        return source_span{tree.location_of(type), end};
    }
    if (const auto dot{tree.get_as_opt<ast::dot_expr>(type)}) {
        return span_of(tree, ast::node_id{dot->member});
    }
    if (const auto named{tree.get_as_opt<ast::explicit_expr_type>(type)}) {
        ast::node_id expr{named->expr};
        if (const auto dot{tree.get_as_opt<ast::dot_expr>(expr)}) { expr = dot->member; }
        if (tree.get_as_opt<ast::identifier_expr>(expr)) { return span_of(tree, expr); }
    }
    return stdx::none;
}

} // namespace ghoti::sema::index
