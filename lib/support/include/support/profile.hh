#pragma once

#include <stdx/profiler.hh>

#include "ghoti/config.h"

// A hook run once per token, node or instruction, which only `-Dprofile-fine` traces, so a
// profile of a real session stays small
#if GHOTI_PROFILE_FINE
#define PROFILE_FINE_FUNCTION() PROFILE_FUNCTION()
#else
#define PROFILE_FINE_FUNCTION() static_cast<void>(0)
#endif
