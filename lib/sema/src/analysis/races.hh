#pragma once

#include <string_view>
#include <vector>

#include <gsl/pointers>
#include <stdx/option.hh>

#include "sema/analysis/analyzer.hh"
#include "sema/analysis/compilation.hh"
#include "sema/analysis/instance.hh"
#include "sema/analysis/operand.hh"
#include "types/type.hh"

namespace ghoti::sema::analysis::comp {

// Mutable globals that code handed to another thread reaches, through the functions it calls
class races {
  public:
    explicit races(compilation& c) noexcept : c_{c} {}

    // Keeps which functions and globals the body `a` has just analyzed names
    static auto note_body(const analyzer& a) -> void;
    // Keeps that `functions` run on another thread, given to it at `at`
    auto note_crossing(const unit&                           u,
                       const source&                         at,
                       std::vector<gsl::not_null<instance*>> functions) -> void;
    // The functions a value of `type` runs, as a closure's body and a future's are
    [[nodiscard]] auto functions_in(const types::type& type)
        -> std::vector<gsl::not_null<instance*>>;
    // Warns of each global that more than one thread may reach
    auto check() -> void;

  private:
    // Whether two threads that both reach the global may race
    [[nodiscard]] auto is_racy(const body_reach::global& global) -> bool;
    // Whether an impl of `Sync` says that `type`, or each part of it, guards itself
    [[nodiscard]] auto is_guarded(types::type& type) -> bool;

    // Whether a `&` to `type` may be used from two threads at once
    [[nodiscard]] auto is_shared(types::type& type) -> bool;

  private:
    compilation& c_;
};

} // namespace ghoti::sema::analysis::comp
