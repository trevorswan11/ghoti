#include "support/fuzz.hh"

#ifdef GHOTI_FUZZ
#    include <cstdlib>
#    include <exception>

// From `tools/fuzz_stack_trace.zig`, which only the fuzz build links
extern "C" void ghoti_dump_stack_trace();
#endif

namespace ghoti {

auto setup_fuzzing() -> void {
#ifdef GHOTI_FUZZ
    // A failed assertion prints where it failed, and the fuzzer's reports need how it got there
    std::set_terminate([] {
        ghoti_dump_stack_trace();
        std::abort();
    });
#endif
}

} // namespace ghoti
