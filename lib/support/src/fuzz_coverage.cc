// The hooks a `-fsanitize-coverage=trace-pc-guard` build calls, in place of a sanitizer runtime.
// Every instrumented edge gets a counter, and at exit the counters that were hit are written to the
// file `GHOTI_FUZZ_COVERAGE` names, as a u32 edge count followed by (u32 edge, u8 hits) pairs

#ifdef GHOTI_FUZZ

#    include <cstdint>
#    include <cstdio>
#    include <cstdlib>

#    define NO_COVERAGE extern "C" __attribute__((no_sanitize("coverage"), used))

namespace {

std::uint8_t* counters{nullptr};
std::uint32_t edge_count{0};

__attribute__((no_sanitize("coverage"))) auto write_coverage() -> void {
    const char* path{std::getenv("GHOTI_FUZZ_COVERAGE")};
    if (path == nullptr || counters == nullptr) { return; }
    std::FILE* out{std::fopen(path, "wb")};
    if (out == nullptr) { return; }
    std::fwrite(&edge_count, sizeof(edge_count), 1, out);
    for (std::uint32_t edge{1}; edge <= edge_count; ++edge) {
        if (counters[edge] == 0) { continue; }
        std::fwrite(&edge, sizeof(edge), 1, out);
        std::fwrite(&counters[edge], 1, 1, out);
    }
    std::fclose(out);
}

} // namespace

// Every instrumented object's constructor calls this with the same whole-image range
NO_COVERAGE void __sanitizer_cov_trace_pc_guard_init(std::uint32_t* start, std::uint32_t* stop) {
    if (start == stop || *start != 0) { return; }
    for (auto* guard{start}; guard < stop; ++guard) { *guard = ++edge_count; }
    counters = static_cast<std::uint8_t*>(std::calloc(edge_count + 1, 1));
    std::atexit(write_coverage);
}

NO_COVERAGE void __sanitizer_cov_trace_pc_guard(std::uint32_t* guard) {
    auto& hits{counters[*guard]};
    if (hits != UINT8_MAX) { ++hits; }
}

#    if defined(_WIN32)
// COFF has no linker-made section bounds, but the `$A` and `$Z` sections sort around the guards'
// `$M`
extern "C" {
__attribute__((section(".SCOV$GA"), used)) std::uint64_t __start___sancov_guards{0};
__attribute__((section(".SCOV$GZ"), used)) std::uint64_t __stop___sancov_guards{0};
}
#    endif

#endif
