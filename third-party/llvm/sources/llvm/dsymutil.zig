//! https://github.com/llvm/llvm-project/blob/llvmorg-23.1.3/llvm/tools/dsymutil/CMakeLists.txt
const LLVMBuilder = @import("../../LLVMBuilder.zig");
const SynthesizeHeaderConfig = LLVMBuilder.SynthesizeHeaderConfig;

pub const root = "llvm/tools/dsymutil/";

/// Every source but `CFBundle.cpp`, which needs CoreFoundation on macOS and is added per target
pub const sources = [_][]const u8{
    "dsymutil.cpp",
    "BinaryHolder.cpp",
    "DebugMap.cpp",
    "DwarfLinkerForBinary.cpp",
    "MachODebugMapParser.cpp",
    "MachOUtils.cpp",
    "Reproducer.cpp",
    "RelocationMap.cpp",
    "SwiftModule.cpp",
};

/// Reads an app bundle's `Info.plist` through CoreFoundation, so it builds for macOS alone
pub const bundle_source = "CFBundle.cpp";

pub const synthesize_options: SynthesizeHeaderConfig = .{
    .gen_conf = .{
        .name = "DsymutilTableGen",
        .td_file = root ++ "Options.td",
        .instruction = .{ .action = "-gen-opt-parser-defs" },
    },
    .virtual_path = "Options.inc",
};
