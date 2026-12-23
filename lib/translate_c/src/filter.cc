#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/types.hh>

#include "translate_c/model.hh"

namespace ghoti::translate_c {

namespace {

// Whether `name` is `pattern`, whose `*` is any run of characters and `?` any one
[[nodiscard]] auto matches(std::string_view pattern, std::string_view name) -> bool {
    usize p{0};
    usize n{0};
    usize star{std::string_view::npos};
    usize resume{0};
    while (n < name.size()) {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == name[n])) {
            ++p;
            ++n;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star   = p++;
            resume = n;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            n = ++resume;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') { ++p; }
    return p == pattern.size();
}

[[nodiscard]] auto any_matches(const std::vector<std::string>& patterns, std::string_view name)
    -> bool {
    return std::ranges::any_of(patterns,
                               [&](const auto& pattern) { return matches(pattern, name); });
}

} // namespace

auto filter(module_t&                       translated,
            const std::vector<std::string>& allow,
            const std::vector<std::string>& block) -> void {
    if (allow.empty() && block.empty()) { return; }
    const auto wanted{[&](const std::string& name, const std::string& c_name) {
        const bool allowed{allow.empty() || any_matches(allow, name) || any_matches(allow, c_name)};
        return allowed && !any_matches(block, name) && !any_matches(block, c_name);
    }};

    ankerl::unordered_dense::map<std::string_view, usize> by_name;
    for (usize i{0}; i < translated.declarations.size(); ++i) {
        by_name.try_emplace(translated.declarations[i].name, i);
    }

    // A kept declaration keeps every one its types name, wherever it was declared
    std::vector<bool>  kept(translated.declarations.size(), false);
    std::vector<usize> pending;
    for (usize i{0}; i < translated.declarations.size(); ++i) {
        const auto& decl{translated.declarations[i]};
        if (wanted(decl.name, decl.c_name)) { pending.emplace_back(i); }
    }
    while (!pending.empty()) {
        const auto at{pending.back()};
        pending.pop_back();
        if (kept[at]) { continue; }
        kept[at] = true;
        for (const auto& used : translated.declarations[at].uses) {
            if (const auto found{by_name.find(used)}; found != by_name.end()) {
                pending.emplace_back(found->second);
            }
        }
    }

    std::vector<declaration> declarations;
    for (usize i{0}; i < translated.declarations.size(); ++i) {
        if (kept[i]) { declarations.emplace_back(std::move(translated.declarations[i])); }
    }
    translated.declarations = std::move(declarations);
    std::erase_if(translated.skipped,
                  [&](const skipped& item) { return !wanted(item.c_name, item.c_name); });
}

} // namespace ghoti::translate_c
