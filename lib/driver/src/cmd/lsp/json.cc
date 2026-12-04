#include "driver/cmd/lsp/json.hh"

#include <charconv>
#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gsl/span>
#include <nlohmann/json.hpp>
#include <stdx/assert.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/string_utils.hh"

namespace ghoti::lsp {

namespace {

// The reference tokens of an RFC 6901 pointer, unescaped, or none when it's malformed
auto parse_pointer(std::string_view pointer) -> stdx::option<std::vector<std::string>> {
    std::vector<std::string> tokens;
    if (pointer.empty()) { return tokens; }
    if (pointer.front() != '/') { return stdx::none; }

    for (usize i{1}; i <= pointer.size(); ++i) {
        if (i == 1 || pointer[i - 1] == '/') { tokens.emplace_back(); }
        if (i == pointer.size()) { break; }
        const auto c{pointer[i]};
        if (c == '/') { continue; }
        if (c != '~') {
            tokens.back() += c;
            continue;
        }
        if (i + 1 == pointer.size() || (pointer[i + 1] != '0' && pointer[i + 1] != '1')) {
            return stdx::none;
        }
        tokens.back() += pointer[++i] == '0' ? '~' : '/';
    }
    return tokens;
}

// The element an array index token names, which is digits with no leading zero
auto array_index(std::string_view token) -> stdx::option<usize> {
    if (token.empty() || (token.size() > 1 && token.front() == '0')) { return stdx::none; }
    usize      index{};
    const auto res{std::from_chars(token.data(), token.data() + token.size(), index)};
    if (res.ec != std::errc{} || res.ptr != token.data() + token.size()) { return stdx::none; }
    return index;
}

// Every token but the last, which lead to the value the last one is a member or element of
auto parent_tokens(const std::vector<std::string>& tokens) -> gsl::span<const std::string> {
    return gsl::span<const std::string>{tokens}.first(tokens.size() - 1);
}

// The value `tokens` lead to from `value`, if each one names a member or element
template <typename Json>
auto walk(Json& value, gsl::span<const std::string> tokens) -> stdx::option<Json&> {
    Json* at{&value};
    for (const auto& token : tokens) {
        if (at->is_object()) {
            const auto it{at->find(token)};
            if (it == at->end()) { return stdx::none; }
            at = &*it;
        } else if (const auto index{array_index(token)};
                   at->is_array() && index && *index < at->size()) {
            at = &(*at)[*index];
        } else {
            return stdx::none;
        }
    }
    return *at;
}

} // namespace

auto json_detail::null_json() noexcept -> const nlohmann::json& {
    static const nlohmann::json null;
    return null;
}

auto json_detail::find_pointer(const nlohmann::json& value, std::string_view pointer)
    -> stdx::option<const nlohmann::json&> {
    const auto tokens{parse_pointer(pointer)};
    if (!tokens) { return stdx::none; }
    return walk(value, *tokens);
}

json_view::json_view() noexcept : value_{&json_detail::null_json()} {}

json::json(std::initializer_list<json_member> members) : value_(nlohmann::json::object()) {
    for (const auto& entry : members) { value_[std::string{entry.key}] = entry.value.value_; }
}

auto json::array(std::initializer_list<json> elements) -> json {
    auto out = nlohmann::json::array();
    for (const auto& element : elements) { out.push_back(element.value_); }
    return json(std::move(out));
}

auto json::array(std::vector<json> elements) -> json {
    auto out = nlohmann::json::array();
    for (auto& element : elements) { out.push_back(std::move(element.value_)); }
    return json(std::move(out));
}

auto json::parse(std::string_view text) -> stdx::option<json> {
    auto parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded()) { return stdx::none; }
    return json(std::move(parsed));
}

auto json::set(std::string_view key, json value) -> json& {
    ASSERT(value_.is_null() || value_.is_object(), "Only an object or null has members to set");
    value_[std::string{key}] = std::move(value.value_);
    return *this;
}

auto json::push_back(json value) -> void {
    ASSERT(value_.is_null() || value_.is_array(), "Only an array or null is appended to");
    value_.push_back(std::move(value.value_));
}

auto json::erase(std::string_view key) -> void {
    if (value_.is_object()) { value_.erase(std::string{key}); }
}

auto json::set_at(std::string_view pointer, json value) -> bool {
    const auto tokens{parse_pointer(pointer)};
    if (!tokens) { return false; }
    if (tokens->empty()) {
        value_ = std::move(value.value_);
        return true;
    }

    // Values are only created once the walk has left what's already there, after which it can't
    // fail, so a failure changes nothing
    auto* at{&value_};
    for (const auto& token : parent_tokens(*tokens)) {
        if (at->is_null()) { *at = nlohmann::json::object(); }
        if (at->is_object()) {
            at = &(*at)[token];
        } else if (const auto index{array_index(token)};
                   at->is_array() && index && *index < at->size()) {
            at = &(*at)[*index];
        } else {
            return false;
        }
    }

    const auto& last{tokens->back()};
    if (at->is_null() || at->is_object()) {
        (*at)[last] = std::move(value.value_);
        return true;
    }
    if (!at->is_array()) { return false; }

    // `-` names the element past the end, as does the array's length
    const auto index{last == "-" ? stdx::option<usize>{at->size()} : array_index(last)};
    if (!index || *index > at->size()) { return false; }
    if (*index == at->size()) {
        at->push_back(std::move(value.value_));
    } else {
        (*at)[*index] = std::move(value.value_);
    }
    return true;
}

auto json::erase_at(std::string_view pointer) -> bool {
    const auto tokens{parse_pointer(pointer)};
    if (!tokens || tokens->empty()) { return false; }
    const auto parent{walk(value_, parent_tokens(*tokens))};
    if (!parent) { return false; }

    const auto& last{tokens->back()};
    if (parent->is_object()) { return parent->erase(last) != 0; }
    const auto index{array_index(last)};
    if (!parent->is_array() || !index || *index >= parent->size()) { return false; }
    parent->erase(*index);
    return true;
}

auto operator==(json_view lhs, json_view rhs) noexcept -> bool { return lhs.node() == rhs.node(); }

} // namespace ghoti::lsp
