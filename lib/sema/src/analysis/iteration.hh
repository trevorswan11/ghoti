#pragma once

#include <string_view>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "ast/id.hh"
#include "gir/instruction.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

class iteration {
  public:
    explicit iteration(analyzer& a) noexcept : a_{a} {}

    // Whether `r` is reached through a `mut?` parameter
    [[nodiscard]] auto through_poly(ref r, const source& src) -> result<bool>;
    // The name of the pack an `x[...]` source indexes, or "pack"
    [[nodiscard]] auto indexed_pack_name(const source& src) const -> std::string_view;
    [[nodiscard]] auto analyze_range(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_bind(inst_id inst) -> result<operand>;
    [[nodiscard]] auto analyze_slice(inst_id inst) -> result<operand>;
    // Reports slicing a type that holds no elements to slice
    [[nodiscard]] auto unsliceable(types::type& type, const source& src) -> result<operand>;
    [[nodiscard]] auto analyze_for(inst_id inst) -> result<operand>;
    // A range used as a value: the array of the values it takes, of `elem` if given
    [[nodiscard]] auto range_value(inst_id inst, stdx::option<types::type&> elem, const source& src)
        -> result<operand>;
    // The instruction for what the iterable at `at` of a loop, which is no range, gives each turn
    [[nodiscard]] auto item_at(inst_id loop, usize at) const -> inst_id;

  private:
    using for_captures   = analyzer::for_captures;
    using iterable       = analyzer::iterable;
    using jump           = analyzer::jump;
    using range_operands = analyzer::range_operands;
    using target         = analyzer::target;
    using use_site       = analyzer::use_site;

    // An iterator a `for` advances with `next`, and what its last call gave
    struct walked_iterator {
        gsl::not_null<types::type*>          type;
        ref                                  cursor;
        ref                                  item;
        source                               src;
        stdx::option<analyzer::flow_result>  flow{};
        stdx::option<analyzer::unwrap_shape> shape{};
        // Whether the item it gave this turn has something to drop
        bool owned{false};
    };
    // An iterator and the capture that takes its item
    using walked_item = std::pair<usize, gsl::not_null<const walked_iterator*>>;

  private:
    // The iterator that `given`, an iterable's type, is or refers to
    [[nodiscard]] auto iterator_in(types::type& given, const source& src)
        -> result<stdx::option<types::type&>>;
    // The iterator the iterable at `at` is, once checked that the loop may advance it
    [[nodiscard]] auto walked_at(inst_id inst, usize at, types::type& given)
        -> result<stdx::option<walked_iterator>>;
    // Calls `next`, whose result `walked` keeps
    [[nodiscard]] auto advance(walked_iterator& walked) -> result<void>;
    // Binds the item of the turn to the loop's capture at `at`
    [[nodiscard]] auto
    bind_item(inst_id inst, usize at, inst_id bind, const walked_iterator& walked) -> result<void>;
    // Leaves the items of a turn to the drops at its end, but for what a capture takes of them
    auto open_items(inst_id                      inst,
                    const ast::for_loop_expr&    loop,
                    gsl::span<const walked_item> items) -> void;
    // Whether the capture `bind` names what it is given, which `|_|` leaves where it is
    [[nodiscard]] auto keeps(inst_id bind) const -> bool;
    // Drops the items of a turn that another iterator ended
    [[nodiscard]] auto drop_items(gsl::span<const walked_item> items, const source& src)
        -> result<void>;
    // Reports an iterable that is none, with `.iter()` as a fix where the type has one
    [[nodiscard]] auto not_iterable(types::type& type, usize at, const source& src) -> stop;
    // Reports a compile-time value that is a type where a loop iterates or reads its items
    [[nodiscard]] auto reject_type_iterable(ip::index known, const source& src) -> result<void>;
    // The pack of the elements a pack's compile-time slice bounds select
    [[nodiscard]] auto pack_slice(pack_ref          pack,
                                  stdx::option<ref> lo_ref,
                                  stdx::option<ref> hi_ref,
                                  bool              inclusive,
                                  const source&     src) -> result<operand>;
    // A slice of a value known at compile time, holding the elements it covers
    [[nodiscard]] auto comptime_slice(ref               object_ref,
                                      stdx::option<ref> lo_ref,
                                      stdx::option<ref> hi_ref,
                                      bool              inclusive,
                                      const source&     src) -> result<operand>;
    [[nodiscard]] auto usize_bound(ref r, const source& src) -> result<gir::value>;
    // The type a `for` range counts in
    [[nodiscard]] auto counter_type(const range_operands& r) -> types::type&;
    // Reports a `for` range bound that isn't an integer
    [[nodiscard]] auto check_range_bounds(const range_operands& r, const source& src)
        -> result<void>;
    // Every value a range takes, when both its bounds are known
    [[nodiscard]] auto known_range(const range_operands& r, bool inclusive)
        -> stdx::option<value_range>;
    // A `for` capture's type, a `&v` or `^v` one's checked against the iterable it reaches into
    [[nodiscard]] auto for_capture_type(const source&      src,
                                        usize              at,
                                        ref                walked,
                                        ast::type_modifier modifier,
                                        types::type&       elem,
                                        bool               is_const,
                                        bool is_poly) -> result<gsl::not_null<types::type*>>;
    // An array, a slice or an iterator where a `for` walks it
    struct walked_container {
        place items;
        // Whether it was reached through a reference, which keeps its items
        bool borrowed;
    };
    [[nodiscard]] auto container_of(ref iterable, inst_id item, const source& src)
        -> result<walked_container>;
    // The slice that `iterable`, which is `held`, is walked as at compile time, or `held` itself
    [[nodiscard]] auto
    items_behind(ref iterable, inst_id item, const operand& held, const source& src)
        -> result<operand>;
    // A `for` at compile time, binding each iteration's values as constants
    [[nodiscard]] auto run_for(inst_id                  inst,
                               gsl::span<const ref>     iterables,
                               const for_captures&      captures,
                               gsl::span<const inst_id> body,
                               gsl::span<const inst_id> else_body) -> result<operand>;
    // The body of an unrolled loop whose count a generic body leaves unknown, indexed once
    auto index_unrolled(gsl::span<const ref>     iterables,
                        const for_captures&      captures,
                        gsl::span<const inst_id> body,
                        const source&            src) -> void;

  private:
    analyzer& a_;
};

} // namespace ghoti::sema::analysis
