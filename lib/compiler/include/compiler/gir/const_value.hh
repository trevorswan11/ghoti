#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "compiler/ast/id.hh"
#include "compiler/gir/instruction.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/numbers.hh"
#include "compiler/types/type.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"

namespace ghoti {

namespace sema { struct context; } // namespace sema
namespace mod { struct module_t; } // namespace mod
namespace ip { class pool; }       // namespace ip

namespace gir {

class const_value;

struct poison_val {
    [[nodiscard]] constexpr auto operator==(const poison_val&) const noexcept -> bool = default;
};

struct const_array {
    std::vector<const_value> elements;
    [[nodiscard]] auto       operator==(const const_array& other) const noexcept -> bool;
};

struct const_struct {
    using fields_map_t = ankerl::unordered_dense::
        map<std::string, const_value, stdx::string_transparent_hash, stdx::string_transparent_eq>;

    fields_map_t       fields;
    [[nodiscard]] auto get_field_opt(std::string_view name) const noexcept
        -> stdx::option<const const_value&>;
    [[nodiscard]] auto operator==(const const_struct& other) const noexcept -> bool;
};

struct const_enum {
    std::string        name;
    big_int            value{};
    [[nodiscard]] auto operator==(const const_enum&) const noexcept -> bool = default;
};

struct const_union {
    std::string              active_field;
    std::vector<const_value> payload;
    [[nodiscard]] auto       operator==(const const_union& other) const noexcept -> bool;
};

struct const_closure {
    ast::node_id                 fn_node;
    stdx::option<mod::module_t&> module{};
    const_struct                 captures;
    [[nodiscard]] auto           operator==(const const_closure& other) const noexcept -> bool;
};

struct const_addr {
    std::string symbol;
    // The pointee's own folded value, when known at compile time. Empty when `symbol` alone
    // identifies the address, or when the pointee's value genuinely isn't const-known.
    std::vector<const_value> pointee;
    // Field and element indices to a part of what `symbol` holds, and a slice's length from there
    std::vector<u64>   path{};
    stdx::option<u64>  len{};
    [[nodiscard]] auto operator==(const const_addr& other) const noexcept -> bool;
};

// One step from a compile-time place into a part of it
struct ref_step {
    enum class kind : u8 {
        FIELD,   // a struct field
        PAYLOAD, // a union's payload, as variant `name`
        INDEX,   // an array element
    };

    kind               step{kind::FIELD};
    std::string        name;
    usize              index{0};
    [[nodiscard]] auto operator==(const ref_step&) const noexcept -> bool = default;
};

// A reference or pointer to a binding of a compile-time call frame, or to a part of one. Frames
// are identified by a unique id, so a reference that outlives its frame is detected, not followed
struct const_ref {
    // The elements `[lo, lo + len)` of the array place a slice views
    struct window_t {
        usize              lo{0};
        usize              len{0};
        [[nodiscard]] auto operator==(const window_t&) const noexcept -> bool = default;
    };

    u64                    frame{0};
    std::string            binding;
    std::vector<ref_step>  path;
    stdx::option<window_t> window{};
    [[nodiscard]] auto     operator==(const const_ref&) const noexcept -> bool = default;
};

struct const_dyn_fat_ptr {
    std::string        data_symbol;
    std::string        vtable_symbol;
    [[nodiscard]] auto operator==(const const_dyn_fat_ptr&) const noexcept -> bool = default;
};

class const_value {
  public:
    using data_t = stdx::variant<i64,
                                 u64,
                                 i128,
                                 u128,
                                 big_int, // only an integer no 128-bit arm holds
                                 f128,
                                 bool,
                                 std::string,
                                 stdx::option<types::type&>,
                                 const_array,
                                 const_struct,
                                 const_enum,
                                 const_union,
                                 const_closure,
                                 const_addr,
                                 const_ref,
                                 const_dyn_fat_ptr,
                                 void_val,
                                 undefined_val,
                                 nullptr_val,
                                 poison_val>;

  public:
    constexpr const_value() noexcept = default;
    constexpr explicit const_value(types::type& t) noexcept
        : data_{stdx::option<types::type&>{t}}, type_{t} {}
    // A float payload is rounded into its type's format, so folding sees what runtime would
    constexpr explicit const_value(data_t val, stdx::option<types::type&> t = stdx::none)
        : data_{std::move(val)}, type_{t} {
        if !consteval { fit_float_payload(); }
    }

    template <typename T> [[nodiscard]] constexpr auto is() const noexcept -> bool {
        return data_.is<T>();
    }

    template <typename T, typename Self>
    [[nodiscard]] constexpr auto as(this Self&& self) noexcept -> decltype(auto) {
        return std::forward<Self>(self).data_.template as<T>();
    }

    template <typename T>
    [[nodiscard]] constexpr auto as_opt(this auto& self) noexcept -> decltype(auto) {
        return self.data_.template as_opt<T>();
    }

    [[nodiscard]] constexpr auto is_poison() const noexcept -> bool { return is<poison_val>(); }

    // Signed view of any integer-like arm, widened to the 128-bit comptime domain
    [[nodiscard]] constexpr auto as_int_opt() const noexcept -> stdx::option<i128> {
        if (is<i64>()) { return as<i64>(); }
        if (is<u64>()) { return static_cast<i128>(as<u64>()); }
        if (is<i128>()) { return as<i128>(); }
        if (is<u128>()) { return static_cast<i128>(as<u128>()); }
        if (is<const_enum>()) { return as<const_enum>().value.to_i128(); }
        return stdx::none;
    }

    // The exact integer any integer arm holds, however wide
    [[nodiscard]] auto as_big_int_opt() const -> stdx::option<big_int> {
        if (const auto b{as_opt<big_int>()}) { return *b; }
        if (const auto u{as_uint_opt()}; u && !is<const_enum>()) { return big_int{*u}; }
        if (const auto i{as_int_opt()}; i && !is<const_enum>()) { return big_int{*i}; }
        return stdx::none;
    }

    [[nodiscard]] constexpr auto as_uint_opt() const noexcept -> stdx::option<u128> {
        if (is<u64>()) { return as<u64>(); }
        if (is<u128>()) { return as<u128>(); }
        if (is<i64>()) {
            if (const auto val{as<i64>()}; val >= 0) { return static_cast<u128>(val); }
        }
        if (is<i128>()) {
            if (const auto val{as<i128>()}; val >= 0) { return static_cast<u128>(val); }
        }
        if (const auto en{as_opt<const_enum>()}) {
            if (!en->value.is_negative()) { return en->value.to_u128(); }
        }
        return stdx::none;
    }

    MAKE_GETTER(type, stdx::option<types::type&>);
    MAKE_DEDUCING_GETTER(data);

    constexpr auto set_type(stdx::option<types::type&> t) -> void {
        type_ = t;
        if !consteval { fit_float_payload(); }
    }
    [[nodiscard]] auto operator==(const const_value& other) const noexcept -> bool;
    // `==`, except floats compare by bit pattern: `-0.0` and `0.0` differ, a NaN matches itself
    [[nodiscard]] auto identical(const const_value& other) const noexcept -> bool;

    [[nodiscard]] auto hash() const noexcept -> u64;
    [[nodiscard]] auto mangle() const -> std::string;

    // This value in `pool`, or none for what the pool doesn't hold
    [[nodiscard]] auto intern(ip::pool& pool) const -> stdx::option<ip::index>;
    // As `intern`, but each part the pool can't hold becomes a `zero` of its type
    [[nodiscard]] auto intern_or_zero(ip::pool& pool) const -> ip::index;
    // The value `pool` holds at `at`, in the evaluator's own representation
    [[nodiscard]] static auto from_interned(const ip::pool& pool, ip::index at) -> const_value;

  private:
    auto fit_float_payload() -> void {
        if (auto f{data_.as_opt<f128>()}; f && type_) { *f = types::fit_float(*f, *type_); }
    }

  private:
    data_t                    data_{poison_val{}};
    stdx::option<types::type&> type_;
};

// A name a matched pattern binds, and its value
struct pattern_binding {
    std::string_view name;
    const_value      value;
};

} // namespace gir

} // namespace ghoti
