#include "target/info.hh"

#include <string>
#include <string_view>

#include <llvm/TargetParser/Triple.h>
#include <stdx/option.hh>

#include "target/c_abi.hh"
#include "target/cpu.hh"
#include "target/layout.hh"
#include "target/triple.hh"

namespace ghoti::target {

namespace {

[[nodiscard]] auto format_of(const llvm::Triple& triple) noexcept -> object_format {
    if (triple.isOSBinFormatELF()) { return object_format::ELF; }
    if (triple.isOSBinFormatCOFF()) { return object_format::COFF; }
    if (triple.isOSBinFormatMachO()) { return object_format::MACHO; }
    if (triple.isOSBinFormatWasm()) { return object_format::WASM; }
    return object_format::OTHER;
}

} // namespace

auto target_info::resolve(stdx::option<std::string_view> triple_str) -> target_info {
    const auto triple{resolve_target_triple(triple_str)};
    return {
        .triple     = triple.str(),
        .facts      = target_facts::resolve(triple),
        .layout     = type_layout::resolve(triple),
        .format     = format_of(triple),
        .cpu_family = cpu_feature_family_of(triple),
    };
}

auto c_abi_model_for(const target_info& target, abi_conv conv) -> c_abi_model {
    return c_abi_model_for(llvm::Triple{target.triple}, conv);
}

} // namespace ghoti::target
