#include "syntax/layout_engine.hh"

#include <algorithm>
#include <initializer_list>
#include <limits>
#include <ostream>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/ostream.h>
#include <gsl/span>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>

#include "support/unicode.hh"
#include "syntax/doc.hh"

namespace ghoti::syntax {

auto layout_engine::render(std::ostream& os) -> void {
    for (const auto root : doc_manager_) { render(root, os); }
}

auto layout_engine::render(doc_id root, std::ostream& os) -> void {
    layout_state state{.stack = {{
                           .doc         = root,
                           .indent_cols = 0,
                           .mode        = layout_mode::FLAT,
                       }}};
    lay_out(state, 0, os, true);
}

auto layout_engine::lay_out(layout_state& state,
                            usize         until,
                            std::ostream& os,
                            bool          lookahead) const -> void {
    auto& stack{state.stack};
    auto& current_width{state.current_width};
    auto& pending_cols{state.pending_cols};

    const auto flush_indent = [&] {
        if (pending_cols == 0) { return; }
        fmt::print(os, "{:{}}", "", pending_cols);
        pending_cols = 0;
    };

    const auto break_line = [&](u16 cols) {
        fmt::print(os, "\n");
        pending_cols  = cols;
        current_width = cols;
        ++state.lines;
    };

    const auto space = [&] {
        flush_indent();
        fmt::print(os, " ");
        ++current_width;
    };

    while (stack.size() > until && state.lines < state.stop_after) {
        auto [doc, indent_cols, mode, fill_from, fill_broken, after_content]{stack.back()};
        stack.pop_back();

        doc_manager_[doc].visit(
            [&](docs::text t) {
                flush_indent();
                fmt::print(os, "{}", t.text);
                current_width += static_cast<u32>(display_width(t.text));
                state.overflows = state.overflows || current_width > max_width_;
            },
            [&](const docs::concat& c) {
                // Push in reverse order to process children seq
                for (const auto& child : c.children | std::views::reverse) {
                    stack.emplace_back(child, indent_cols, mode);
                }
            },
            [&](docs::indent i) {
                stack.emplace_back(i.child, static_cast<u16>(indent_cols + indent_spaces_), mode);
            },
            [&](docs::group g) {
                if (mode == layout_mode::LOCKED) {
                    stack.emplace_back(g.child, indent_cols, mode);
                    return;
                }
                // A prefix's group breaks before anything after it that could be whole does
                const auto fits_here{[&] {
                    if (!g.flat_rest) { return fits(current_width, g.child, stack); }
                    auto width_left{static_cast<i64>(max_width_) - static_cast<i64>(current_width)};
                    return measure(g.child, width_left) &&
                           measure_line(stack, {}, width_left, line_rule::PRINTED) ==
                               line_end::ENDS;
                }};
                const bool flat{
                    !g.force_break &&
                    (fits_here() || (lookahead && breaks_either_way(state, doc, indent_cols)))};
                if (!flat) { state.breaker.emplace(doc); }
                stack.emplace_back(
                    g.child, indent_cols, flat ? layout_mode::LOCKED : layout_mode::BREAK);
            },
            [&](docs::line_or_space l) {
                if (mode != layout_mode::BREAK) {
                    flush_indent();
                    fmt::print(os, "{}", l.space_text);
                    current_width += static_cast<u32>(l.space_text.size());
                } else {
                    break_line(indent_cols);
                }
            },
            [&](docs::hard_line) { break_line(indent_cols); },
            [&](docs::soft_line) {
                if (mode == layout_mode::BREAK) { break_line(indent_cols); }
            },
            [&](docs::if_break b) {
                stack.emplace_back(
                    mode == layout_mode::BREAK ? b.when_broken : b.when_flat, indent_cols, mode);
            },
            [&](docs::align a) {
                stack.emplace_back(a.child, static_cast<u16>(current_width + a.columns), mode);
            },
            [&](docs::line_suffix s) {
                // A comment after the code is never what makes a line too long
                if (!state.simulated) { stack.emplace_back(s.child, indent_cols, mode); }
            },
            [&](docs::verbatim v) {
                // The source lines carry their own indent
                pending_cols = 0;
                for (usize i{0}; const auto line : v.text | std::views::split('\n')) {
                    if (i++ != 0) {
                        fmt::print(os, "\n");
                        ++state.lines;
                    }
                    std::string_view text{line.begin(), line.end()};
                    if (text.ends_with('\r')) { text.remove_suffix(1); }
                    fmt::print(os, "{}", text);
                    current_width = static_cast<u32>(display_width(text));
                }
            },
            [&](const docs::fill& f) {
                if (mode != layout_mode::BREAK) {
                    for (const auto part : f.parts | std::views::reverse) {
                        stack.emplace_back(part, indent_cols, mode);
                    }
                    return;
                }

                // A content is flat when it fits and runs one indent in once a separator has broken
                const auto inner{static_cast<u16>(indent_cols + indent_spaces_)};
                const auto content_indent{fill_broken ? inner : indent_cols};
                const auto content{f.parts[fill_from]};

                using command_span = gsl::span<const layout_command>;
                const command_span after_fill{stack};
                const bool         last{fill_from + 1 == f.parts.size()};
                const auto         separator{last ? content : f.parts[fill_from + 1]};
                const auto         head{last ? stdx::option<doc_id>{} : f.heads[fill_from / 2]};
                const auto         next{last ? content : f.parts[fill_from + 2]};
                const auto next_rest{fill_from + 3 == f.parts.size() ? after_fill : command_span{}};

                // Whether what follows the next content breaks wherever the separator puts it, so
                // breaking the separator wouldn't make it fit, as `stays_anyway` is for a group
                const auto rest_breaks_either_way{[&](bool with_content) {
                    if (next_rest.empty()) { return false; }
                    auto flat_left{static_cast<i64>(max_width_) - static_cast<i64>(current_width)};
                    if (with_content && !measure(content, flat_left)) { return false; }
                    if (!measure(separator, flat_left)) { return false; }
                    const auto next_from{
                        static_cast<u32>(static_cast<i64>(max_width_) - flat_left)};
                    if (!measure(next, flat_left)) { return false; }
                    auto broken_left{static_cast<i64>(max_width_) - static_cast<i64>(inner)};
                    if (!measure(next, broken_left)) { return false; }
                    if (!overflows_either_way(next_rest, flat_left, broken_left)) { return false; }

                    // The next content must stay on the line itself, as a flat group's own do
                    auto from{state};
                    from.current_width = next_from;
                    return stays_flat(from, next, content_indent);
                }};

                // Keep a separator flat if the next content fits after it
                const auto separator_stays{[&](bool with_content) {
                    const auto fits_line{[&](doc_id last_doc, command_span rest) {
                        return with_content
                                   ? fits_all(current_width, {content, separator, last_doc}, rest)
                                   : fits_all(current_width, {separator, last_doc}, rest);
                    }};
                    if (fits_line(next, next_rest)) { return true; }
                    if (rest_breaks_either_way(with_content)) { return true; }

                    // A content with a head breaks before it when it fits whole on the next line
                    if (!head) { return false; }
                    if (fits_all(static_cast<u32>(inner), {next}, next_rest)) { return false; }
                    return fits_line(*head, {});
                }};
                const auto continue_after{[&](bool stays) {
                    const auto separator_mode{stays ? layout_mode::FLAT : layout_mode::BREAK};
                    stack.emplace_back<layout_command>(
                        {.doc         = doc,
                         .indent_cols = indent_cols,
                         .mode        = mode,
                         .fill_from   = fill_from + 2,
                         .fill_broken = fill_broken || separator_mode == layout_mode::BREAK});
                    stack.emplace_back(separator,
                                       separator_mode == layout_mode::BREAK ? inner : indent_cols,
                                       separator_mode);
                }};

                // A broken content is printed, so its separator is decided from where it ended
                if (after_content) {
                    continue_after(separator_stays(false));
                    return;
                }

                const auto content_mode{
                    fits_all(current_width, {content}, last ? after_fill : command_span{})
                        ? layout_mode::LOCKED
                        : layout_mode::BREAK};
                if (last) {
                    stack.emplace_back(content, content_indent, content_mode);
                    return;
                }

                if (content_mode == layout_mode::BREAK) {
                    stack.emplace_back<layout_command>({.doc           = doc,
                                                        .indent_cols   = indent_cols,
                                                        .mode          = mode,
                                                        .fill_from     = fill_from,
                                                        .fill_broken   = fill_broken,
                                                        .after_content = true});
                    stack.emplace_back(content, content_indent, content_mode);
                    return;
                }
                continue_after(separator_stays(true));
                stack.emplace_back(content, content_indent, content_mode);
            },
            [&](docs::assigned a) {
                if (mode == layout_mode::LOCKED || fits(current_width + 1, a.value, stack)) {
                    space();
                    stack.emplace_back(a.value, indent_cols, layout_mode::LOCKED);
                    return;
                }

                const auto inner{static_cast<u16>(indent_cols + indent_spaces_)};
                // A chain of calls breaks before each of them where it is, rather than move
                const auto chain{doc_manager_[a.value].as_opt<docs::chain>()};
                if (chain && !a.moves_first &&
                    fits_broken(*chain, current_width + 1, inner, stack)) {
                    space();
                    state.breaker.emplace(doc);
                    stack.emplace_back(chain->broken, indent_cols, layout_mode::FLAT);
                    return;
                }
                if (fits(inner, a.value, stack)) {
                    state.breaker.emplace(doc);
                    break_line(inner);
                    stack.emplace_back(a.value, inner, layout_mode::LOCKED);
                    return;
                }
                if (chain && a.moves_first &&
                    fits_broken(*chain, inner, static_cast<u16>(inner + indent_spaces_), stack)) {
                    state.breaker.emplace(doc);
                    break_line(inner);
                    stack.emplace_back(chain->broken, inner, layout_mode::FLAT);
                    return;
                }

                space();
                stack.emplace_back(a.value, indent_cols, mode);
            },
            [&](const docs::chain& c) {
                const auto inner{static_cast<u16>(indent_cols + indent_spaces_)};
                if (mode == layout_mode::LOCKED || fits(current_width, c.plain, stack)) {
                    stack.emplace_back(c.plain, indent_cols, layout_mode::LOCKED);
                } else if (fits_broken(c, current_width, inner, stack)) {
                    state.breaker.emplace(doc);
                    stack.emplace_back(c.broken, indent_cols, layout_mode::FLAT);
                } else {
                    stack.emplace_back(c.plain, indent_cols, mode);
                }
            },
            [&](docs::hug h) {
                const auto width_left{static_cast<i64>(max_width_) -
                                      static_cast<i64>(current_width)};
                // One with nothing to break needs what follows it to fit, whatever breaks there
                const auto rest_fits{[&] {
                    return measure_line(stack,
                                        {{h.hugged, indent_cols, layout_mode::LOCKED}},
                                        width_left,
                                        line_rule::GREEDY) != line_end::OVERFLOWS;
                }};
                const auto hugged{mode == layout_mode::LOCKED ? stdx::option<bool>{true}
                                                              : hugs(h, indent_cols, width_left)};
                const bool first_line_fits{hugged ? *hugged : rest_fits()};
                stack.emplace_back(first_line_fits ? h.hugged : h.expanded, indent_cols, mode);
                if (first_line_fits && h.head) {
                    stack.emplace_back(*h.head, indent_cols, layout_mode::LOCKED);
                }
            });
    }
}

auto layout_engine::breaks_either_way(const layout_state& state, doc_id doc, u16 indent_cols) const
    -> bool {
    const auto child{doc_manager_[doc].as<docs::group>().child};
    auto       width_left{static_cast<i64>(max_width_) - static_cast<i64>(state.current_width)};
    if (!measure(child, width_left)) { return false; }

    // Every group on a line asks this of those after it, which are decided once for where they are
    stdx::hasher key{static_cast<u64>(doc)};
    key.combine(state.current_width).combine(indent_cols);
    for (const auto& command : state.stack) {
        key.combine(static_cast<u64>(command.doc))
            .combine(command.indent_cols)
            .combine(static_cast<u64>(command.mode))
            .combine(command.fill_from)
            .combine(command.fill_broken)
            .combine(command.after_content);
    }
    const auto at{key.finalize()};
    if (const auto known{decided_.find(at)}; known != decided_.end()) { return known->second; }

    // The line after the group, and where on it the group ends
    std::ostream discard{nullptr};
    const auto   line_after{[&](layout_mode mode) {
        auto simulated{state};
        simulated.simulated  = true;
        simulated.lines      = 0;
        simulated.stop_after = std::numeric_limits<u32>::max();
        simulated.stack.emplace_back(child, indent_cols, mode);
        lay_out(simulated, state.stack.size(), discard, false);
        const auto from{static_cast<i64>(max_width_) - static_cast<i64>(simulated.current_width)};
        simulated.lines      = 0;
        simulated.stop_after = 1;
        simulated.overflows  = from < 0;
        simulated.breaker.reset();
        lay_out(simulated, 0, discard, true);
        return std::pair{std::move(simulated), from};
    }};
    const auto   flat{line_after(layout_mode::LOCKED).first};
    const auto [broken, broken_left]{line_after(layout_mode::BREAK)};

    // One in the other is the same place, as the call an argument's parentheses hug is
    const bool same{flat.breaker == broken.breaker || (flat.breaker && broken.breaker &&
                                                       (holds(*flat.breaker, *broken.breaker) ||
                                                        holds(*broken.breaker, *flat.breaker)))};
    // A line too long as it is stays so unless breaking the group lets the rest of it fit
    const bool either_way{flat.overflows
                              ? measure_line(state.stack, {}, broken_left, line_rule::ANY) ==
                                    line_end::OVERFLOWS
                              : same};
    decided_.emplace(at, either_way);
    return either_way;
}

auto layout_engine::holds(doc_id outer, doc_id inner) const -> bool {
    if (outer == inner) { return true; }
    const auto within{[&](doc_id child) { return holds(child, inner); }};
    return doc_manager_[outer].visit(
        [&](const docs::concat& c) { return std::ranges::any_of(c.children, within); },
        [&](docs::indent i) { return within(i.child); },
        [&](docs::group g) { return within(g.child); },
        [&](docs::align a) { return within(a.child); },
        [&](const docs::fill& f) { return std::ranges::any_of(f.parts, within); },
        [&](docs::assigned a) { return within(a.value); },
        [&](const docs::chain& c) { return within(c.plain); },
        [&](docs::hug h) { return within(h.expanded); },
        [&](const auto&) { return false; });
}

auto layout_engine::stays_flat(const layout_state& state, doc_id child, u16 indent_cols) const
    -> bool {
    auto simulated{state};
    simulated.lines = 0;
    simulated.stack.emplace_back(child, indent_cols, layout_mode::FLAT);
    std::ostream discard{nullptr};
    lay_out(simulated, state.stack.size(), discard, true);
    return simulated.lines == 0;
}

auto layout_engine::fits_broken(const docs::chain&              chain,
                                u32                             current_width,
                                u16                             inner,
                                gsl::span<const layout_command> rest) const noexcept -> bool {
    auto head_left{static_cast<i64>(max_width_) - static_cast<i64>(current_width)};
    if (!measure(chain.head, head_left)) { return false; }
    const auto links{gsl::span{chain.links}};
    return fits(inner, links.back(), rest) &&
           std::ranges::all_of(links.first(links.size() - 1), [&](doc_id link) {
               auto left{static_cast<i64>(max_width_) - static_cast<i64>(inner)};
               return measure(link, left);
           });
}

auto layout_engine::fits(u32                             current_width,
                         doc_id                          doc,
                         gsl::span<const layout_command> rest) const noexcept -> bool {
    return fits_all(current_width, {doc}, rest);
}

auto layout_engine::fits_all(u32                             current_width,
                             std::initializer_list<doc_id>   docs,
                             gsl::span<const layout_command> rest) const noexcept -> bool {
    auto remaining{static_cast<i64>(max_width_) - static_cast<i64>(current_width)};
    if (remaining < 0) { return false; }
    for (const auto doc : docs) {
        if (!measure(doc, remaining)) { return false; }
    }
    // The rest of the line is measured as the printer lays it out
    return measure_line(rest, {}, remaining, line_rule::PRINTED) != line_end::OVERFLOWS;
}

auto layout_engine::overflows_either_way(gsl::span<const layout_command> rest,
                                         i64                             flat_left,
                                         i64 broken_left) const -> bool {
    // The rest stays whole once what is before it breaks
    if (measure_line(rest, {}, broken_left, line_rule::PRINTED) == line_end::ENDS) { return false; }
    // Else one of its own groups breaks, or it's too long whatever breaks
    return measure_line(rest, {}, flat_left, line_rule::GREEDY) != line_end::OVERFLOWS ||
           measure_line(rest, {}, broken_left, line_rule::ANY) == line_end::OVERFLOWS;
}

auto layout_engine::resumed_part(const layout_command& command) const -> stdx::option<usize> {
    if (command.fill_from == 0 && !command.after_content) { return stdx::none; }
    if (!doc_manager_[command.doc].as_opt<docs::fill>()) { return stdx::none; }
    return command.after_content ? command.fill_from + 1 : command.fill_from;
}

auto layout_engine::hugs(const docs::hug& h, u16 indent, i64 width_left) const
    -> stdx::option<bool> {
    if (h.head && !measure(*h.head, width_left)) { return false; }
    const auto stays_whole{[&] {
        // With its comma after it
        auto own_line{static_cast<i64>(max_width_) - indent - indent_spaces_ - 1};
        return h.item && measure(*h.item, own_line);
    }};
    if (h.whole_first && stays_whole()) { return false; }

    const auto from{width_left};
    auto       breaks{measure_until_break(h.hugged, layout_mode::BREAK, width_left)};
    if (breaks == false) {
        // What stays whole on a line of its own isn't broken to be hugged
        if (!h.item || stays_whole()) { return false; }
        width_left = from;
        breaks     = measure_until_break(h.hugged, layout_mode::BREAK, width_left, true);
    }
    return breaks;
}

auto layout_engine::measure_line(gsl::span<const layout_command> base,
                                 std::vector<layout_command>     pending,
                                 i64                             width_left,
                                 line_rule                       rule) const -> line_end {
    u16        indent{0}; // of the command being measured
    const auto push{[&](doc_id doc, layout_mode mode) { pending.emplace_back(doc, indent, mode); }};
    // What a doc leaves pending is measured before the commands under it
    const auto next{[&] {
        if (!pending.empty()) {
            const auto command{pending.back()};
            pending.pop_back();
            return command;
        }
        const auto command{base.back()};
        base = base.first(base.size() - 1);
        return command;
    }};
    // Whether everything from `doc` to the line's end fits flat
    const auto fits_flat{[&](doc_id doc) {
        auto rest{pending};
        rest.emplace_back(doc, 0, layout_mode::FLAT);
        return measure_line(base, std::move(rest), width_left, line_rule::FLAT) !=
               line_end::OVERFLOWS;
    }};
    // Whether a doc can't be flat on any line, as with a hard break or more than a line of text
    const auto never_flat{[&](doc_id doc) {
        auto whole_line{static_cast<i64>(max_width_)};
        return !measure(doc, whole_line);
    }};
    // Whether a group breaks: greedily, when the rest of the line overflows with it flat, and
    // printed, when it's never flat
    const auto group_breaks{[&](doc_id child) {
        if (rule == line_rule::GREEDY || rule == line_rule::ANY) { return !fits_flat(child); }
        return rule == line_rule::PRINTED && never_flat(child);
    }};
    while (!pending.empty() || !base.empty()) {
        const auto command{next()};
        const auto [doc, mode]{std::pair{command.doc, command.mode}};
        indent = command.indent_cols;
        if (const auto start{resumed_part(command)}) {
            const auto& parts{doc_manager_[doc].as_opt<docs::fill>()->parts};
            for (usize i{parts.size()}; i > *start; --i) { push(parts[i - 1], mode); }
            continue;
        }
        const auto done{doc_manager_[doc].visit(
            [&](docs::text t) -> stdx::option<line_end> {
                width_left -= static_cast<i64>(display_width(t.text));
                return width_left < 0 ? stdx::option<line_end>{line_end::OVERFLOWS} : stdx::none;
            },
            [&](const docs::concat& c) -> stdx::option<line_end> {
                for (const auto child : c.children | std::views::reverse) { push(child, mode); }
                return stdx::none;
            },
            [&](docs::indent i) -> stdx::option<line_end> {
                indent = static_cast<u16>(indent + indent_spaces_);
                push(i.child, mode);
                return stdx::none;
            },
            [&](docs::group g) -> stdx::option<line_end> {
                // Starting where the decided group broke, a group that overflows its line breaks
                auto child_mode{g.force_break ? layout_mode::BREAK : mode};
                if (child_mode == layout_mode::FLAT && group_breaks(g.child)) {
                    child_mode = layout_mode::BREAK;
                }
                push(g.child, child_mode);
                return stdx::none;
            },
            [&](docs::line_or_space l) -> stdx::option<line_end> {
                if (mode == layout_mode::BREAK) { return line_end::ENDS; }
                width_left -= static_cast<i64>(l.space_text.size());
                return width_left < 0 ? stdx::option<line_end>{line_end::OVERFLOWS} : stdx::none;
            },
            [&](docs::hard_line) -> stdx::option<line_end> { return line_end::ENDS; },
            [&](docs::soft_line) -> stdx::option<line_end> {
                return mode == layout_mode::BREAK ? stdx::option<line_end>{line_end::ENDS}
                                                  : stdx::none;
            },
            [&](docs::if_break b) -> stdx::option<line_end> {
                push(mode == layout_mode::BREAK ? b.when_broken : b.when_flat, mode);
                return stdx::none;
            },
            [&](docs::align a) -> stdx::option<line_end> {
                push(a.child, mode);
                return stdx::none;
            },
            [&](docs::line_suffix) -> stdx::option<line_end> { return stdx::none; },
            [&](docs::verbatim v) -> stdx::option<line_end> {
                const auto first_line{stdx::string::substr(v.text, 0, v.text.find('\n'))};
                width_left -= static_cast<i64>(display_width(first_line));
                if (width_left < 0) { return line_end::OVERFLOWS; }
                if (first_line.size() != v.text.size()) { return line_end::ENDS; }
                return stdx::none;
            },
            [&](const docs::fill& f) -> stdx::option<line_end> {
                for (const auto part : f.parts | std::views::reverse) { push(part, mode); }
                return stdx::none;
            },
            [&](docs::assigned a) -> stdx::option<line_end> {
                width_left -= 1;
                if (width_left < 0) { return line_end::OVERFLOWS; }
                // A value that can't follow its `=` flat starts the next line, if it's flat there.
                // A lone name or literal never moves, since breaking something before it reads
                // better
                const bool lone{doc_manager_[a.value].as_opt<docs::text>().has_value()};
                const bool decides{rule != line_rule::FLAT && mode != layout_mode::LOCKED};
                if (decides && !fits_flat(a.value)) {
                    const auto                  inner{static_cast<u16>(indent + indent_spaces_)};
                    std::vector<layout_command> rest{base.begin(), base.end()};
                    rest.insert(rest.end(), pending.begin(), pending.end());
                    if ((!lone || rule == line_rule::ANY) && fits(inner, a.value, rest)) {
                        return line_end::MOVES;
                    }

                    // One that breaks before its calls ends this line after its head
                    const auto chain{doc_manager_[a.value].as_opt<docs::chain>()};
                    const auto from{a.moves_first ? u32{inner}
                                                  : static_cast<u32>(max_width_ - width_left)};
                    const auto under{a.moves_first ? static_cast<u16>(inner + indent_spaces_)
                                                   : inner};
                    if (chain && fits_broken(*chain, from, under, rest)) { return line_end::MOVES; }
                }
                push(a.value, mode);
                return stdx::none;
            },
            [&](const docs::chain& c) -> stdx::option<line_end> {
                push(c.plain, mode);
                return stdx::none;
            },
            [&](docs::hug h) -> stdx::option<line_end> {
                // With nothing to break, hugged or not is as long until a greedy list may break
                const bool whole{rule == line_rule::FLAT || mode == layout_mode::LOCKED};
                const bool hugged{whole ||
                                  hugs(h, indent, width_left).value_or(rule == line_rule::PRINTED)};
                push(hugged ? h.hugged : h.expanded, mode);
                if (hugged && h.head) { push(*h.head, layout_mode::FLAT); }
                return stdx::none;
            })};
        if (done) { return *done; }
    }
    return line_end::ENDS;
}

auto layout_engine::measure_until_break(doc_id      doc,
                                        layout_mode mode,
                                        i64&        width_left,
                                        bool        expands) const noexcept -> stdx::option<bool> {
    const auto consumed{[&](i64 width) -> stdx::option<bool> {
        width_left -= width;
        if (width_left < 0) { return false; }
        return stdx::none;
    }};
    return doc_manager_[doc].visit(
        [&](docs::text t) { return consumed(static_cast<i64>(display_width(t.text))); },
        [&](const docs::concat& c) -> stdx::option<bool> {
            for (const auto child : c.children) {
                if (const auto done{measure_until_break(child, mode, width_left, expands)}) {
                    return done;
                }
            }
            return stdx::none;
        },
        [&](docs::indent i) { return measure_until_break(i.child, mode, width_left, expands); },
        [&](docs::group g) {
            return measure_until_break(
                g.child, g.force_break ? layout_mode::BREAK : mode, width_left, expands);
        },
        [&](docs::line_or_space l) -> stdx::option<bool> {
            if (mode == layout_mode::BREAK) { return true; }
            return consumed(static_cast<i64>(l.space_text.size()));
        },
        [&](docs::hard_line) -> stdx::option<bool> { return true; },
        [&](docs::soft_line) -> stdx::option<bool> {
            if (mode == layout_mode::BREAK) { return true; }
            return stdx::none;
        },
        [&](docs::if_break b) {
            return measure_until_break(mode == layout_mode::BREAK ? b.when_broken : b.when_flat,
                                       mode,
                                       width_left,
                                       expands);
        },
        [&](docs::align a) { return measure_until_break(a.child, mode, width_left, expands); },
        [&](docs::line_suffix) -> stdx::option<bool> { return stdx::none; },
        [&](docs::verbatim v) -> stdx::option<bool> {
            const auto first_line{stdx::string::substr(v.text, 0, v.text.find('\n'))};
            if (const auto done{consumed(static_cast<i64>(display_width(first_line)))}) {
                return done;
            }
            if (first_line.size() != v.text.size()) { return true; }
            return stdx::none;
        },
        [&](const docs::fill& f) -> stdx::option<bool> {
            for (const auto part : f.parts) {
                if (const auto done{measure_until_break(part, mode, width_left, expands)}) {
                    return done;
                }
            }
            return stdx::none;
        },
        [&](docs::assigned a) -> stdx::option<bool> {
            if (const auto done{consumed(1)}) { return done; }
            return measure_until_break(a.value, mode, width_left, expands);
        },
        [&](const docs::chain& c) {
            return measure_until_break(c.plain, mode, width_left, expands);
        },
        [&](docs::hug h) -> stdx::option<bool> {
            auto       left{width_left};
            const bool head_fits{!h.head || measure(*h.head, left)};
            const auto hugged{head_fits ? measure_until_break(h.hugged, mode, left)
                                        : stdx::option<bool>{false}};
            // One whose first line is too long is expanded
            if (hugged == false && expands) {
                return measure_until_break(h.expanded, mode, width_left, expands);
            }
            width_left = left;
            return hugged;
        });
}

auto layout_engine::measure(doc_id doc, i64& width_left) const noexcept -> bool {
    if (width_left < 0) { return false; }

    return doc_manager_[doc].visit(
        [&](docs::text t) {
            width_left -= static_cast<i64>(display_width(t.text));
            return width_left >= 0;
        },
        [&](const docs::concat& c) {
            for (const auto child : c.children) {
                if (!measure(child, width_left)) { return false; }
            }
            return true;
        },
        [&](docs::indent i) { return measure(i.child, width_left); },
        [&](docs::group g) { return !g.force_break && measure(g.child, width_left); },
        [&](docs::line_or_space l) {
            width_left -= static_cast<i64>(l.space_text.size());
            return width_left >= 0;
        },
        [&](docs::hard_line) { return false; },
        [&](docs::soft_line) { return true; },
        [&](docs::if_break b) { return measure(b.when_flat, width_left); },
        [&](docs::align a) { return measure(a.child, width_left); },
        [&](docs::line_suffix s) { return measure(s.child, width_left); },
        [&](docs::verbatim v) {
            if (v.text.contains('\n')) { return false; }
            width_left -= static_cast<i64>(display_width(v.text));
            return width_left >= 0;
        },
        [&](const docs::fill& f) {
            return std::ranges::all_of(f.parts,
                                       [&](doc_id part) { return measure(part, width_left); });
        },
        [&](docs::assigned a) {
            width_left -= 1;
            return width_left >= 0 && measure(a.value, width_left);
        },
        [&](const docs::chain& c) { return measure(c.plain, width_left); },
        [&](docs::hug h) {
            return (!h.head || measure(*h.head, width_left)) && measure(h.hugged, width_left);
        });
}

} // namespace ghoti::syntax
