#pragma once

#include <stdx/profiler.hh>

// Keeps profile results from ballooning as a result of parsing/lexing/building
#if GHOTI_PROFILE_FINE
#define PROFILE_FINE_FUNCTION() PROFILE_FUNCTION()
#else
#define PROFILE_FINE_FUNCTION() static_cast<void>(0)
#endif
