#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <stdx/option.hh>
#include <stdx/types.hh>

#include "helpers/fuzz.hh"

namespace ghoti::tests::fuzz {

// The first of some candidate sources that still fails, if any
using first_failing_fn = std::function<stdx::option<usize>(const std::vector<std::string>&)>;

// Shrinks `source` while `first_failing` keeps finding a failing candidate: whole lines first, then
// syntax nodes, then tokens, until nothing more goes or `deadline` passes
[[nodiscard]] auto reduce_source(std::string                           source,
                                 const first_failing_fn&               first_failing,
                                 std::chrono::steady_clock::time_point deadline) -> std::string;

// Removes ever smaller chunks of `units`, which join in order into a candidate, while
// `first_failing` keeps finding a failing one, like ddmin's complements
[[nodiscard]] auto remove_units(std::vector<std::string>              units,
                                const first_failing_fn&               first_failing,
                                std::chrono::steady_clock::time_point deadline)
    -> std::vector<std::string>;

// `reduce_source` for a case that fails `h` with some signature, keeping that signature. None when
// `c` doesn't fail to begin with. Candidates run `h.jobs` at a time
[[nodiscard]] auto
reduce(const harness& h, const fuzz_case& c, std::chrono::steady_clock::time_point deadline)
    -> stdx::option<fuzz_case>;

// Shrinks a language server session that fails `h` with some signature, keeping that signature:
// whole messages first, then single changes of an edit, then the document texts it sends. None when
// `script` doesn't fail to begin with
[[nodiscard]] auto reduce_session(const harness&                        h,
                                  std::string_view                      name,
                                  std::string_view                      script,
                                  std::chrono::steady_clock::time_point deadline)
    -> stdx::option<std::string>;

} // namespace ghoti::tests::fuzz
