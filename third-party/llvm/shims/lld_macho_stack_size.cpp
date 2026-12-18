// The stack size ld64.lld's patched driver reads from `-stack_size` and its writer puts in LC_MAIN
#include <cstdint>

namespace lld::macho { uint64_t ghotiStackSize = 0; } // namespace lld::macho
