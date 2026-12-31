#pragma once

#include <string>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/ip/index.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis {

// Calls that leave out leading `comptime` arguments, as `let n: u32 = parse(s)?` leaves out `u32`
class left_out {
  public:
    explicit left_out(analyzer& a) noexcept : a_{a} {}

    // How a call of a generic lists its arguments
    struct call_shape {
        usize params;
        bool  has_self;
        bool  has_pack;
        bool  receiver;
    };

    // The call of `g` waiting for its type, when `args` can only be the ones after those left out
    [[nodiscard]] auto waits(generic_fn&                     g,
                             gsl::span<const call_arg>       args,
                             const call_shape&               shape,
                             const source&                   src,
                             const source&                   callee_src,
                             const stdx::option<gir::value>& env) -> result<stdx::option<cast_ref>>;
    // Makes the call `cast` is, or is the unwrapped value of, for the type `target` it is used as
    [[nodiscard]] auto call_as(const cast_ref&            cast,
                               stdx::option<types::type&> target,
                               const source&              src) -> result<operand>;

  private:
    // The `?` and `!` between the call `call` and the value `outer` is, the innermost first
    [[nodiscard]] auto unwraps_between(inst_id outer, inst_id call) const -> std::vector<inst_id>;
    // How the call is written with what it leaves out
    [[nodiscard]] auto written_out(const waiting_call& w) const -> std::string;
    // The names of the parameters `w` leaves out, for a message
    [[nodiscard]] auto names_left_out(const waiting_call& w) const -> std::string;

  private:
    analyzer& a_;
};

namespace comp {

class left_out {
  public:
    explicit left_out(compilation& c) noexcept : c_{c} {}

    // What `g` returns for parameters that stand for any type or value, worked out once
    [[nodiscard]] auto shape_of(generic_fn& g) -> const result_shape&;
    // What the parameters of `shape` are for a result that is a `wanted` after so many unwraps
    [[nodiscard]] auto solve(const unit&         user,
                             const result_shape& shape,
                             usize               unwraps,
                             types::type&        wanted,
                             const source&       src) -> stdx::option<std::vector<ip::index>>;
    // Whether `type` mentions the parameter `param`, somewhere it can be read off a result
    [[nodiscard]] auto mentions(types::type& type, ip::index param) -> bool;

  private:
    using found_t = std::vector<stdx::option<ip::index>>;

    // Reads each parameter off the place `have` has where `pattern` names it
    auto read(types::type&                     pattern,
              types::type&                     have,
              const result_shape&              shape,
              found_t&                         found,
              std::vector<const types::type*>& open) -> bool;
    auto read_value(ip::index                        pattern,
                    ip::index                        have,
                    const result_shape&              shape,
                    found_t&                         found,
                    std::vector<const types::type*>& open) -> bool;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
