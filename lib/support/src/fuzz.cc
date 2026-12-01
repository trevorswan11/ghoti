#include "support/fuzz.hh"

#ifdef GHOTI_FUZZ
#    include <cstdlib>
#    include <exception>

extern "C" void ghoti_dump_stack_trace();
#endif

namespace ghoti {

auto setup_fuzzing() -> void {
#ifdef GHOTI_FUZZ
    std::set_terminate([] {
        ghoti_dump_stack_trace();
        std::abort();
    });
#endif
}

} // namespace ghoti
