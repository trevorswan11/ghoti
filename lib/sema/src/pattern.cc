#include "sema/pattern.hh"

#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <gsl/pointers>
#include <gsl/span>
#include <stdx/assert.hh>
#include <stdx/memory.hh>
#include <stdx/option.hh>
#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "ast/id.hh"
#include "support/big_int.hh"
#include "support/int128.hh"
#include "types/aggregates.hh"
#include "types/numbers.hh"
#include "types/type.hh"

namespace ghoti::sema::pattern {

namespace {

constexpr usize MAX_DECISION_NODES{200'000};

[[nodiscard]] auto
make_node(node_kind kind, stdx::option<ast::node_id> source, types::type& value_type) -> node_ptr {
    auto out{stdx::make_nullable_box<node>(node{.source = source, .value_type = &value_type})};
    out->kind = kind;
    return out;
}

// The range of values an integer column can hold, or none for an unbounded `comptime_int`
struct int_bounds {
    big_int lo;
    big_int hi;
};

[[nodiscard]] auto bounds_of(const types::type& t, u32 ptr_bits) -> stdx::option<int_bounds> {
    u64  bits{0};
    bool is_signed{false};
    if (const auto info{as_integer(t)}) {
        bits      = info->bits;
        is_signed = info->is_signed;
    } else if (t.get_kind() == types::type_kind::USIZE) {
        bits = ptr_bits;
    } else if (t.get_kind() == types::type_kind::ISIZE) {
        bits      = ptr_bits;
        is_signed = true;
    } else {
        return stdx::none;
    }
    return int_bounds{.lo = big_int::min_of(bits, is_signed),
                      .hi = big_int::max_of(bits, is_signed)};
}

[[nodiscard]] auto union_field_name(const types::union_t& u, usize i) -> std::string_view {
    return u.field_names[i];
}

[[nodiscard]] auto enum_variant_name(const types::enum_t& e, usize i) -> std::string_view {
    return e.variant_names[i];
}

auto collect_captures(const node& n, std::vector<capture_site>& out) -> void {
    for (const auto& site : n.captures) { out.emplace_back(site); }
    for (const auto& sub : n.children) { collect_captures(*sub.pattern, out); }
}

struct row {
    usize                                   id{0};
    usize                                   arm{0};
    bool                                    guarded{false};
    std::vector<gsl::not_null<const node*>> cells{};
    std::vector<binding>                    bindings{};
};

struct witness_step {
    usize       occ{0};
    std::string label;
};

class tree_builder {
  public:
    tree_builder(gsl::span<const row_input> inputs, types::type& scrutinee, u32 ptr_bits)
        : ptr_bits_{ptr_bits} {
        tree_.occurrences.emplace_back<occurrence>({.value_type = &scrutinee});
        tree_.row_reached.assign(inputs.size(), false);

        std::vector<row> rows;
        rows.reserve(inputs.size());
        for (usize i{0}; i < inputs.size(); ++i) {
            row r{.id = i, .arm = inputs[i].arm, .guarded = inputs[i].guarded};
            add_cell(r, inputs[i].root, 0);
            rows.emplace_back(std::move(r));
        }
        std::vector<usize>        columns{0};
        std::vector<witness_step> path;
        tree_.root = decide(std::move(rows), std::move(columns), path);
    }

    // Each value listed is a column of its own from the start, under a root nothing tests
    tree_builder(gsl::span<const row_input> inputs, gsl::span<const subject> subjects, u32 ptr_bits)
        : ptr_bits_{ptr_bits}, subject_count_{subjects.size()} {
        ASSERT(!subjects.empty(), "a match lists at least one value");
        tree_.occurrences.emplace_back<occurrence>({.value_type = subjects.front().value_type});
        tree_.row_reached.assign(inputs.size(), false);
        tree_.missing_is_flat = false;

        std::vector<usize> columns;
        for (usize i{0}; i < subjects.size(); ++i) {
            tree_.occurrences.emplace_back<occurrence>({
                .parent     = 0,
                .step       = step_kind::SUBJECT,
                .index      = i,
                .name       = subjects[i].name,
                .value_type = subjects[i].value_type,
            });
            columns.emplace_back(tree_.occurrences.size() - 1);
        }

        std::vector<row> rows;
        rows.reserve(inputs.size());
        for (usize i{0}; i < inputs.size(); ++i) {
            row        r{.id = i, .arm = inputs[i].arm, .guarded = inputs[i].guarded};
            const auto root{inputs[i].root};
            ASSERT(root->kind == node_kind::SUBJECTS || root->kind == node_kind::WILDCARD,
                   "a row of a match on several values lists them or is `_`");
            for (usize s{0}; s < subjects.size(); ++s) {
                const auto found{std::ranges::find(root->children, s, &child::index)};
                add_cell(r,
                         found != root->children.end() ? found->pattern.get()
                                                       : wildcard(*subjects[s].value_type),
                         columns[s]);
            }
            rows.emplace_back(std::move(r));
        }
        std::vector<witness_step> path;
        tree_.root = decide(std::move(rows), std::move(columns), path);
    }

    [[nodiscard]] auto take() && -> decision_tree { return std::move(tree_); }

  private:
    static auto add_cell(row& r, gsl::not_null<const node*> cell, usize occ) -> void {
        for (const auto& site : cell->captures) { r.bindings.emplace_back(site.capture, occ); }
        r.cells.emplace_back(cell);
    }

    [[nodiscard]] auto wildcard(types::type& t) -> gsl::not_null<const node*> {
        wildcards_.emplace_back(make_node(node_kind::WILDCARD, stdx::none, t));
        return wildcards_.back().get();
    }

    auto add_node(decision d) -> usize {
        tree_.nodes.emplace_back(std::move(d));
        return tree_.nodes.size() - 1;
    }

    auto add_occurrence(usize parent, const child& c, step_kind step) -> usize {
        tree_.occurrences.emplace_back<occurrence>({
            .parent     = parent,
            .step       = step,
            .index      = c.index,
            .name       = c.name,
            .value_type = &c.value_type,
            .bit_packed = c.bit_packed,
        });
        return tree_.occurrences.size() - 1;
    }

    // Reads a witness back out of the steps that led to a failure
    [[nodiscard]] auto render(usize occ, gsl::span<const witness_step> path) const -> std::string {
        std::string label;
        for (const auto& s : path) {
            if (s.occ == occ) { label = s.label; }
        }

        std::vector<std::pair<usize, std::string>> parts;
        for (usize i{occ + 1}; i < tree_.occurrences.size(); ++i) {
            if (tree_.occurrences[i].parent != occ) { continue; }
            const auto constrained{std::ranges::any_of(path, [&](const witness_step& s) {
                for (stdx::opt_size at{s.occ}; at; at = tree_.occurrences[*at].parent) {
                    if (*at == i) { return true; }
                }
                return false;
            })};
            if (constrained) { parts.emplace_back(i, render(i, path)); }
        }
        if (parts.empty()) { return label.empty() ? "_" : label; }

        // A string's bytes say nothing useful once they're spelled out one at a time
        if (std::ranges::any_of(parts, [&](const auto& part) {
                return tree_.occurrences[part.first].step == step_kind::SLICE_BYTES;
            })) {
            return "_";
        }

        const auto first_step{tree_.occurrences[parts.front().first].step};
        // The values a match lists, by name when it names them, else every one by position
        if (first_step == step_kind::SUBJECT) {
            std::vector<std::string> values(subject_count_, "_");
            if (!tree_.occurrences[parts.front().first].name.empty()) {
                values.clear();
                for (const auto& [at, text] : parts) {
                    values.emplace_back(fmt::format(".{} = {}", tree_.occurrences[at].name, text));
                }
            } else {
                for (const auto& [at, text] : parts) { values[tree_.occurrences[at].index] = text; }
            }
            return fmt::format(".{{ {} }}", fmt::join(values, ", "));
        }
        // A reference is matched through unwritten, a pointer only through a written `^`
        if (first_step == step_kind::DEREF) {
            const auto& inner{parts.front().second};
            if (tree_.occurrences[occ].value_type->get_kind() != types::type_kind::POINTER) {
                return inner;
            }
            return inner.contains("..") ? fmt::format("^({})", inner) : fmt::format("^{}", inner);
        }
        if (first_step == step_kind::PAYLOAD) {
            return fmt::format("{}({})", label, parts.front().second);
        }
        // A tuple's elements are listed by position, the ones no test reached as `_`
        if (const auto tuple{tuple_of(*tree_.occurrences[occ].value_type)};
            tuple && first_step == step_kind::FIELD) {
            std::vector<std::string> elements(tuple->fields.size(), "_");
            for (const auto& [at, text] : parts) { elements[tree_.occurrences[at].index] = text; }
            return fmt::format(".{{ {} }}", fmt::join(elements, ", "));
        }
        if (first_step == step_kind::FIELD) {
            std::vector<std::string> fields;
            fields.reserve(parts.size());
            for (const auto& [at, text] : parts) {
                fields.emplace_back(fmt::format(".{} = {}", tree_.occurrences[at].name, text));
            }
            return fmt::format(".{{ {} }}", fmt::join(fields, ", "));
        }
        const auto arr{tree_.occurrences[occ].value_type->get_data().as_opt<types::array>()};
        std::vector<std::string> elements(
            arr ? arr->len.known().value_or(parts.size()) : parts.size(), "_");
        for (const auto& [at, text] : parts) { elements[tree_.occurrences[at].index] = text; }
        return fmt::format(".{{ {} }}", fmt::join(elements, ", "));
    }

    auto fail(gsl::span<const witness_step> path) -> usize {
        // Rows written before an opaque one fall through to the rows from it on
        if (!fallbacks_.empty()) { return fallbacks_.back(); }
        if (tree_.missing.size() < 8) {
            auto text{render(0, path)};
            if (std::ranges::any_of(path, [](const witness_step& s) { return s.occ != 0; })) {
                tree_.missing_is_flat = false;
            }
            if (!std::ranges::contains(tree_.missing, text)) {
                tree_.missing.emplace_back(std::move(text));
            }
        }
        return add_node(decision{});
    }

    auto decide(std::vector<row> rows, std::vector<usize> columns, std::vector<witness_step>& path)
        -> usize {
        if (tree_.nodes.size() > MAX_DECISION_NODES) {
            tree_.too_complex = true;
            return add_node(decision{});
        }
        if (rows.empty()) { return fail(path); }

        const auto& first{rows.front()};
        const auto  col{std::ranges::find_if(first.cells, [](gsl::not_null<const node*> cell) {
            return cell->kind != node_kind::WILDCARD;
        })};
        if (col == first.cells.end()) { return leaf(std::move(rows), std::move(columns), path); }
        const auto col_idx{static_cast<usize>(col - first.cells.begin())};

        const auto holds_opaque{std::ranges::any_of(
            rows, [&](const row& r) { return r.cells[col_idx]->kind == node_kind::OPAQUE; })};
        if (holds_opaque) {
            if (first.cells[col_idx]->kind != node_kind::OPAQUE) {
                return before_opaque(std::move(rows), std::move(columns), col_idx, path);
            }
            return sequence(std::move(rows), std::move(columns), col_idx, path);
        }

        switch (first.cells[col_idx]->kind) {
        case node_kind::RECORD:
        case node_kind::ARRAY:
        case node_kind::DEREF:  return expand(std::move(rows), std::move(columns), col_idx, path);
        case node_kind::VARIANT:
            return variants(std::move(rows), std::move(columns), col_idx, path);
        case node_kind::ENUM_VALUE:
            return enums(std::move(rows), std::move(columns), col_idx, path);
        case node_kind::BOOL_VALUE:
            return bools(std::move(rows), std::move(columns), col_idx, path);
        case node_kind::INT_RANGE:
            return intervals(std::move(rows), std::move(columns), col_idx, path);
        default: UNREACHABLE("Wildcards and opaque cells were handled above");
        }
    }

    auto leaf(std::vector<row> rows, std::vector<usize> columns, std::vector<witness_step>& path)
        -> usize {
        const auto& first{rows.front()};
        tree_.row_reached[first.id] = true;
        decision out{.kind = decision_kind::LEAF, .arm = first.arm, .bindings = first.bindings};
        if (first.guarded) {
            std::vector<row> rest(std::make_move_iterator(rows.begin() + 1),
                                  std::make_move_iterator(rows.end()));
            out.fallthrough = decide(std::move(rest), std::move(columns), path);
        }
        return add_node(std::move(out));
    }

    // Drops column `at` from a row, splicing `replacement` cells in its place
    static auto replace_cell(row&                                        r,
                             usize                                       at,
                             gsl::span<const gsl::not_null<const node*>> replacement) -> void {
        r.cells.erase(r.cells.begin() + static_cast<idiff>(at));
        r.cells.insert(
            r.cells.begin() + static_cast<idiff>(at), replacement.begin(), replacement.end());
    }

    // A value with one shape needs no test: its parts just become columns of their own
    auto expand(std::vector<row>           rows,
                std::vector<usize>         columns,
                usize                      col,
                std::vector<witness_step>& path) -> usize {
        const auto parent{columns[col]};
        const auto kind{rows.front().cells[col]->kind};
        const auto step{kind == node_kind::RECORD  ? step_kind::FIELD
                        : kind == node_kind::ARRAY ? step_kind::ELEMENT
                                                   : step_kind::DEREF};

        // Every part any row looks at, in layout order
        std::vector<gsl::not_null<const child*>> parts;
        for (const auto& r : rows) {
            for (const auto& c : r.cells[col]->children) {
                const auto known{std::ranges::any_of(
                    parts, [&](gsl::not_null<const child*> p) { return p->index == c.index; })};
                if (!known) { parts.emplace_back(&c); }
            }
        }
        std::ranges::sort(parts, {}, [](gsl::not_null<const child*> c) { return c->index; });

        std::vector<usize> part_occs;
        part_occs.reserve(parts.size());
        const auto is_slice{kind == node_kind::RECORD &&
                            tree_.occurrences[parent].value_type->get_kind() ==
                                types::type_kind::SLICE};
        for (const auto part : parts) {
            const auto is_bytes{is_slice && part->index == SLICE_BYTES_FIELD_INDEX};
            part_occs.emplace_back(
                add_occurrence(parent, *part, is_bytes ? step_kind::SLICE_BYTES : step));
        }

        for (auto& r : rows) {
            const auto                              cell{r.cells[col]};
            std::vector<gsl::not_null<const node*>> replacement;
            replacement.reserve(parts.size());
            for (usize i{0}; i < parts.size(); ++i) {
                const auto found{std::ranges::find_if(
                    cell->children, [&](const child& c) { return c.index == parts[i]->index; })};
                const auto sub{found != cell->children.end() ? found->pattern.get()
                                                             : wildcard(parts[i]->value_type)};
                for (const auto& site : sub->captures) {
                    r.bindings.emplace_back(site.capture, part_occs[i]);
                }
                replacement.emplace_back(sub);
            }
            replace_cell(r, col, replacement);
        }
        columns.erase(columns.begin() + static_cast<idiff>(col));
        columns.insert(
            columns.begin() + static_cast<idiff>(col), part_occs.begin(), part_occs.end());
        return decide(std::move(rows), std::move(columns), path);
    }

    // Rows left when `col` holds nothing a test could tell apart
    [[nodiscard]] static auto default_rows(const std::vector<row>& rows, usize col)
        -> std::vector<row> {
        std::vector<row> out;
        for (const auto& r : rows) {
            if (r.cells[col]->kind == node_kind::WILDCARD) {
                auto copy{r};
                replace_cell(copy, col, {});
                out.emplace_back(std::move(copy));
            }
        }
        return out;
    }

    [[nodiscard]] static auto without_column(std::vector<usize> columns, usize col)
        -> std::vector<usize> {
        columns.erase(columns.begin() + static_cast<idiff>(col));
        return columns;
    }

    auto variants(const std::vector<row>&    rows,
                  std::vector<usize>         columns,
                  usize                      col,
                  std::vector<witness_step>& path) -> usize {
        const auto occ{columns[col]};
        auto&      union_type{*tree_.occurrences[occ].value_type};
        const auto union_data{union_type.get_data().as<types::union_t>()};

        std::vector<usize> listed;
        for (const auto& r : rows) {
            const auto cell{r.cells[col]};
            if (cell->kind == node_kind::VARIANT && !std::ranges::contains(listed, cell->index)) {
                listed.emplace_back(cell->index);
            }
        }

        decision out{.kind = decision_kind::SWITCH, .occ = occ};
        for (const auto variant : listed) {
            auto&      payload{union_data.type_at(variant)};
            const bool has_payload{payload.get_kind() != types::type_kind::VOID_};
            const auto payload_occ{[&] -> stdx::opt_size {
                if (!has_payload) { return stdx::none; }
                const child part{
                    variant, union_field_name(union_data, variant), payload, false, {}};
                return add_occurrence(occ, part, step_kind::PAYLOAD);
            }()};

            std::vector<row> specialized;
            for (const auto& r : rows) {
                const auto cell{r.cells[col]};
                if (cell->kind == node_kind::VARIANT && cell->index != variant) { continue; }
                auto copy{r};

                const auto make_payload_sub{[&] -> std::vector<gsl::not_null<const node*>> {
                    const auto sub{cell->kind == node_kind::VARIANT
                                       ? cell->children.front().pattern.get()
                                       : wildcard(payload)};
                    for (const auto& site : sub->captures) {
                        copy.bindings.emplace_back(site.capture, *payload_occ);
                    }
                    return {sub};
                }};
                const auto cells{has_payload ? make_payload_sub()
                                             : std::vector<gsl::not_null<const node*>>{}};
                replace_cell(copy, col, cells);
                specialized.emplace_back(std::move(copy));
            }

            auto next_columns{columns};
            next_columns.erase(next_columns.begin() + static_cast<idiff>(col));
            if (payload_occ) {
                next_columns.insert(next_columns.begin() + static_cast<idiff>(col), *payload_occ);
            }
            path.emplace_back(occ, fmt::format(".{}", union_field_name(union_data, variant)));
            const auto target{decide(std::move(specialized), std::move(next_columns), path)};
            path.pop_back();
            out.cases.emplace_back<switch_case>({
                .kind   = test_kind::TAG,
                .index  = variant,
                .target = target,
            });
        }

        if (listed.size() < union_data.fields.size()) {
            std::vector<std::string> missing;
            for (usize i{0}; i < union_data.fields.size(); ++i) {
                if (!std::ranges::contains(listed, i)) {
                    missing.emplace_back(fmt::format(".{}", union_field_name(union_data, i)));
                }
            }
            out.otherwise = decide_default(rows, columns, col, occ, missing, path);
        }
        return add_node(std::move(out));
    }

    // What runs for every constructor no row names, with those constructors as its witnesses
    auto decide_default(const std::vector<row>&      rows,
                        const std::vector<usize>&    columns,
                        usize                        col,
                        usize                        occ,
                        gsl::span<const std::string> missing,
                        std::vector<witness_step>&   path) -> usize {
        auto fallback{default_rows(rows, col)};
        if (!fallback.empty()) {
            return decide(std::move(fallback), without_column(columns, col), path);
        }
        usize target{0};
        for (const auto& label : missing) {
            path.emplace_back(occ, label);
            target = fail(path);
            path.pop_back();
        }
        return target;
    }

    auto enums(const std::vector<row>&    rows,
               std::vector<usize>         columns,
               usize                      col,
               std::vector<witness_step>& path) -> usize {
        const auto occ{columns[col]};
        auto&      enum_type{*tree_.occurrences[occ].value_type};
        const auto enum_data{enum_type.get_data().as<types::enum_t>()};

        std::vector<gsl::not_null<const node*>> listed;
        for (const auto& r : rows) {
            const auto cell{r.cells[col]};
            if (cell->kind == node_kind::ENUM_VALUE &&
                std::ranges::none_of(listed, [&](gsl::not_null<const node*> l) {
                    return l->index == cell->index;
                })) {
                listed.emplace_back(cell);
            }
        }

        decision out{.kind = decision_kind::SWITCH, .occ = occ};
        for (const auto variant : listed) {
            std::vector<row> specialized;
            for (const auto& r : rows) {
                const auto cell{r.cells[col]};
                if (cell->kind == node_kind::ENUM_VALUE && cell->index != variant->index) {
                    continue;
                }
                auto copy{r};
                replace_cell(copy, col, {});
                specialized.emplace_back(std::move(copy));
            }
            path.emplace_back(occ, fmt::format(".{}", variant->name));
            const auto target{decide(std::move(specialized), without_column(columns, col), path)};
            path.pop_back();
            out.cases.emplace_back(switch_case{.kind   = test_kind::ENUM,
                                               .index  = variant->index,
                                               .source = variant->source,
                                               .target = target});
        }

        if (listed.size() < enum_data.variant_count() || enum_data.non_exhaustive) {
            std::vector<std::string> missing;
            for (usize i{0}; i < enum_data.variant_count(); ++i) {
                const auto named{std::ranges::any_of(
                    listed, [&](gsl::not_null<const node*> l) { return l->index == i; })};
                if (!named) {
                    missing.emplace_back(fmt::format(".{}", enum_variant_name(enum_data, i)));
                }
            }
            if (missing.empty()) { missing.emplace_back("_"); }
            out.otherwise = decide_default(rows, columns, col, occ, missing, path);
        }
        return add_node(std::move(out));
    }

    auto bools(std::vector<row>           rows,
               std::vector<usize>         columns,
               usize                      col,
               std::vector<witness_step>& path) -> usize {
        const auto               occ{columns[col]};
        decision                 out{.kind = decision_kind::SWITCH, .occ = occ};
        std::vector<std::string> missing;
        for (const bool value : {true, false}) {
            const auto named{std::ranges::any_of(rows, [&](const row& r) {
                const auto cell{r.cells[col]};
                return cell->kind == node_kind::BOOL_VALUE && cell->boolean == value;
            })};
            if (!named) {
                missing.emplace_back(value ? "true" : "false");
                continue;
            }
            std::vector<row> specialized;
            for (const auto& r : rows) {
                const auto cell{r.cells[col]};
                if (cell->kind == node_kind::BOOL_VALUE && cell->boolean != value) { continue; }
                auto copy{r};
                replace_cell(copy, col, {});
                specialized.emplace_back(std::move(copy));
            }
            path.emplace_back(occ, value ? "true" : "false");
            const auto target{decide(std::move(specialized), without_column(columns, col), path)};
            path.pop_back();
            out.cases.emplace_back(
                switch_case{.kind = test_kind::BOOL, .boolean = value, .target = target});
        }
        if (!missing.empty()) {
            out.otherwise = decide_default(rows, columns, col, occ, missing, path);
        }
        return add_node(std::move(out));
    }

    auto intervals(std::vector<row>           rows,
                   std::vector<usize>         columns,
                   usize                      col,
                   std::vector<witness_step>& path) -> usize {
        const auto occ{columns[col]};
        const auto one{big_int{i128{1}}};

        // Cut the number line wherever a range starts or ends, so each piece is all-or-nothing
        std::vector<big_int> cuts;
        for (const auto& r : rows) {
            const auto cell{r.cells[col]};
            if (cell->kind == node_kind::INT_RANGE) {
                cuts.emplace_back(cell->lo);
                cuts.emplace_back(cell->hi + one);
            }
        }
        std::ranges::sort(cuts);
        const auto repeated{std::ranges::unique(cuts)};
        cuts.erase(repeated.begin(), repeated.end());

        struct piece {
            big_int            lo;
            big_int            hi;
            std::vector<usize> covering;
        };
        std::vector<piece> pieces;
        for (usize i{0}; i + 1 < cuts.size(); ++i) {
            const auto         lo{cuts[i]};
            const auto         hi{cuts[i + 1] - one};
            std::vector<usize> covering;
            for (usize k{0}; k < rows.size(); ++k) {
                const auto cell{rows[k].cells[col]};
                if (cell->kind == node_kind::INT_RANGE && cell->lo <= lo && hi <= cell->hi) {
                    covering.emplace_back(k);
                }
            }
            if (covering.empty()) { continue; }
            // Neighbors that select the same rows are one test
            if (!pieces.empty() && pieces.back().covering == covering &&
                pieces.back().hi + one == lo) {
                pieces.back().hi = hi;
            } else {
                pieces.emplace_back(lo, hi, std::move(covering));
            }
        }

        decision out{.kind = decision_kind::SWITCH, .occ = occ};
        for (const auto& p : pieces) {
            std::vector<row> specialized;
            for (usize k{0}; k < rows.size(); ++k) {
                if (rows[k].cells[col]->kind == node_kind::INT_RANGE &&
                    !std::ranges::contains(p.covering, k)) {
                    continue;
                }
                auto copy{rows[k]};
                replace_cell(copy, col, {});
                specialized.emplace_back(std::move(copy));
            }
            path.emplace_back(occ, interval_label(p.lo, p.hi));
            const auto target{decide(std::move(specialized), without_column(columns, col), path)};
            path.pop_back();
            out.cases.emplace_back(
                switch_case{.kind = test_kind::INTERVAL, .lo = p.lo, .hi = p.hi, .target = target});
        }

        // Whatever the pieces leave of the type's range goes to the wildcard rows
        std::vector<std::string> gaps;
        const auto               bounds{bounds_of(*tree_.occurrences[occ].value_type, ptr_bits_)};
        if (!bounds) {
            gaps.emplace_back("_");
        } else {
            auto next{bounds->lo};
            for (const auto& p : pieces) {
                if (next < p.lo) { gaps.emplace_back(interval_label(next, p.lo - one)); }
                next = p.hi + one;
            }
            if (next <= bounds->hi) { gaps.emplace_back(interval_label(next, bounds->hi)); }
        }
        if (!gaps.empty()) { out.otherwise = decide_default(rows, columns, col, occ, gaps, path); }
        return add_node(std::move(out));
    }

    [[nodiscard]] static auto interval_label(const big_int& lo, const big_int& hi) -> std::string {
        return lo == hi ? lo.to_string() : fmt::format("{}..={}", lo.to_string(), hi.to_string());
    }

    // The rows before the first opaque one decide as usual, and what none of them matches goes on
    // to the rows from it on
    auto before_opaque(std::vector<row>           rows,
                       std::vector<usize>         columns,
                       usize                      col,
                       std::vector<witness_step>& path) -> usize {
        const auto       opaque{std::ranges::find_if(
            rows, [&](const row& r) { return r.cells[col]->kind == node_kind::OPAQUE; })};
        std::vector<row> rest(std::make_move_iterator(opaque), std::make_move_iterator(rows.end()));
        rows.erase(opaque, rows.end());

        fallbacks_.emplace_back(decide(std::move(rest), columns, path));
        const auto out{decide(std::move(rows), std::move(columns), path)};
        fallbacks_.pop_back();
        return out;
    }

    // An opaque pattern can overlap anything, so rows are tried strictly one at a time
    auto sequence(std::vector<row>           rows,
                  std::vector<usize>         columns,
                  usize                      col,
                  std::vector<witness_step>& path) -> usize {
        const auto occ{columns[col]};
        const auto cell{rows.front().cells[col]};
        ASSERT(cell->source, "An opaque test comes from a written pattern");

        decision out{.kind = decision_kind::SEQUENCE, .occ = occ, .test = cell->source};

        std::vector<row> rest(rows.begin() + 1, rows.end());
        out.on_false = decide(std::move(rest), columns, path);

        auto matched{std::move(rows)};
        matched.front().cells[col] = wildcard(*cell->value_type);
        out.on_true                = decide(std::move(matched), std::move(columns), path);
        return add_node(std::move(out));
    }

  private:
    u32                   ptr_bits_;
    usize                 subject_count_{1};
    decision_tree         tree_;
    std::vector<node_ptr> wildcards_;
    std::vector<usize>    fallbacks_;
};

} // namespace

auto captures_of(const node& root) -> std::vector<capture_site> {
    std::vector<capture_site> out;
    collect_captures(root, out);
    return out;
}

auto compile(gsl::span<const row_input> rows, types::type& scrutinee_type, u32 target_ptr_bits)
    -> decision_tree {
    PROFILE_FUNCTION();
    return tree_builder{rows, scrutinee_type, target_ptr_bits}.take();
}

auto compile(gsl::span<const row_input> rows,
             gsl::span<const subject>   subjects,
             u32                        target_ptr_bits) -> decision_tree {
    PROFILE_FUNCTION();
    return tree_builder{rows, subjects, target_ptr_bits}.take();
}

} // namespace ghoti::sema::pattern
