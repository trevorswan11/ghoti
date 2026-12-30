#pragma once

#include <string_view>
#include <vector>
#include <initializer_list>

#include <gsl/pointers>
#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

#include "gir/function.hh"
#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "sema/analysis/result.hh"
#include "sema/uir/uir.hh"
#include "types/type.hh"
#include "support/diagnostic.hh"

namespace ghoti::sema::analysis {

class generators {
  public:
    using use_site = analyzer::use_site;

    explicit generators(analyzer& a) noexcept : a_{a} {}

    // What a compile-time frame hands back once its body ends with `output`
    [[nodiscard]] auto finished_frame(generator_info& gen,
                                      result<operand> output,
                                      const source&   src) -> result<operand>;
    // What a compile-time frame that ended earlier hands back
    [[nodiscard]] auto ended_frame(generator_info& gen, const source& src) -> result<operand>;
    // The prelude's type constructor `ctor_name` applied to `args`, as `Poll(T)`
    [[nodiscard]] auto prelude_instance(std::string_view ctor_name,
                                        std::initializer_list<gsl::not_null<types::type*>> args,
                                        const source& src) -> result<gsl::not_null<types::type*>>;
    // Drops the frame's parameters when it is cancelled before its first step
    [[nodiscard]] auto analyze_gen_start(inst_id inst) -> result<operand>;
    // `yield x` in a `gen fn`, which suspends until it's resumed or cancelled
    [[nodiscard]] auto analyze_gen_yield(inst_id inst) -> result<operand>;
    // A generator's body ends: it records that it finished and gives `.none`
    auto finish_generator() -> void;
    // An `async fn`'s body returns `output`: it records that it finished and gives it ready
    [[nodiscard]] auto finish_async(const operand& output, const source& src) -> result<void>;
    // `x.await` in an `async fn`, which polls `x` and suspends while it's pending
    [[nodiscard]] auto analyze_await_future(inst_id inst) -> result<operand>;
    // The fix adding a missing `.await` to a future written where its output is wanted
    [[nodiscard]] auto await_fixes(types::type&       from,
                                   const types::type& target,
                                   const use_site&    site,
                                   const source&      src) -> result<std::vector<diagnostic_fix>>;
    // Whether `t` is a `builtin.Stream`, a `dyn Stream` included
    [[nodiscard]] auto is_stream(types::type& t, const source& src) -> result<bool>;
    // A `for` with `.await`'s iterables: each one it can walk, and a stream among them
    [[nodiscard]] auto analyze_await_iterables(inst_id inst) -> result<operand>;
    // The fix writing `.await` after a plain `for`'s captures, which a stream needs
    // Reports an item that a loop would copy out of what holds it, which it can't be
    [[nodiscard]] auto refuses_copy(const types::type& item, const source& src) -> bool;
    [[nodiscard]] auto for_await_fixes(const source& src) -> std::vector<diagnostic_fix>;
    // An `async fn`'s errdefer capture on a failure path: `.some(residual)`
    [[nodiscard]] auto analyze_some_residual(inst_id inst) -> result<operand>;
    // Its capture when it's cancelled: `.none`
    [[nodiscard]] auto analyze_cancel_residual(inst_id inst) -> result<operand>;
    // `@resume(frame, cancelling)`
    [[nodiscard]] auto builtin_resume(gsl::span<const ref> args, const source& src)
        -> result<operand>;
    // The `Generator` or `AsyncFrame` value of the compile-time frame `id`
    [[nodiscard]] auto comptime_frame_value(generator_info& gen, u32 id) -> operand;

  private:
    using jump = analyzer::jump;

  private:
    // Stores the finished state in the frame
    auto mark_finished() -> void;
    // A `dyn builtin.Future`'s output, none for a `dyn` of another interface
    [[nodiscard]] auto future_output_of(const types::dyn_t& dyn, const source& src)
        -> stdx::option<types::type&>;
    // `@resume` of a frame made at compile time
    [[nodiscard]] auto comptime_resume(const operand&       frame,
                                       generator_info&      gen,
                                       gsl::span<const ref> args,
                                       const source&        src) -> result<operand>;
    // Hands `value` back from a compile-time frame's body, and tells whether the body goes on
    [[nodiscard]] auto comptime_suspend(const operand&           value,
                                        gsl::span<const inst_id> cancel_body,
                                        bool                     cleanup) -> result<bool>;
    // `.await` in a compile-time frame's body, polling the future at compile time
    [[nodiscard]] auto comptime_await(ref                      operand_ref,
                                      bool                     in_place,
                                      gsl::span<const inst_id> cancel_body,
                                      bool                     cleanup,
                                      const source&            src) -> result<operand>;
    // What a `yield` hands back: `.some(yielded)`, or a stream's `.ready(.some(yielded))`
    [[nodiscard]] auto yielded_value(generator_info& gen, const operand& yielded, const source& src)
        -> result<operand>;

  private:
    analyzer& a_;
};

namespace comp {

class generators {
  public:
    explicit generators(compilation& c) noexcept : c_{c} {}

    // Whether a value of `type` stores or reaches a frame that only compile time makes
    [[nodiscard]] auto holds_comptime_only(const types::type& type) const -> bool;
    // The generator a frame belongs to
    [[nodiscard]] auto generator_of(const types::type& frame) const
        -> stdx::option<generator_info&>;
    // `Generator(frame, yields)` for a `gen fn` named `name`, whose frame `@resume` finds it by
    [[nodiscard]] auto make_generator(analyzer&        sig,
                                      const unit&      u,
                                      std::string_view name,
                                      types::type&     yields,
                                      frame_kind       kind,
                                      const source& src) -> result<gsl::not_null<generator_info*>>;
    // Lets a generator's frame be measured before its body is otherwise analyzed
    auto settle_on_demand(instance& fn) -> void;
    // Splits a `gen fn`'s body into its resume function, and makes `constructor` fill its frame
    [[nodiscard]] auto analyze_generator(instance& fn, gir::function& constructor) -> result<void>;

  private:
    compilation& c_;
};

} // namespace comp

} // namespace ghoti::sema::analysis
