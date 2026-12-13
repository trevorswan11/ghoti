#include <stdx/profiler.hh>
#include <stdx/types.hh>

#include "driver/launch.hh"
#include "support/fuzz.hh"

auto main(i32 argc, char** argv) -> i32 {
    ghoti::setup_fuzzing();
    stdx::profiler profiler{argv[0]};
#ifdef STDX_PROFILE
    // A trace is written as the profiler is destroyed, and should show teardown too
    return ghoti::driver::launch(argc, argv);
#else
    return ghoti::driver::launch(argc, argv, ghoti::driver::teardown::SKIP);
#endif
}
