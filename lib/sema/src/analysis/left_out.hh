#pragma once

#include <string>
#include <vector>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "arguments.hh"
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
    // Marks the leading arguments that `args` leaves off, when every one of them has a default
    [[nodiscard]] auto
    fill(generic_fn& g, std::vector<call_arg>& args, bool has_self, const source& callee_src)
        -> result<void>;
    // Keeps what `inst` gave once its type was settled, to be dropped as what any call gives is
    [[nodiscard]] auto keep_made(inst_id inst, operand result) -> analysis::result<operand>;
    // Makes the call `cast` is, or is the unwrapped value of, for the type `target` it is used as
    [[nodiscard]] auto call_as(const cast_ref&            cast,
                               stdx::option<types::type&> target,
                               const source&              src) -> result<operand>;

    // Records for the editor what each leading parameter that `call` leaves out turned out to be
    auto note_settled(inst_id                   call,
                      const generic_fn&         g,
                      const instance&           made,
                      gsl::span<const call_arg> args) const -> void;
    // What `value` was worked out from, itself first
    [[nodiscard]] auto made_from(ref value) const -> std::vector<inst_id>;
    // Says that `from` is what a default gave, where it doesn't fit `target`, and how to say more
    [[nodiscard]] auto explain_default(const types::type&           from,
                                       const types::type&           target,
                                       stdx::option<ref>            value,
                                       std::vector<diagnostic_fix>& fixes) const
        -> stdx::option<diagnostic_note>;
    // Reports a call that writes the first of the leading arguments alone, where none has a default
    [[nodiscard]] auto check_partly_written(generic_fn&               g,
                                            gsl::span<const call_arg> args,
                                            bool                      has_self,
                                            const source&             callee_src) -> result<void>;

    // Says which leading parameter the argument in the place `at` was for, where it doesn't fit it
    auto explain_landing(generic_fn&               g,
                         gsl::span<const call_arg> args,
                         usize                     at,
                         const source&             src,
                         usize                     errors) const -> void;

  private:
    // Notes how many leading arguments `call` leaves out, after the `first` ones it writes
    auto note(inst_id call, usize count, usize first) -> void;
    // Notes the call to be made once what it is used as is known
    [[nodiscard]] auto wait(generic_fn&                     g,
                            gsl::span<const call_arg>       args,
                            usize                           self,
                            usize                           first,
                            usize                           leading,
                            const call_shape&               shape,
                            const source&                   src,
                            const source&                   callee_src,
                            const stdx::option<gir::value>& env) -> stdx::option<cast_ref>;
    // The `?` and `!` between the call `call` and the value `outer` is, the innermost first
    [[nodiscard]] auto unwraps_between(inst_id outer, inst_id call) const -> std::vector<inst_id>;
    // How the call is written with what it leaves out
    [[nodiscard]] auto written_out(const waiting_call& w) const -> std::string;
    // Reports a call that writes some of the leading arguments and leaves off one with no default
    [[nodiscard]] auto too_few(generic_fn& g, usize written, usize lacking, const source& src)
        -> stdx::err<stop>;
    // The names of the parameters `w` leaves out, for a message
    [[nodiscard]] auto names_left_out(const waiting_call& w) const -> std::string;

  private:
    analyzer& a_;
};

namespace comp {

class left_out {
  public:
    explicit left_out(compilation& c) noexcept : c_{c} {}

    // The method that `g` meets, when it is written in an impl
    [[nodiscard]] auto promised(const generic_fn& g) const -> stdx::option<promised_method>;
    // The leading parameters of `g`, counting the defaults of the method it meets as its own
    [[nodiscard]] auto leading(const generic_fn& g) const -> leading_params;
    // What `g` returns for parameters that stand for any type or value, worked out once
    [[nodiscard]] auto shape_of(generic_fn& g) -> const result_shape&;
    // What a result unwrapped so many times to be a `wanted` says of each parameter of `shape`
    [[nodiscard]] auto solve(const unit&         user,
                             const result_shape& shape,
                             usize               unwraps,
                             types::type&        wanted,
                             const source&       src) -> std::vector<stdx::option<ip::index>>;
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
