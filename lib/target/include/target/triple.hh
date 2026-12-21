#pragma once

#include <string>
#include <string_view>

#include <gsl/span>
#include <stdx/option.hh>
#include <stdx/types.hh>

namespace llvm { class Triple; } // namespace llvm

namespace ghoti::target {

// The triple `triple_str` names, or the host's, with Windows defaulting to the GNU environment
[[nodiscard]] auto resolve_target_triple(stdx::option<std::string_view> triple_str = stdx::none)
    -> llvm::Triple;

// The triple a build without `--target` is for
[[nodiscard]] auto host_triple() -> std::string;

// The operating systems and ABIs a triple's third and fourth parts usually name
[[nodiscard]] auto target_os_names() -> gsl::span<const std::string_view>;
[[nodiscard]] auto target_abi_names() -> gsl::span<const std::string_view>;

// Triples people reach for, each of which a test builds an object for
[[nodiscard]] auto common_triples() -> gsl::span<const std::string_view>;

// Stable, normalized tokens describing the compilation target in @cfg preds
struct target_facts {
    std::string_view os;                    // linux macos ios windows freebsd ... freestanding
    std::string_view arch;                  // x86_64 aarch64 riscv64 wasm32 ...
    std::string_view abi;                   // gnu musl msvc android ... none
    std::string_view family;                // unix windows wasm other
    std::string_view endian;                // little big
    u32              ptr_bits;              // 16 / 32 / 64
    u32              c_long_bits{64};       // 32 on Windows and 32-bit targets
    bool             c_char_signed{true};   // `c_char` is unsigned on most non-x86 ABIs
    u32              c_longdouble_bits{64}; // 80 on x86, 128 on most 64-bit non-Apple ABIs

    [[nodiscard]] static auto resolve(const llvm::Triple& triple) noexcept -> target_facts;
    [[nodiscard]] static auto resolve(stdx::option<std::string_view> triple_str = stdx::none)
        -> target_facts;
};

// Individual normalizers (also used to build `target_facts`).
[[nodiscard]] auto normalized_target_os(const llvm::Triple& triple) -> std::string_view;
[[nodiscard]] auto normalized_target_arch(const llvm::Triple& triple) -> std::string_view;
[[nodiscard]] auto normalized_target_abi(const llvm::Triple& triple) -> std::string_view;
[[nodiscard]] auto normalized_target_family(const llvm::Triple& triple) -> std::string_view;
[[nodiscard]] auto normalized_target_endian(const llvm::Triple& triple) -> std::string_view;
[[nodiscard]] auto normalized_target_ptr_bits(const llvm::Triple& triple) -> u32;

} // namespace ghoti::target
