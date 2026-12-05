#include "driver/cmd/lsp/json.hh"

#include <initializer_list>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "support/string_utils.hh"

namespace ghoti::lsp {

auto json_detail::null_json() noexcept -> const nlohmann::json& {
    static const nlohmann::json null;
    return null;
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
    value_[std::string{key}] = std::move(value.value_);
    return *this;
}

auto json::push_back(json value) -> void { value_.push_back(std::move(value.value_)); }

auto json::erase(std::string_view key) -> void {
    if (value_.is_object()) { value_.erase(std::string{key}); }
}

auto json::set_at(std::string_view pointer, json value) -> void {
    value_[nlohmann::json::json_pointer{std::string{pointer}}] = std::move(value.value_);
}

auto json::erase_at(std::string_view pointer) -> void {
    const nlohmann::json::json_pointer at{std::string{pointer}};
    if (at.empty() || !value_.contains(at)) { return; }
    auto&       parent{value_.at(at.parent_pointer())};
    const auto& last{at.back()};
    if (parent.is_object()) {
        parent.erase(last);
    } else if (parent.is_array()) {
        if (const auto idx{string_utils::parse_int<usize>(last)}) { parent.erase(*idx); }
    }
}

auto operator==(json_view lhs, json_view rhs) noexcept -> bool { return lhs.node() == rhs.node(); }

} // namespace ghoti::lsp
