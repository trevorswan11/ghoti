#pragma once

#include <stdx/types.hh>

namespace llvm { class Triple; } // namespace llvm

namespace ghoti::target {

// How C passes aggregates under a calling convention, for the conventions ghoti lowers itself
enum class c_abi_model : u8 {
    NONE,
    WIN64,
    SYSV_X86_64,
    AAPCS64,
    DARWIN_AARCH64,
    X86_32,
    AAPCS32,
    AAPCS32_VFP,
    RISCV,
};

// The calling conventions the choice of model depends on
enum class abi_conv : u8 {
    FAST, // ghoti's own, which C never sees
    C,
    X86_64_SYSV,
    WIN64,
    X86_STDCALL,
    X86_FASTCALL,
    ARM_AAPCS,
    ARM_AAPCS_VFP,
    OTHER,
};

// The model `conv` follows on `triple`, `NONE` where ghoti leaves aggregates to LLVM
[[nodiscard]] auto c_abi_model_for(const llvm::Triple& triple, abi_conv conv) -> c_abi_model;

} // namespace ghoti::target
