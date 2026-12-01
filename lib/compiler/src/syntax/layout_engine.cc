#include "compiler/syntax/layout_engine.hh"

#include <algorithm>
#include <initializer_list>
#include <ostream>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/string.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>

#include "compiler/syntax/doc.hh"
#include "support/unicode.hh"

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
    };

    const auto space = [&] {
        flush_indent();
        fmt::print(os, " ");
        ++current_width;
    };

    while (stack.size() > until) {
        auto [doc, indent_cols, mode, fill_from, fill_broken, after_content]{stack.back()};
        stack.pop_back();

        doc_manager_[doc].visit(
            [&](docs::text t) {
                flush_indent();
                fmt::print(os, "{}", t.text);
                current_width += static_cast<u32>(display_width(t.text));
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
                // True if `g.child` fits alone and `stack` breaks before overflow even if broken
                const auto fits_once_broken{[&] {
                    auto width_left{static_cast<i64>(max_width_) - static_cast<i64>(current_width)};
                    if (!lookahead || !measure(g.child, width_left)) { return false; }
                    const auto flat_end{static_cast<i64>(max_width_) - width_left};
                    const auto broken{static_cast<i64>(broken_end(state, g.child, indent_cols))};
                    return fits_all(current_width, {g.child}, stack, broken - flat_end);
                }};
                // Trailing commas on forced-break successors lock in `fits_once_broken` on pass 2
                const bool flat{!g.force_break &&
                                (fits(current_width, g.child, stack) || fits_once_broken())};
                stack.emplace_back(
                    g.child, indent_cols, flat ? layout_mode::FLAT : layout_mode::BREAK);
            },
            [&](docs::line_or_space l) {
                if (mode == layout_mode::FLAT) {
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
            [&](docs::line_suffix s) { stack.emplace_back(s.child, indent_cols, mode); },
            [&](docs::verbatim v) {
                // The source lines carry their own indent
                pending_cols = 0;
                for (usize i{0}; const auto line : v.text | std::views::split('\n')) {
                    if (i++ != 0) { fmt::print(os, "\n"); }
                    std::string_view text{line.begin(), line.end()};
                    if (text.ends_with('\r')) { text.remove_suffix(1); }
                    fmt::print(os, "{}", text);
                    current_width = static_cast<u32>(display_width(text));
                }
            },
            [&](const docs::fill& f) {
                if (mode == layout_mode::FLAT) {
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

                // Keep a separator flat if the next content fits after it
                const auto separator_stays{[&](bool with_content) {
                    const auto fits_line{[&](doc_id last_doc, command_span rest) {
                        return with_content
                                   ? fits_all(current_width, {content, separator, last_doc}, rest)
                                   : fits_all(current_width, {separator, last_doc}, rest);
                    }};
                    if (fits_line(next, next_rest)) { return true; }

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
                        ? layout_mode::FLAT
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
                if (fits(current_width + 1, a.value, stack)) {
                    space();
                    stack.emplace_back(a.value, indent_cols, layout_mode::FLAT);
                    return;
                }

                const auto inner{static_cast<u16>(indent_cols + indent_spaces_)};
                if (fits(inner, a.value, stack)) {
                    break_line(inner);
                    stack.emplace_back(a.value, inner, layout_mode::FLAT);
                    return;
                }

                space();
                stack.emplace_back(a.value, indent_cols, mode);
            },
            [&](docs::hug h) {
                // Hugging needs its first line to fit
                auto width_left{static_cast<i64>(max_width_) - static_cast<i64>(current_width)};
                const bool first_line_fits{
                    measure_until_break(h.hugged, layout_mode::BREAK, width_left).value_or(true)};
                stack.emplace_back(first_line_fits ? h.hugged : h.expanded, indent_cols, mode);
            });
    }
}

auto layout_engine::broken_end(const layout_state& state, doc_id child, u16 indent_cols) const
    -> u32 {
    auto simulated{state};
    simulated.stack.emplace_back(child, indent_cols, layout_mode::BREAK);
    std::ostream discard{nullptr};
    lay_out(simulated, state.stack.size(), discard, false);
    return simulated.current_width;
}

auto layout_engine::fits(u32                             current_width,
                         doc_id                          doc,
                         gsl::span<const layout_command> rest) const noexcept -> bool {
    return fits_all(current_width, {doc}, rest);
}

auto layout_engine::fits_all(u32                             current_width,
                             std::initializer_list<doc_id>   docs,
                             gsl::span<const layout_command> rest,
                             stdx::option<i64>               shift) const noexcept -> bool {
    auto remaining{static_cast<i64>(max_width_) - static_cast<i64>(current_width)};
    if (remaining < 0) { return false; }
    for (const auto doc : docs) {
        if (!measure(doc, remaining)) { return false; }
    }
    if (shift) { return measure_line({rest.begin(), rest.end()}, remaining, *shift); }
    for (const auto& command : rest | std::views::reverse) {
        // A fill partway through goes on from the part it stopped at
        if (const auto start{resumed_part(command)}) {
            const auto& parts{doc_manager_[command.doc].as_opt<docs::fill>()->parts};
            for (usize i{*start}; i < parts.size(); ++i) {
                if (const auto done{measure_until_break(parts[i], command.mode, remaining)}) {
                    return *done;
                }
            }
            continue;
        }
        if (const auto done{measure_until_break(command.doc, command.mode, remaining)}) {
            return *done;
        }
    }
    return true;
}

auto layout_engine::resumed_part(const layout_command& command) const -> stdx::option<usize> {
    if (command.fill_from == 0 && !command.after_content) { return stdx::none; }
    if (!doc_manager_[command.doc].as_opt<docs::fill>()) { return stdx::none; }
    return command.after_content ? command.fill_from + 1 : command.fill_from;
}

auto layout_engine::measure_line(std::vector<layout_command> pending,
                                 i64                         width_left,
                                 stdx::option<i64>           shift) const -> bool {
    const auto push{[&](doc_id doc, layout_mode mode) { pending.emplace_back(doc, 0, mode); }};
    while (!pending.empty()) {
        const auto command{pending.back()};
        const auto [doc, mode]{std::pair{command.doc, command.mode}};
        pending.pop_back();
        if (const auto start{resumed_part(command)}) {
            const auto& parts{doc_manager_[doc].as_opt<docs::fill>()->parts};
            for (usize i{parts.size()}; i > *start; --i) { push(parts[i - 1], mode); }
            continue;
        }
        const auto done{doc_manager_[doc].visit(
            [&](docs::text t) -> stdx::option<bool> {
                width_left -= static_cast<i64>(display_width(t.text));
                return width_left < 0 ? stdx::option<bool>{false} : stdx::none;
            },
            [&](const docs::concat& c) -> stdx::option<bool> {
                for (const auto child : c.children | std::views::reverse) { push(child, mode); }
                return stdx::none;
            },
            [&](docs::indent i) -> stdx::option<bool> {
                push(i.child, mode);
                return stdx::none;
            },
            [&](docs::group g) -> stdx::option<bool> {
                // Starting where the decided group broke, a group that overflows its line breaks
                auto child_mode{g.force_break ? layout_mode::BREAK : mode};
                if (shift && child_mode == layout_mode::FLAT) {
                    auto doomed{pending};
                    doomed.emplace_back(g.child, 0, layout_mode::FLAT);
                    if (!measure_line(std::move(doomed), width_left - *shift, stdx::none)) {
                        child_mode = layout_mode::BREAK;
                    }
                }
                push(g.child, child_mode);
                return stdx::none;
            },
            [&](docs::line_or_space l) -> stdx::option<bool> {
                if (mode == layout_mode::BREAK) { return true; }
                width_left -= static_cast<i64>(l.space_text.size());
                return width_left < 0 ? stdx::option<bool>{false} : stdx::none;
            },
            [&](docs::hard_line) -> stdx::option<bool> { return true; },
            [&](docs::soft_line) -> stdx::option<bool> {
                return mode == layout_mode::BREAK ? stdx::option<bool>{true} : stdx::none;
            },
            [&](docs::if_break b) -> stdx::option<bool> {
                push(mode == layout_mode::BREAK ? b.when_broken : b.when_flat, mode);
                return stdx::none;
            },
            [&](docs::align a) -> stdx::option<bool> {
                push(a.child, mode);
                return stdx::none;
            },
            [&](docs::line_suffix) -> stdx::option<bool> { return stdx::none; },
            [&](docs::verbatim v) -> stdx::option<bool> {
                const auto first_line{stdx::string::substr(v.text, 0, v.text.find('\n'))};
                width_left -= static_cast<i64>(display_width(first_line));
                if (width_left < 0) { return false; }
                if (first_line.size() != v.text.size()) { return true; }
                return stdx::none;
            },
            [&](const docs::fill& f) -> stdx::option<bool> {
                for (const auto part : f.parts | std::views::reverse) { push(part, mode); }
                return stdx::none;
            },
            [&](docs::assigned a) -> stdx::option<bool> {
                width_left -= 1;
                if (width_left < 0) { return false; }
                push(a.value, mode);
                return stdx::none;
            },
            [&](docs::hug h) -> stdx::option<bool> {
                push(h.hugged, mode);
                return stdx::none;
            })};
        if (done) { return *done; }
    }
    return true;
}

auto layout_engine::measure_until_break(doc_id      doc,
                                        layout_mode mode,
                                        i64& width_left) const noexcept -> stdx::option<bool> {
    const auto consumed{[&](i64 width) -> stdx::option<bool> {
        width_left -= width;
        if (width_left < 0) { return false; }
        return stdx::none;
    }};
    return doc_manager_[doc].visit(
        [&](docs::text t) { return consumed(static_cast<i64>(display_width(t.text))); },
        [&](const docs::concat& c) -> stdx::option<bool> {
            for (auto child : c.children) {
                if (const auto done{measure_until_break(child, mode, width_left)}) { return done; }
            }
            return stdx::none;
        },
        [&](docs::indent i) { return measure_until_break(i.child, mode, width_left); },
        [&](docs::group g) {
            return measure_until_break(
                g.child, g.force_break ? layout_mode::BREAK : mode, width_left);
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
            return measure_until_break(
                mode == layout_mode::BREAK ? b.when_broken : b.when_flat, mode, width_left);
        },
        [&](docs::align a) { return measure_until_break(a.child, mode, width_left); },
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
            for (auto part : f.parts) {
                if (const auto done{measure_until_break(part, mode, width_left)}) { return done; }
            }
            return stdx::none;
        },
        [&](docs::assigned a) -> stdx::option<bool> {
            if (const auto done{consumed(1)}) { return done; }
            return measure_until_break(a.value, mode, width_left);
        },
        [&](docs::hug h) { return measure_until_break(h.hugged, mode, width_left); });
}

auto layout_engine::measure(doc_id doc, i64& width_left) const noexcept -> bool {
    if (width_left < 0) { return false; }

    return doc_manager_[doc].visit(
        [&](docs::text t) {
            width_left -= static_cast<i64>(display_width(t.text));
            return width_left >= 0;
        },
        [&](const docs::concat& c) {
            for (auto child : c.children) {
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
        [&](docs::hug h) { return measure(h.hugged, width_left); });
}

} // namespace ghoti::syntax
