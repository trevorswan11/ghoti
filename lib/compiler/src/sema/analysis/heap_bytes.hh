#pragma once

#include <string>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/comptime.hh"
#include "compiler/sema/analysis/operand.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/ip/pool.hh"
#include "compiler/types/type.hh"
#include "support/big_int.hh"

namespace ghoti::sema::analysis {

class heap_bytes {
  public:
    using frozen_values = analyzer::frozen_values;

    explicit heap_bytes(analyzer& a) noexcept : a_{a} {}

    // The place of a view's `i`th element
    [[nodiscard]] auto view_element(const memory_view& view, u64 i) const -> comptime_place;
    [[nodiscard]] auto byte_size(const types::type& type) const -> u64;
    // Whether a heap block is addressed by bytes, with a value at each offset written
    [[nodiscard]] auto is_byte_block(u32 alloc) -> bool;
    // An untyped heap block used as bytes, by pointer arithmetic or `@sliceFromPtr`
    auto as_byte_block(const ip::memory_value& memory) -> void;
    // The view a slice or element pointer into a byte-addressed block reaches
    [[nodiscard]] auto byte_view(const ip::memory_value& memory, types::type& held)
        -> stdx::option<memory_view>;
    // `byte_view` of a held address, none for any other operand
    [[nodiscard]] auto byte_view_of(const operand& held) -> stdx::option<memory_view>;
    [[nodiscard]] auto load_bytes(const comptime_place& p) -> operand;
    [[nodiscard]] auto store_bytes(const comptime_place& p, ip::index value, const source& src)
        -> result<void>;
    // Copies the values one byte-addressed range holds into another, false if it isn't one
    [[nodiscard]] auto
    copy_cells(const memory_view& into, const memory_view& from, const source& src) -> result<bool>;
    // A compile-time pointer moved by `by` elements, none unless it points into compile-time memory
    [[nodiscard]] auto step_memory(ip::index ptr, const big_int& by, const source& src)
        -> result<stdx::option<ip::index>>;
    // The number standing for a heap address at compile time, by block and offset
    [[nodiscard]] auto heap_address(const ip::memory_value& memory) -> stdx::option<u64>;
    // Reports a dereference of a pointer past the end of its memory
    [[nodiscard]] auto check_in_bounds(const comptime_place& p, const source& src) -> result<void>;
    // The global a byte-addressed block becomes: its values in place, the bytes between as `[k]u8`
    [[nodiscard]] auto frozen_bytes(u32 alloc, frozen_values& done, const source& src)
        -> result<std::string>;
    // An address into a frozen byte-addressed block, as a path through its global's fields
    [[nodiscard]] auto frozen_byte_address(const ip::memory_value& memory,
                                           types::type&            type,
                                           const std::string&      symbol,
                                           const source&           src) -> result<ip::index>;

  private:
    // A `type` read from a byte-addressed block's bytes, whatever values hold them
    [[nodiscard]] auto gather_bytes(u32 alloc, u64 byte, types::type& type, const source& src)
        -> result<ip::index>;
    // Writes a cell, splitting the bits of any it partly covers into bytes
    [[nodiscard]] auto
    put_cell(u32 alloc, u64 byte, types::type& type, comptime_contents contents, const source& src)
        -> result<void>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
