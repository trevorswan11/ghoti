#pragma once

#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <stdx/option.hh>
#include <stdx/types.hh>

namespace ghoti::lsp {

class json;
class json_view;
struct json_member;

// What reading a value as the wrong type, or a missing member with `at`, throws
using json_error = nlohmann::json::exception;

namespace json_detail {

template <typename T>
concept json_type =
    std::same_as<std::remove_cvref_t<T>, json> || std::same_as<std::remove_cvref_t<T>, json_view> ||
    std::same_as<std::remove_cvref_t<T>, json_member> ||
    std::same_as<std::remove_cvref_t<T>, nlohmann::json>;

// What a `json` is built from implicitly: numbers, enumerators, booleans and strings. Arrays and
// objects are built through `json` itself, so a braced list never reaches nlohmann's list
// constructor
template <typename T>
concept json_scalar = !json_type<T> && (std::is_arithmetic_v<std::remove_cvref_t<T>> ||
                                        std::is_enum_v<std::remove_cvref_t<T>> ||
                                        std::convertible_to<T, std::string_view>);

// Only ever named by a deleted constructor of `json`, so neither constructor is defined. It's made
// from one `json` or one object literal, never from a `{"key", value}` pair, so it never competes
// with `json_member`
struct json_braced {
    json_braced(const json& value);
    json_braced(std::initializer_list<json_member> members);
};

// The read operations a `json` and a `json_view` share, over the value `Self::node` returns
template <typename Self> class json_reader {
  public:
    class iterator;
    class item_range;

    [[nodiscard]] auto is_null() const noexcept -> bool { return node().is_null(); }
    [[nodiscard]] auto is_object() const noexcept -> bool { return node().is_object(); }
    [[nodiscard]] auto is_array() const noexcept -> bool { return node().is_array(); }
    [[nodiscard]] auto is_string() const noexcept -> bool { return node().is_string(); }
    [[nodiscard]] auto is_boolean() const noexcept -> bool { return node().is_boolean(); }
    [[nodiscard]] auto is_number() const noexcept -> bool { return node().is_number(); }
    [[nodiscard]] auto is_number_integer() const noexcept -> bool {
        return node().is_number_integer();
    }

    [[nodiscard]] auto size() const noexcept -> usize { return node().size(); }
    [[nodiscard]] auto empty() const noexcept -> bool { return node().empty(); }

    // Throws `nlohmann::json::type_error` when the value isn't a `T`
    template <typename T> [[nodiscard]] auto get() const -> T { return node().template get<T>(); }

    // The member `key`, throwing `nlohmann::json::out_of_range` when there's none
    [[nodiscard]] auto at(std::string_view key) const& -> json_view;
    [[nodiscard]] auto at(usize index) const& -> json_view;

    // The member `key`, or null when there's none or this isn't an object
    [[nodiscard]] auto member(std::string_view key) const& noexcept -> json_view;
    [[nodiscard]] auto operator[](std::string_view key) const& noexcept -> json_view;
    // The element at `index`, or null when there's none or this isn't an array
    [[nodiscard]] auto operator[](usize index) const& noexcept -> json_view;
    [[nodiscard]] auto find(std::string_view key) const& noexcept -> stdx::option<json_view>;
    // The value an RFC 6901 pointer like `/params/contentChanges/0` names, if there is one
    [[nodiscard]] auto at_pointer(std::string_view pointer) const& -> stdx::option<json_view>;
    [[nodiscard]] auto contains(std::string_view key) const noexcept -> bool {
        return node().is_object() && node().contains(key);
    }

    // The member `key` as a `T`, or `fallback` when there's none. A member of another type throws
    template <typename T> [[nodiscard]] auto value(std::string_view key, T fallback) const -> T {
        if (!contains(key)) { return fallback; }
        return node().at(key).template get<T>();
    }

    [[nodiscard]] auto value(std::string_view key, const char* fallback) const -> std::string {
        return value(key, std::string{fallback});
    }

    // An array's elements or an object's member values
    [[nodiscard]] auto begin() const noexcept -> iterator { return iterator{node().cbegin()}; }
    [[nodiscard]] auto end() const noexcept -> iterator { return iterator{node().cend()}; }

    // An object's members as key and value pairs
    [[nodiscard]] auto items() const noexcept -> item_range { return item_range{node()}; }

    // Invalid UTF-8 in a string is replaced rather than thrown on
    [[nodiscard]] auto dump() const -> std::string {
        return node().dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    }

  private:
    [[nodiscard]] auto node() const noexcept -> const nlohmann::json& {
        return static_cast<const Self&>(*this).node();
    }
};

} // namespace json_detail

// A read-only view of a JSON value, cheap to copy. Like a `std::string_view`, it must not outlive
// the `json` it views
class json_view : public json_detail::json_reader<json_view> {
  public:
    // A view of null
    json_view() noexcept;
    explicit json_view(const nlohmann::json& value) noexcept : value_{&value} {}

    json_view(const json_view&) noexcept = default;
    // Lvalues only, so `j["key"] = x` doesn't compile into a write that goes nowhere
    auto operator=(const json_view&) & noexcept -> json_view& = default;

    [[nodiscard]] auto node() const noexcept -> const nlohmann::json& { return *value_; }

  private:
    const nlohmann::json* value_;
};

// A JSON value that can't be brace-initialized from values. `nlohmann::json x{other}` (and
// `auto x{f()}`) wraps `other` in a one-element array; here it doesn't compile, nor do `json x{1}`
// and the triple braces nlohmann reads as an array of one object. Initialize with `=`. The one
// braced form is an object literal, `{{"key", value}, ...}`; arrays are `json::array({...})`
class json : public json_detail::json_reader<json> {
  public:
    json() noexcept = default;
    json(std::nullptr_t) noexcept {}
    json(std::initializer_list<json_member> members);
    // What makes `json x{other}` and `json x{{{"key", value}}}` errors: either one converts to a
    // `json_braced`, which picks this constructor over the copy constructor
    json(std::initializer_list<json_detail::json_braced>) = delete;
    json(json_view view) : value_(view.node()) {}
    explicit json(nlohmann::json value) noexcept : value_(std::move(value)) {}

    template <json_detail::json_scalar T> json(T&& value) : value_(std::forward<T>(value)) {}

    [[nodiscard]] static auto object() -> json { return json(nlohmann::json::object()); }
    [[nodiscard]] static auto array() -> json { return json(nlohmann::json::array()); }
    [[nodiscard]] static auto array(std::initializer_list<json> elements) -> json;
    [[nodiscard]] static auto array(std::vector<json> elements) -> json;

    // None when `text` isn't JSON
    [[nodiscard]] static auto parse(std::string_view text) -> stdx::option<json>;

    using json_reader::at;
    using json_reader::at_pointer;
    using json_reader::find;
    using json_reader::member;
    using json_reader::operator[];

    // A view of a temporary would dangle, so only a `json` that outlives the view is read through
    auto at(std::string_view) const&& -> json_view                       = delete;
    auto at(usize) const&& -> json_view                                  = delete;
    auto member(std::string_view) const&& -> json_view                   = delete;
    auto operator[](std::string_view) const&& -> json_view               = delete;
    auto operator[](usize) const&& -> json_view                          = delete;
    auto find(std::string_view) const&& -> stdx::option<json_view>       = delete;
    auto at_pointer(std::string_view) const&& -> stdx::option<json_view> = delete;

    [[nodiscard]] auto view() const& noexcept -> json_view { return json_view{value_}; }
    auto               view() const&& -> json_view = delete;
                       operator json_view() const& noexcept { return view(); }
    [[nodiscard]] auto node() const noexcept -> const nlohmann::json& { return value_; }

    // Sets the member `key`, making null an object first
    auto set(std::string_view key, json value) -> json&;
    // Appends to an array, making null an array first
    auto push_back(json value) -> void;
    auto erase(std::string_view key) -> void;
    // Replaces or creates the value `pointer` names
    auto set_at(std::string_view pointer, json value) -> void;
    // Removes the member or element `pointer` names, if there is one
    auto erase_at(std::string_view pointer) -> void;

  private:
    nlohmann::json value_;
};

// One `key: value` of an object literal
struct json_member {
    std::string_view key;
    json             value;
};

[[nodiscard]] auto operator==(json_view lhs, json_view rhs) noexcept -> bool;

template <json_detail::json_scalar T>
[[nodiscard]] auto operator==(json_view lhs, const T& rhs) -> bool {
    return lhs.node() == nlohmann::json(rhs);
}

template <typename Self> class json_detail::json_reader<Self>::iterator {
  public:
    using value_type        = json_view;
    using difference_type   = std::ptrdiff_t;
    using iterator_category = std::forward_iterator_tag;

    iterator() = default;
    explicit iterator(nlohmann::json::const_iterator it) : it_{std::move(it)} {}

    auto operator*() const -> json_view { return json_view{*it_}; }
    auto operator++() -> iterator& {
        ++it_;
        return *this;
    }
    auto operator++(int) -> iterator {
        auto copy{*this};
        ++it_;
        return copy;
    }
    auto operator==(const iterator& other) const -> bool { return it_ == other.it_; }

    // The member's key, when iterating an object
    [[nodiscard]] auto key() const -> std::string_view { return it_.key(); }

  private:
    nlohmann::json::const_iterator it_;
};

template <typename Self> class json_detail::json_reader<Self>::item_range {
  public:
    class item_iterator {
      public:
        using value_type      = std::pair<std::string_view, json_view>;
        using difference_type = std::ptrdiff_t;

        item_iterator() = default;
        explicit item_iterator(nlohmann::json::const_iterator it) : it_{std::move(it)} {}

        auto operator*() const -> value_type { return {it_.key(), json_view{it_.value()}}; }
        auto operator++() -> item_iterator& {
            ++it_;
            return *this;
        }
        auto operator++(int) -> item_iterator {
            auto copy{*this};
            ++it_;
            return copy;
        }
        auto operator==(const item_iterator& other) const -> bool { return it_ == other.it_; }

      private:
        nlohmann::json::const_iterator it_;
    };

    explicit item_range(const nlohmann::json& value) noexcept : value_{&value} {}

    [[nodiscard]] auto begin() const -> item_iterator {
        return item_iterator{value_->is_object() ? value_->cbegin() : value_->cend()};
    }
    [[nodiscard]] auto end() const -> item_iterator { return item_iterator{value_->cend()}; }

  private:
    const nlohmann::json* value_;
};

namespace json_detail {

// The null every missing member views
[[nodiscard]] auto null_json() noexcept -> const nlohmann::json&;

template <typename Self> auto json_reader<Self>::at(std::string_view key) const& -> json_view {
    return json_view{node().at(key)};
}

template <typename Self> auto json_reader<Self>::at(usize index) const& -> json_view {
    return json_view{node().at(index)};
}

template <typename Self>
auto json_reader<Self>::member(std::string_view key) const& noexcept -> json_view {
    return find(key).value_or(json_view{});
}

template <typename Self>
auto json_reader<Self>::operator[](std::string_view key) const& noexcept -> json_view {
    return member(key);
}

template <typename Self>
auto json_reader<Self>::operator[](usize index) const& noexcept -> json_view {
    if (!node().is_array() || index >= node().size()) { return json_view{}; }
    return json_view{node()[index]};
}

template <typename Self>
auto json_reader<Self>::at_pointer(std::string_view pointer) const& -> stdx::option<json_view> {
    const nlohmann::json::json_pointer at{std::string{pointer}};
    if (!node().contains(at)) { return stdx::none; }
    return json_view{node().at(at)};
}

template <typename Self>
auto json_reader<Self>::find(std::string_view key) const& noexcept -> stdx::option<json_view> {
    if (!node().is_object()) { return stdx::none; }
    const auto it{node().find(key)};
    if (it == node().end()) { return stdx::none; }
    return json_view{*it};
}

} // namespace json_detail

} // namespace ghoti::lsp
