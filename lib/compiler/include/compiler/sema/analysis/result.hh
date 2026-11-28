#pragma once

#include <string_view>

#include <stdx/result.hh>
#include <stdx/types.hh>

#include "compiler/sema/astgen/astgen.hh"
#include "compiler/sema/uir/uir.hh"

namespace ghoti::sema::analysis {

// Every stage here reads and writes UIR, so its names are used unqualified
using namespace uir;
using astgen::lowered;
using astgen::lowered_module;
using astgen::name_use;

// The prelude function a program may override to handle panics
constexpr std::string_view PANIC_HANDLER{"panic_handler"};

// Why an analysis step stopped
enum class stop : u8 {
    POISON,      // A reported error
    UNSUPPORTED, // A construct Sema doesn't implement yet, which stops the analysis
    RUNTIME,     // A comptime evaluation needed a runtime value, which its boundary reports
    SKIP,        // A comptime `@skip`, which its boundary turns into the test's skip
};

template <typename T> using result = stdx::result<T, stop>;

// Where GIR's built-in aggregates keep their parts
inline constexpr u64 SLICE_PTR_FIELD{0};
inline constexpr u64 SLICE_LEN_FIELD{1};
inline constexpr u64 ARRAY_PTR_FIELD{0};
inline constexpr u64 UNION_TAG_FIELD{0};
inline constexpr u64 UNION_PAYLOAD_FIELD{1};

} // namespace ghoti::sema::analysis
