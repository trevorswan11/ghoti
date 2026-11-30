#pragma once

namespace ghoti {

// Prepares the process for fuzzing: a failed assertion prints a stack trace before aborting. Does
// nothing outside the fuzz build
auto setup_fuzzing() -> void;

} // namespace ghoti
