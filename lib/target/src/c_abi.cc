#include "target/c_abi.hh"

#include <llvm/TargetParser/Triple.h>

namespace ghoti::target {

auto c_abi_model_for(const llvm::Triple& triple, abi_conv conv) -> c_abi_model {
    // ghoti's own convention is never seen by C, so it keeps LLVM's own lowering
    if (conv == abi_conv::FAST) { return c_abi_model::NONE; }
    if (triple.getArch() == llvm::Triple::x86_64) {
        if (conv == abi_conv::WIN64) { return c_abi_model::WIN64; }
        if (conv == abi_conv::X86_64_SYSV) { return c_abi_model::SYSV_X86_64; }
        return triple.isOSWindows() || triple.isUEFI() ? c_abi_model::WIN64
                                                       : c_abi_model::SYSV_X86_64;
    }
    if (triple.isAArch64()) {
        return triple.isOSDarwin() ? c_abi_model::DARWIN_AARCH64 : c_abi_model::AAPCS64;
    }
    // fastcall and the MCU ABI pass aggregates in registers, which only cdecl and stdcall avoid
    if (triple.getArch() == llvm::Triple::x86) {
        const bool stack_conv{conv == abi_conv::C || conv == abi_conv::X86_STDCALL};
        return stack_conv && !triple.isOSIAMCU() ? c_abi_model::X86_32 : c_abi_model::NONE;
    }
    // Apple and Windows ARM use their own variants (APCS, AAPCS16, Windows AAPCS-VFP)
    if (triple.isARM() || triple.isThumb()) {
        if (triple.isOSDarwin() || triple.isOSBinFormatMachO() || triple.isOSWindows()) {
            return c_abi_model::NONE;
        }
        if (conv == abi_conv::ARM_AAPCS) { return c_abi_model::AAPCS32; }
        if (conv == abi_conv::ARM_AAPCS_VFP) { return c_abi_model::AAPCS32_VFP; }
        if (conv != abi_conv::C) { return c_abi_model::NONE; }
        return triple.isHardFloatABI() ? c_abi_model::AAPCS32_VFP : c_abi_model::AAPCS32;
    }
    if (triple.isRISCV() && conv == abi_conv::C) { return c_abi_model::RISCV; }
    return c_abi_model::NONE;
}

} // namespace ghoti::target
