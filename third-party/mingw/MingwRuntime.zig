//! The MinGW C runtime ghoti ships for windows-gnu, built from the mingw-w64 sources Zig bundles

const std = @import("std");

const sources = @import("sources.zig");

/// An architecture the runtime is built for, by the folder ghoti looks it up under
const Arch = struct {
    cpu: std.Target.Cpu.Arch,
    dir: []const u8,
    /// `zig dlltool`'s name for the machine
    machine: []const u8,
    /// What the `.def.in` files test for the architecture
    define: []const u8,
    /// Where mingw-w64 keeps the `.def` files only this architecture has
    def_dir: []const u8,
};

const arches = [_]Arch{
    .{ .cpu = .x86_64, .dir = "x86_64", .machine = "i386:x86-64", .define = "__x86_64__", .def_dir = "lib64" },
    .{ .cpu = .x86, .dir = "x86", .machine = "i386", .define = "__i386__", .def_dir = "lib32" },
    .{ .cpu = .aarch64, .dir = "aarch64", .machine = "arm64", .define = "__aarch64__", .def_dir = "libarm64" },
};

/// The ucrt's API sets, merged into one `libucrt.a` as gcc's `-lucrt` finds it
const ucrt_dlls = [_][]const u8{
    "api-ms-win-crt-conio-l1-1-0",
    "api-ms-win-crt-convert-l1-1-0",
    "api-ms-win-crt-environment-l1-1-0",
    "api-ms-win-crt-filesystem-l1-1-0",
    "api-ms-win-crt-heap-l1-1-0",
    "api-ms-win-crt-locale-l1-1-0",
    "api-ms-win-crt-math-l1-1-0",
    "api-ms-win-crt-multibyte-l1-1-0",
    "api-ms-win-crt-private-l1-1-0",
    "api-ms-win-crt-process-l1-1-0",
    "api-ms-win-crt-runtime-l1-1-0",
    "api-ms-win-crt-stdio-l1-1-0",
    "api-ms-win-crt-string-l1-1-0",
    "api-ms-win-crt-time-l1-1-0",
    "api-ms-win-crt-utility-l1-1-0",
};

/// Win32 DLLs with an import library each: what Zig always links, then ones programs commonly name
const system_dlls = [_][]const u8{
    "advapi32", "kernel32", "ntdll",    "shell32",  "user32",   "gdi32",   "winmm",    "opengl32",
    "ws2_32",   "ole32",    "oleaut32", "comdlg32", "shlwapi",  "imm32",   "dwmapi",   "version",
    "bcrypt",   "crypt32",  "psapi",    "dbghelp",  "setupapi", "userenv", "iphlpapi", "secur32",
};

var built: ?std.Build.LazyPath = null;
var configured_headers: ?std.Build.LazyPath = null;

/// mingw-w64's headers configured for the ucrt, in one folder as its install lays them out
pub fn headers(b: *std.Build) std.Build.LazyPath {
    if (configured_headers) |dir| return dir;
    const upstream = b.dependency("mingw_w64", .{});
    const tree = b.addWriteFiles();
    const header_files: []const []const u8 = &.{ ".h", ".hxx", ".inl" };
    _ = tree.addCopyDirectory(upstream.path("mingw-w64-headers/include"), "", .{ .include_extensions = header_files });
    _ = tree.addCopyDirectory(upstream.path("mingw-w64-headers/crt"), "", .{ .include_extensions = header_files });
    _ = tree.addCopyDirectory(upstream.path("mingw-w64-headers/ddk/include/ddk"), "ddk", .{ .include_extensions = header_files });

    // As mingw-w64-headers' configure sets them by default for a ucrt toolchain
    const mingw_h = b.addConfigHeader(.{
        .style = .{ .autoconf_at = upstream.path("mingw-w64-headers/crt/_mingw.h.in") },
        .include_path = "_mingw.h",
    }, .{});
    mingw_h.addIdent("DEFAULT_MSVCRT_VERSION", "0xE00");
    mingw_h.addIdent("DEFAULT_WIN32_WINNT", "0xa00");
    _ = tree.addCopyFile(mingw_h.getOutputFile(), "_mingw.h");

    configured_headers = tree.getDirectory();
    return configured_headers.?;
}

/// A folder of `<arch>/` runtimes: startup objects, `libmingw32.a`, `libucrt.a`, DLL import libraries
pub fn build(b: *std.Build) std.Build.LazyPath {
    if (built) |dir| return dir;
    const mingw = zigLib(b, &.{ "libc", "mingw" });
    const files = b.addWriteFiles();
    for (arches) |arch| addArch(b, files, mingw, arch);
    built = files.getDirectory();
    return built.?;
}

/// A path under the `lib` folder of the Zig building ghoti
fn zigLib(b: *std.Build, parts: []const []const u8) []const u8 {
    var all: std.ArrayList([]const u8) = .empty;
    all.append(b.allocator, libDir(b)) catch @panic("OOM");
    all.appendSlice(b.allocator, parts) catch @panic("OOM");
    return b.pathJoin(all.items);
}

/// Zig's `lib` folder: beside the executable in a release archive, `../lib` in Nix, `../lib/zig` in Homebrew
fn libDir(b: *std.Build) []const u8 {
    const bin = std.fs.path.dirname(b.graph.zig_exe) orelse ".";
    const layouts = [_][]const []const u8{ &.{"lib"}, &.{ "..", "lib" }, &.{ "..", "lib", "zig" } };
    for (layouts) |layout| {
        var parts: std.ArrayList([]const u8) = .empty;
        parts.append(b.allocator, bin) catch @panic("OOM");
        parts.appendSlice(b.allocator, layout) catch @panic("OOM");
        const dir = b.pathJoin(parts.items);
        const marker = b.pathJoin(&.{ dir, "std", "std.zig" });
        if (std.Io.Dir.cwd().access(b.graph.io, marker, .{})) |_| return dir else |_| {}
    }
    std.debug.panic("no Zig lib folder found near {s}", .{b.graph.zig_exe});
}

fn addArch(b: *std.Build, files: *std.Build.Step.WriteFile, mingw: []const u8, arch: Arch) void {
    const target = b.resolveTargetQuery(.{ .cpu_arch = arch.cpu, .os_tag = .windows, .abi = .gnu });
    const root: std.Build.LazyPath = .{ .cwd_relative = mingw };
    const zig_headers = zigLib(b, &.{ "libc", "include", "any-windows-any" });

    // As Zig's `addCcArgs` and `addCrtCcArgs` give them
    const base_flags: []const []const u8 = &.{ "-w", "-std=gnu11", "-D__USE_MINGW_ANSI_STDIO=0", "-isystem", zig_headers };
    const crt_flags = std.mem.concat(b.allocator, []const u8, &.{ base_flags, &.{
        "-D__MSVCRT_VERSION__=0x700",
        "-D_CRTBLD",
        "-D_SYSCRT=1",
        "-D_WIN32_WINNT=0x0f00",
        "-DCRTDLL=1",
        "-DHAVE_CONFIG_H",
        "-I",
        b.pathJoin(&.{ mingw, "include" }),
    } }) catch @panic("OOM");

    // https://codeberg.org/ziglang/zig/issues/30702 keeps crt2.o out of function sections
    const crt2_flags = std.mem.concat(b.allocator, []const u8, &.{ crt_flags, &.{"-fno-function-sections"} }) catch @panic("OOM");
    const crt2 = object(b, target, "crt2", root, "crt/crtexe.c", crt2_flags);
    const dllcrt2 = object(b, target, "dllcrt2", root, "crt/crtdll.c", crt_flags);
    _ = files.addCopyFile(crt2, b.fmt("{s}/crt2.o", .{arch.dir}));
    _ = files.addCopyFile(dllcrt2, b.fmt("{s}/dllcrt2.o", .{arch.dir}));

    const mingw32 = b.addLibrary(.{ .name = "mingw32", .linkage = .static, .root_module = module(b, target) });
    const mod = mingw32.root_module;
    mod.addCSourceFiles(.{ .root = root, .files = &sources.generic_sources, .flags = crt_flags });
    if (arch.cpu.isX86()) mod.addCSourceFiles(.{ .root = root, .files = &sources.x86_sources, .flags = crt_flags });
    if (arch.cpu == .x86) mod.addCSourceFiles(.{ .root = root, .files = &sources.x86_32_sources, .flags = crt_flags });
    if (arch.cpu == .aarch64) mod.addCSourceFiles(.{ .root = root, .files = &sources.arm_sources, .flags = crt_flags });
    const winpthreads_flags = std.mem.concat(b.allocator, []const u8, &.{ base_flags, &.{"-DIN_WINPTHREAD"} }) catch @panic("OOM");
    mod.addCSourceFiles(.{ .root = root, .files = &sources.winpthreads_sources, .flags = winpthreads_flags });
    mod.addCSourceFiles(.{ .root = b.path("third-party/mingw/compat"), .files = &sources.compat_sources, .flags = crt_flags });
    _ = files.addCopyFile(mingw32.getEmittedBin(), b.fmt("{s}/libmingw32.a", .{arch.dir}));

    const merge = b.addSystemCommand(&.{ b.graph.zig_exe, "ar", "qcLs" });
    const ucrt = merge.addOutputFileArg("libucrt.a");
    for (ucrt_dlls) |dll| merge.addFileArg(importLibrary(b, mingw, arch, dll) orelse
        std.debug.panic("mingw-w64 has no .def for {s} on {s}", .{ dll, arch.dir }));
    _ = files.addCopyFile(ucrt, b.fmt("{s}/libucrt.a", .{arch.dir}));

    for (system_dlls) |dll| {
        const library = importLibrary(b, mingw, arch, dll) orelse continue;
        _ = files.addCopyFile(library, b.fmt("{s}/lib{s}.a", .{ arch.dir, dll }));
    }
}

fn module(b: *std.Build, target: std.Build.ResolvedTarget) *std.Build.Module {
    return b.createModule(.{
        .target = target,
        .optimize = .ReleaseFast,
        .link_libc = false,
        .sanitize_c = .off,
    });
}

fn object(
    b: *std.Build,
    target: std.Build.ResolvedTarget,
    name: []const u8,
    root: std.Build.LazyPath,
    file: []const u8,
    flags: []const []const u8,
) std.Build.LazyPath {
    const obj = b.addObject(.{ .name = name, .root_module = module(b, target) });
    obj.root_module.addCSourceFile(.{ .file = root.path(b, file), .flags = flags });
    return obj.getEmittedBin();
}

/// The import library of `dll` on `arch` from mingw-w64's `.def` (or preprocessed `.def.in`) for it
fn importLibrary(b: *std.Build, mingw: []const u8, arch: Arch, dll: []const u8) ?std.Build.LazyPath {
    const io = b.graph.io;
    const cwd = std.Io.Dir.cwd();
    const candidates = [_][]const u8{
        b.pathJoin(&.{ mingw, arch.def_dir, b.fmt("{s}.def", .{dll}) }),
        b.pathJoin(&.{ mingw, "lib-common", b.fmt("{s}.def", .{dll}) }),
        b.pathJoin(&.{ mingw, "lib-common", b.fmt("{s}.def.in", .{dll}) }),
    };
    const found = for (candidates) |candidate| {
        if (cwd.access(io, candidate, .{})) |_| break candidate else |_| {}
    } else return null;

    var def: std.Build.LazyPath = .{ .cwd_relative = found };
    if (std.mem.endsWith(u8, found, ".def.in")) {
        // As mingw-w64's own build does: no predefined macros but the architecture's
        const pp = b.addSystemCommand(&.{ b.graph.zig_exe, "cc", "-E", "-P", "-undef", "-x", "c", "-w" });
        pp.addArgs(&.{ b.fmt("-D{s}", .{arch.define}), "-I", b.pathJoin(&.{ mingw, "def-include" }) });
        pp.addFileArg(def);
        pp.addArg("-o");
        def = pp.addOutputFileArg(b.fmt("{s}.def", .{dll}));
    }

    const dlltool = b.addSystemCommand(&.{ b.graph.zig_exe, "dlltool", "-m", arch.machine });
    // 32-bit x86 exports drop the `@n` stdcall suffix, as mingw-w64 builds them
    if (arch.cpu == .x86) dlltool.addArg("-k");
    dlltool.addArg("-d");
    dlltool.addFileArg(def);
    dlltool.addArg("-l");
    return dlltool.addOutputFileArg(b.fmt("lib{s}.a", .{dll}));
}
