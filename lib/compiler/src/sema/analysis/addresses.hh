#pragma once

#include <vector>

#include <stdx/option.hh>

#include "compiler/sema/analysis/analyzer.hh"
#include "compiler/sema/analysis/result.hh"
#include "compiler/sema/uir/uir.hh"
#include "compiler/types/ip/index.hh"
#include "compiler/types/ip/pool.hh"
#include "compiler/types/type.hh"
#include "support/big_int.hh"

namespace ghoti::sema::analysis {

class addresses {
  public:
    explicit addresses(analyzer& a) noexcept : a_{a} {}

    // What a known address points at, an array it points at whole read as `want` element by element
    [[nodiscard]] auto address_elements(const ip::address_value& address, const types::type& want)
        -> std::vector<ip::index>;
    // A known address cast to `target`, what it points at read as the new pointee where it can be
    [[nodiscard]] auto recast_address(ip::address_value address,
                                      types::type&      target,
                                      const source&     src) -> result<ip::address_value>;
    // A `want` read through a known address, from the bits of the values there when they differ
    [[nodiscard]] auto read_address(const ip::address_value& address,
                                    types::type&             want,
                                    const source& src) -> result<stdx::option<ip::index>>;
    // `^g[i]` of a module constant array names the global's element, so it can move through it
    [[nodiscard]] auto global_element_address(ref           operand_ref,
                                              types::type&  address_type,
                                              const source& src) -> result<stdx::option<ip::index>>;
    // A known address moved by `by` elements, none unless it can move at compile time
    [[nodiscard]] auto step_address(ip::index ptr, const big_int& by, const source& src)
        -> result<stdx::option<ip::index>>;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
