#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>
#include <gsl/pointers>
#include <stdx/hash.hh>
#include <stdx/option.hh>
#include <stdx/types.hh>
#include <stdx/utility.hh>
#include <stdx/variant.hh>

#include "support/arena.hh"
#include "support/big_int.hh"
#include "support/float128.hh"
#include "support/int128.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::ip {

// Values that carry nothing but their type
struct void_value {
    [[nodiscard]] constexpr auto operator==(const void_value&) const noexcept -> bool = default;
};
struct undefined_value {
    // The parameter it stands for while a generic body is checked, which keeps it apart from others
    std::string_view name{};
    u64              id{0};

    [[nodiscard]] constexpr auto operator==(const undefined_value&) const noexcept
        -> bool = default;
};

// Every bit zero, whatever the type
struct zero_value {
    [[nodiscard]] constexpr auto operator==(const zero_value&) const noexcept -> bool = default;
};
struct nullptr_value {
    [[nodiscard]] constexpr auto operator==(const nullptr_value&) const noexcept -> bool = default;
};
struct poison_value {
    [[nodiscard]] constexpr auto operator==(const poison_value&) const noexcept -> bool = default;
};

// A `type` operand that names no type
struct no_type_value {
    [[nodiscard]] constexpr auto operator==(const no_type_value&) const noexcept -> bool = default;
};

// A struct's fields or an array's elements, in declaration order
struct aggregate_value {
    std::vector<stdx::option<index>> elements; // A struct field nothing set is none
    [[nodiscard]] auto operator==(const aggregate_value&) const noexcept -> bool = default;
};

struct enum_value {
    std::string        name;
    big_int            value{};
    [[nodiscard]] auto operator==(const enum_value&) const noexcept -> bool = default;
};

struct union_value {
    std::string        active_field;
    std::vector<index> payload; // empty for a payloadless variant
    [[nodiscard]] auto operator==(const union_value&) const noexcept -> bool = default;
};

// The address of a symbol, and what it points at when that is known at compile time
struct address_value {
    std::string        symbol;
    std::vector<index> pointee;
    std::vector<u64>   path{}; // A path of field and element indices
    stdx::option<u64>  len{};  // Makes it a slice of the elements
    [[nodiscard]] auto operator==(const address_value&) const noexcept -> bool = default;
};

// An address in compile-time memory
struct memory_value {
    u32              alloc{0};
    std::vector<u32> path; // The elements leading into the allocation
    // A slice's elements of the array `path` leads to
    u64 offset{0};
    u64 len{0};
    // Which allocation it is, since a later one may take an ended one's index
    u64 serial{0};
    // A cast gave it another type than the memory has, so only a cast back may use it
    bool               is_recast{false};
    [[nodiscard]] auto operator==(const memory_value&) const noexcept -> bool = default;
};

// A `dyn` object's data and vtable symbols, either of which may be empty for a null pointer
struct dyn_value {
    std::string data_symbol;
    std::string vtable_symbol;
    // The known address a `dyn` built at compile time wraps, which a call reaches directly
    stdx::option<index> object{};
    [[nodiscard]] auto  operator==(const dyn_value&) const noexcept -> bool = default;
};

// A `gen fn` or `async fn` frame made at compile time, which a continuation runs
struct frame_value {
    u32                continuation{0};
    [[nodiscard]] auto operator==(const frame_value&) const noexcept -> bool = default;
};

// An integer keeps the width it was written with, so it reads back exactly as it went in
using value_data = stdx::variant<i64,
                                 u64,
                                 i128,
                                 u128,
                                 big_int,
                                 f128,
                                 bool,
                                 std::string,
                                 aggregate_value,
                                 enum_value,
                                 union_value,
                                 address_value,
                                 memory_value,
                                 dyn_value,
                                 frame_value,
                                 void_value,
                                 undefined_value,
                                 zero_value,
                                 nullptr_value,
                                 poison_value,
                                 no_type_value>;

struct value {
    value_data                 data;
    stdx::option<types::type&> type;
};

// One per compilation: every type and every interned value, each named by its `index`.
// A type's own index is also its value as a `type`
//
// A pool may be a layer over a frozen `parent`. It then finds what the parent holds instead of
// creating it again, and numbers its own entries after the parent's, so a type's address and an
// index mean the same in the parent and in every layer over it
class pool {
  public:
    explicit pool(ghoti::arena& arena) noexcept : arena_{arena} {}
    // `parent` must be frozen and outlive the layer
    pool(ghoti::arena& arena, const pool& parent) noexcept;
    ~pool() = default;
    MAKE_MOVE_CONSTRUCTABLE_ONLY(pool)

    [[nodiscard]] auto arena() noexcept -> ghoti::arena& { return arena_; }
    // Every entry an `index` can name here, the parent's included
    [[nodiscard]] auto size() const noexcept -> usize { return base_size_ + entries_.size(); }
    // How many entries are a parent's, which this pool numbers its own after
    [[nodiscard]] auto base_size() const noexcept -> usize { return base_size_; }
    [[nodiscard]] auto is_frozen() const noexcept -> bool { return frozen_; }

    // Ends every change to the pool, so layers and other threads may read it.
    //
    // Its types are sealed, and one never resolved is forgotten for a layer to create on its own.
    auto freeze() -> void;

    // The type `key` names, created unresolved the first time it is asked for
    [[nodiscard]] auto type_for(const types::key_t& key) -> gsl::not_null<types::type*>;
    // The type `key` names if this pool or a parent has created it
    [[nodiscard]] auto find_type(const types::key_t& key) const -> stdx::option<types::type&>;
    [[nodiscard]] auto type_at(index i) const noexcept -> types::type&;
    [[nodiscard]] auto is_type(index i) const noexcept -> bool;

    // The value `data` of `type`, interned once. A float is interned as the bits it was given
    [[nodiscard]] auto intern(value_data data, stdx::option<types::type&> type = stdx::none)
        -> index;
    [[nodiscard]] auto value_at(index i) const noexcept -> const value&;

  private:
    struct entry {
        stdx::option<types::type&> type_entry; // set for a type, none for a value
        u32                        value_slot{0};
    };

    using type_key_map_t  = ankerl::unordered_dense::map<types::key_t, index>;
    using value_key_map_t = ankerl::unordered_dense::
        map<std::string, index, stdx::string_transparent_hash, stdx::string_transparent_eq>;

  private:
    [[nodiscard]] auto next_index() const noexcept -> index {
        return index{static_cast<u32>(size())};
    }
    // The entry `i` names, which is this pool's own
    [[nodiscard]] auto own(index i) const noexcept -> const entry& {
        return entries_[std::to_underlying(i) - base_size_];
    }
    [[nodiscard]] auto in_parent(index i) const noexcept -> bool {
        return std::to_underlying(i) < base_size_;
    }
    [[nodiscard]] auto find_value(std::string_view key) const -> stdx::option<index>;

  private:
    ghoti::arena&                      arena_;
    stdx::option<const pool&>          parent_;
    usize                              base_size_{0};
    bool                               frozen_{false};
    std::vector<entry>                 entries_;
    std::vector<gsl::not_null<value*>> values_;
    type_key_map_t                     type_keys_;
    value_key_map_t                    value_keys_;
};

} // namespace ghoti::ip
