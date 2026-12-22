#include "target/asm.hh"

#include <algorithm>
#include <cctype>
#include <string_view>

#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::target {

// LLVM's `ConstraintInfo::Parse` with nothing before it, rejecting a `^x` or `@2x` LLVM reads past
auto parse_asm_constraint(std::string_view text) -> stdx::option<asm_constraint_kind> {
    if (text.empty() || text.contains(',')) { return stdx::none; }

    usize      at{0};
    const auto more{[&] { return at < text.size(); }};
    auto       kind{asm_constraint_kind::INPUT};
    if (text[at] == '~') {
        kind = asm_constraint_kind::CLOBBER;
        ++at;
        // A register's `{` must follow a clobber's `~` at once
        if (more() && text[at] != '{') { return stdx::none; }
    } else if (text[at] == '=') {
        kind = asm_constraint_kind::OUTPUT;
        ++at;
    } else if (text[at] == '!') {
        kind = asm_constraint_kind::LABEL;
        ++at;
    }
    if (more() && text[at] == '*') { ++at; }
    if (!more()) { return stdx::none; }

    // `&` early-clobbers an output and `%` lets an operand commute, each once
    bool early_clobber{false};
    bool commutative{false};
    for (bool modifying{true}; modifying;) {
        switch (text[at]) {
        case '&':
            if (kind != asm_constraint_kind::OUTPUT || early_clobber) { return stdx::none; }
            early_clobber = true;
            break;
        case '%':
            if (kind == asm_constraint_kind::CLOBBER || commutative) { return stdx::none; }
            commutative = true;
            break;
        case '#':
        case '*': return stdx::none;
        default:  modifying = false; continue;
        }
        ++at;
        if (!more()) { return stdx::none; }
    }

    while (more()) {
        const auto c{text[at]};
        if (c == '{') {
            const auto end{text.find('}', at + 1)};
            if (end == std::string_view::npos) { return stdx::none; }
            at = end + 1;
        } else if (std::isdigit(static_cast<unsigned char>(c)) != 0) {
            // A matching constraint names an earlier output, and a lone constraint has none
            return stdx::none;
        } else if (c == '^') {
            if (text.size() - at < 3) { return stdx::none; }
            at += 3;
        } else if (c == '@') {
            const auto n{at + 1 < text.size() ? text[at + 1] - '0' : 0};
            if (n <= 0 || n > 9 || text.size() - (at + 2) < static_cast<usize>(n)) {
                return stdx::none;
            }
            at += 2 + static_cast<usize>(n);
        } else {
            // A single letter, or `|` between alternatives
            ++at;
        }
    }
    return kind;
}

} // namespace ghoti::target
