#pragma once

namespace ghoti {

// Prepares the process for fuzzing so a failed assertion prints a stack trace before aborting
auto setup_fuzzing() -> void;

} // namespace ghoti
