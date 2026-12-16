//! The MinGW C runtime ghoti ships for windows-gnu, built from mingw-w64's release tarball as its own build does

const std = @import("std");

const sources = @import("sources.zig");

/// An architecture the runtime is built for, by the folder ghoti looks it up under
const Arch = struct {
    cpu: std.Target.Cpu.Arch,
    dir: []const u8,
    /// `zig dlltool`'s name for the machine
    machine: []const u8,
    /// mingw-w64-crt's folder of `.def` files only this architecture has
    def_dir: []const u8,
    /// `libmingw32.a`, `libmingwex.a`, `libucrt.a`'s objects and `libkernel32.a`'s objects beyond the shared ones
    mingw32: []const []const u8 = &.{},
    mingwex: []const []const u8,
    ucrt: []const []const u8,
    kernel32: []const []const u8,
};

const arches = [_]Arch{
    .{
        .cpu = .x86_64,
        .dir = "x86_64",
        .machine = "i386:x86-64",
        .def_dir = "lib64",
        .mingw32 = &.{"crt/CRT_fp10.c"},
        .mingwex = &sources.libmingwex64,
        .ucrt = &sources.ucrtbase64,
        .kernel32 = &sources.intrincs64,
    },
    .{
        .cpu = .x86,
        .dir = "x86",
        .machine = "i386",
        .def_dir = "lib32",
        .mingw32 = &.{"crt/CRT_fp10.c"},
        .mingwex = &sources.libmingwex32,
        .ucrt = &sources.ucrtbase32,
        .kernel32 = &sources.intrincs32,
    },
    .{
        .cpu = .aarch64,
        .dir = "aarch64",
        .machine = "arm64",
        .def_dir = "libarm64",
        .mingwex = &sources.libmingwexarm64,
        .ucrt = &sources.ucrtbasearm64,
        .kernel32 = &sources.intrincsarm64,
    },
};

/// A static library of mingw-w64-crt's `lib*_LIBRARIES` beyond mingw32, mingwex, ucrt and kernel32
const Library = struct {
    name: []const u8,
    sources: []const []const u8,
    /// Also holds the import stubs of the DLL of the same name, as its `_AR` rule adds them
    imports: bool = false,
    /// mingw-w64-crt's `include`, its `$(extra_include)`
    crt_include: bool = false,
    cflags: []const []const u8 = &.{},
    /// The architectures it is built for, every one when null
    only: ?[]const std.Target.Cpu.Arch = null,
};

/// `generated` stands for `_libm_dummy.c`, which mingw-w64-crt writes at build time
const libm_dummy = "generated";
const no_arm64: []const std.Target.Cpu.Arch = &.{ .x86, .x86_64 };

const libraries = [_]Library{
    .{ .name = "bits", .sources = &.{"libsrc/bits.c"} },
    .{ .name = "shell32", .sources = &.{"libsrc/shell32.c"}, .imports = true },
    .{ .name = "dinput", .sources = &.{ "libsrc/dinput_kbd.c", "libsrc/dinput_joy.c", "libsrc/dinput_joy2.c", "libsrc/dinput_mouse.c", "libsrc/dinput_mouse2.c" }, .imports = true },
    .{ .name = "dinput8", .sources = &.{ "libsrc/dinput_joy.c", "libsrc/dinput_joy2.c", "libsrc/dinput_mouse.c", "libsrc/dinput_mouse2.c", "libsrc/dinput_kbd.c" }, .imports = true },
    .{ .name = "dmoguids", .sources = &.{"libsrc/dmoguids.c"} },
    .{ .name = "dxerr8", .sources = &.{ "libsrc/dxerr8.c", "libsrc/dxerr8w.c" } },
    .{ .name = "dxerr9", .sources = &.{ "libsrc/dxerr9.c", "libsrc/dxerr9w.c" } },
    .{ .name = "msxml2", .sources = &.{"libsrc/msxml2.c"} },
    .{ .name = "msxml6", .sources = &.{"libsrc/msxml6.c"} },
    .{ .name = "mfuuid", .sources = &.{"libsrc/mfuuid.c"} },
    .{ .name = "amstrmid", .sources = &.{"libsrc/amstrmid.c"} },
    .{ .name = "wmcodecdspuuid", .sources = &.{"libsrc/wmcodecdspuuid.c"} },
    .{ .name = "windowscodecs", .sources = &.{"libsrc/windowscodecs.c"}, .imports = true },
    .{ .name = "wbemuuid", .sources = &.{"libsrc/wbemuuid.c"} },
    .{ .name = "dxguid", .sources = &.{"libsrc/dxguid.c"} },
    .{ .name = "locationapi", .sources = &.{"libsrc/locationapi.c"} },
    .{ .name = "sapi", .sources = &.{"libsrc/sapi.c"} },
    .{ .name = "sensorsapi", .sources = &.{"libsrc/sensorsapi.c"} },
    .{ .name = "portabledeviceguids", .sources = &.{"libsrc/portabledeviceguids.c"} },
    .{ .name = "ksuser", .sources = &.{"libsrc/ksuser.c"}, .imports = true },
    .{ .name = "ksguid", .sources = &.{"libsrc/ksuser.c"} },
    .{ .name = "scrnsave", .sources = &.{"libsrc/scrnsave.c"} },
    .{ .name = "scrnsavw", .sources = &.{"libsrc/scrnsave.c"}, .cflags = &.{"-DUNICODE"} },
    .{ .name = "strmiids", .sources = &.{"libsrc/strmiids.c"} },
    .{ .name = "uuid", .sources = &sources.libuuid },
    .{ .name = "wiaguid", .sources = &.{"libsrc/wia-uuid.c"} },
    .{ .name = "gdiplus", .sources = &.{"libsrc/gdiplus.c"}, .imports = true },
    .{ .name = "ws2_32", .sources = &sources.libws2_32, .imports = true },
    .{ .name = "taskschd", .sources = &.{"libsrc/taskschd.c"}, .only = no_arm64 },
    .{ .name = "ntoskrnl", .sources = &.{"libsrc/memcmp.c"}, .imports = true, .only = &.{.x86} },
    .{ .name = "adsiid", .sources = &.{"libsrc/activeds-uuid.c"} },
    .{ .name = "dloadhelper", .sources = &sources.libdloadhelper },
    .{ .name = "delayimp", .sources = &.{} },
    .{ .name = "m", .sources = &.{libm_dummy} },
    .{ .name = "gmon", .sources = &sources.libgmon, .only = no_arm64 },
    .{ .name = "largeint", .sources = &.{"libsrc/largeint.c"} },
    .{ .name = "moldname", .sources = &.{libm_dummy}, .crt_include = true },
    .{ .name = "mingwthrd", .sources = &.{"libsrc/mingwthrd_mt.c"} },
};

/// The ucrt's API sets, merged with the ucrt's own objects into one `libucrt.a`, as `lib-common/ucrt.mri` does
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

/// Win32 DLLs shipped as plain import libraries: the ones gcc links, then ones programs commonly name
const system_dlls = [_][]const u8{
    "advapi32", "ntdll",    "user32",  "gdi32",    "winmm",   "opengl32", "ole32",   "oleaut32",
    "comdlg32", "shlwapi",  "imm32",   "dwmapi",   "version", "bcrypt",   "crypt32", "psapi",
    "dbghelp",  "setupapi", "userenv", "iphlpapi", "secur32",
};

/// mingw-w64-crt's `AM_CFLAGS` with its configure's defaults, and the `config.h` its `DEFS` reads
const crt_cflags: []const []const u8 = &.{
    "-std=gnu99",
    "-fno-builtin",
    "-D_CRTBLD",
    "-D_WIN32_WINNT=0x0f00",
    "-D__MSVCRT_VERSION__=0x600",
    "-D__USE_MINGW_ANSI_STDIO=0",
    "-DHAVE_CONFIG_H",
    "-w",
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
    _ = tree.addCopyDirectory(upstream.path("mingw-w64-libraries/winpthreads/include"), "", .{ .include_extensions = header_files });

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

/// A folder of `<arch>/` runtimes laid out as a gcc toolchain's `lib`: startup objects, libraries, import libraries
pub fn build(b: *std.Build) std.Build.LazyPath {
    if (built) |dir| return dir;
    const upstream = b.dependency("mingw_w64", .{});
    const ctx: Context = .{
        .b = b,
        .crt = upstream.path("mingw-w64-crt"),
        .crt_dir = crtDir(b, upstream),
        .winpthreads = upstream.path("mingw-w64-libraries/winpthreads"),
        .headers = headers(b),
        .crt_config = crtConfig(b, upstream),
        .winpthreads_config = winpthreadsConfig(b, upstream),
        .libm_dummy = b.addWriteFiles().add("_libm_dummy.c", "static int __attribute__((unused)) __mingw_libm_dummy;\n"),
    };
    const files = b.addWriteFiles();
    for (arches) |arch| addArch(ctx, files, arch);
    built = files.getDirectory();
    return built.?;
}

/// What every architecture's libraries are built from
const Context = struct {
    b: *std.Build,
    crt: std.Build.LazyPath,
    /// `crt` as a path the configure step looks for `.def` files under
    crt_dir: []const u8,
    winpthreads: std.Build.LazyPath,
    headers: std.Build.LazyPath,
    crt_config: *std.Build.Step.ConfigHeader,
    winpthreads_config: *std.Build.Step.ConfigHeader,
    libm_dummy: std.Build.LazyPath,
};

/// mingw-w64-crt as a path the configure step can open: under the build root unless the package is elsewhere
fn crtDir(b: *std.Build, upstream: *std.Build.Dependency) []const u8 {
    const root = upstream.builder.root;
    const dir = b.pathJoin(&.{ root.root_dir.path orelse ".", root.sub_path, "mingw-w64-crt" });
    if (std.fs.path.isAbsolute(dir)) return dir;
    return b.root.root_dir.join(b.allocator, &.{dir}) catch @panic("OOM");
}

/// mingw-w64-crt's `config.h`, as its configure writes it for a native-endian Windows toolchain
fn crtConfig(b: *std.Build, upstream: *std.Build.Dependency) *std.Build.Step.ConfigHeader {
    const config = b.addConfigHeader(.{ .style = .{ .autoconf_undef = upstream.path("mingw-w64-crt/config.h.in") } }, .{
        .HAVE_INTTYPES_H = 1,
        .HAVE_STDINT_H = 1,
        .HAVE_STDIO_H = 1,
        .HAVE_STDLIB_H = 1,
        .HAVE_STRINGS_H = 1,
        .HAVE_STRING_H = 1,
        .HAVE_SYS_STAT_H = 1,
        .HAVE_SYS_TYPES_H = 1,
        .HAVE_UNISTD_H = 1,
        .PACKAGE = "mingw-w64-runtime",
        .PACKAGE_BUGREPORT = "mingw-w64-public@lists.sourceforge.net",
        .PACKAGE_NAME = "mingw-w64-runtime",
        .PACKAGE_STRING = "mingw-w64-runtime 4.0b",
        .PACKAGE_TARNAME = "mingw-w64-runtime",
        .PACKAGE_URL = "",
        .PACKAGE_VERSION = "4.0b",
        .STDC_HEADERS = 1,
        .VERSION = "4.0b",
        .__ENABLE_DFP = null,
        .__ENABLE_GLOBBING = 0,
        .__ENABLE_PRINTF128 = null,
        .__ENABLE_REGISTEREDPRINTF = null,
    });
    return config;
}

/// winpthreads' `config.h`, as its configure writes it
fn winpthreadsConfig(b: *std.Build, upstream: *std.Build.Dependency) *std.Build.Step.ConfigHeader {
    return b.addConfigHeader(.{ .style = .{ .autoconf_undef = upstream.path("mingw-w64-libraries/winpthreads/config.h.in") } }, .{
        .HAVE_DLFCN_H = null,
        .HAVE_INTTYPES_H = 1,
        .HAVE_STDINT_H = 1,
        .HAVE_STDIO_H = 1,
        .HAVE_STDLIB_H = 1,
        .HAVE_STRINGS_H = 1,
        .HAVE_STRING_H = 1,
        .HAVE_SYS_STAT_H = 1,
        .HAVE_SYS_TYPES_H = 1,
        .HAVE_UNISTD_H = 1,
        .LT_OBJDIR = ".libs/",
        .PACKAGE = "mingw-w64-winpthreads",
        .PACKAGE_BUGREPORT = "mingw-w64-public@lists.sourceforge.net",
        .PACKAGE_NAME = "mingw-w64-winpthreads",
        .PACKAGE_STRING = "mingw-w64-winpthreads 1.0",
        .PACKAGE_TARNAME = "mingw-w64-winpthreads",
        .PACKAGE_URL = "",
        .PACKAGE_VERSION = "1.0",
        .STDC_HEADERS = 1,
        .VERSION = "1.0",
    });
}

fn addArch(ctx: Context, files: *std.Build.Step.WriteFile, arch: Arch) void {
    const b = ctx.b;
    const target = b.resolveTargetQuery(.{ .cpu_arch = arch.cpu, .os_tag = .windows, .abi = .gnu });

    // `COMPILE64` and the rest build the startup objects with `-D_SYSCRT=1` and `$(extra_include)`
    // https://codeberg.org/ziglang/zig/issues/30702 keeps crt2.o out of function sections
    const startup: []const []const u8 = &.{ "-D_SYSCRT=1", "-fno-function-sections" };
    _ = files.addCopyFile(startupObject(ctx, target, "crt2", "crt/crtexe.c", startup), b.fmt("{s}/crt2.o", .{arch.dir}));
    _ = files.addCopyFile(startupObject(ctx, target, "dllcrt2", "crt/crtdll.c", startup[0..1]), b.fmt("{s}/dllcrt2.o", .{arch.dir}));

    const mingw32 = crtLibrary(ctx, target, "mingw32", concat(b, &.{ &sources.libmingw32, arch.mingw32 }), true, &.{"-D_SYSCRT=1"});
    _ = files.addCopyFile(mingw32, b.fmt("{s}/libmingw32.a", .{arch.dir}));
    const mingwex = concat(b, &.{ &sources.libmingwex, arch.mingwex });
    _ = files.addCopyFile(crtLibrary(ctx, target, "mingwex", mingwex, true, &.{}), b.fmt("{s}/libmingwex.a", .{arch.dir}));

    // `libucrt.a`: the API sets' import stubs, then the ucrt's own objects
    const ucrt_extra = crtLibrary(ctx, target, "ucrt_extra", arch.ucrt, true, &.{"-D__LIBMSVCRT__"});
    const ucrt = merge(b, "libucrt.a");
    for (ucrt_dlls) |dll| ucrt.run.addFileArg(importLibrary(ctx, arch, dll) orelse
        std.debug.panic("mingw-w64 has no .def for {s} on {s}", .{ dll, arch.dir }));
    ucrt.run.addFileArg(ucrt_extra);
    _ = files.addCopyFile(ucrt.output, b.fmt("{s}/libucrt.a", .{arch.dir}));

    const kernel32 = concat(b, &.{ &sources.intrincs, arch.kernel32 });
    _ = files.addCopyFile(withImports(ctx, arch, "kernel32", crtLibrary(ctx, target, "kernel32", kernel32, true, &.{})), b.fmt("{s}/libkernel32.a", .{arch.dir}));

    for (libraries) |library| {
        if (library.only) |only| if (std.mem.indexOfScalar(std.Target.Cpu.Arch, only, arch.cpu) == null) continue;
        var archive = crtLibrary(ctx, target, library.name, library.sources, library.crt_include, library.cflags);
        if (library.imports) archive = withImports(ctx, arch, library.name, archive);
        _ = files.addCopyFile(archive, b.fmt("{s}/lib{s}.a", .{ arch.dir, library.name }));
    }

    _ = files.addCopyFile(winpthreads(ctx, target), b.fmt("{s}/libwinpthread.a", .{arch.dir}));

    for (system_dlls) |dll| {
        const library = importLibrary(ctx, arch, dll) orelse std.debug.panic("mingw-w64 has no .def for {s} on {s}", .{ dll, arch.dir });
        _ = files.addCopyFile(library, b.fmt("{s}/lib{s}.a", .{ arch.dir, dll }));
    }
}

/// One archive `zig ar qcLs` makes from the members of every archive given to `run`
const Merge = struct { run: *std.Build.Step.Run, output: std.Build.LazyPath };

fn merge(b: *std.Build, name: []const u8) Merge {
    const run = b.addSystemCommand(&.{ b.graph.zig_exe, "ar", "qcLs" });
    return .{ .run = run, .output = run.addOutputFileArg(name) };
}

/// `archive` with the import stubs of `dll` ahead of its own objects, as the `_AR` rules build it
fn withImports(ctx: Context, arch: Arch, dll: []const u8, archive: std.Build.LazyPath) std.Build.LazyPath {
    const b = ctx.b;
    const both = merge(b, b.fmt("lib{s}.a", .{dll}));
    both.run.addFileArg(importLibrary(ctx, arch, dll) orelse std.debug.panic("mingw-w64 has no .def for {s} on {s}", .{ dll, arch.dir }));
    both.run.addFileArg(archive);
    return both.output;
}

fn concat(b: *std.Build, lists: []const []const []const u8) []const []const u8 {
    return std.mem.concat(b.allocator, []const u8, lists) catch @panic("OOM");
}

fn module(ctx: Context, target: std.Build.ResolvedTarget) *std.Build.Module {
    const mod = ctx.b.createModule(.{
        .target = target,
        .optimize = .ReleaseFast,
        .link_libc = false,
        .sanitize_c = .off,
        .stack_protector = false,
    });
    mod.addSystemIncludePath(ctx.headers);
    return mod;
}

/// A mingw-w64-crt static library, `crt_include` adding its `$(extra_include)`
fn crtLibrary(
    ctx: Context,
    target: std.Build.ResolvedTarget,
    name: []const u8,
    files: []const []const u8,
    crt_include: bool,
    extra: []const []const u8,
) std.Build.LazyPath {
    const b = ctx.b;
    // An archive with no members, as `libdelayimp.a` is, which the compiler won't link
    if (files.len == 0) return merge(b, b.fmt("lib{s}.a", .{name})).output;

    const mod = module(ctx, target);
    mod.addConfigHeader(ctx.crt_config);
    mod.addIncludePath(ctx.crt);
    if (crt_include) mod.addIncludePath(ctx.crt.path(b, "include"));
    const flags = concat(b, &.{ crt_cflags, extra });
    for (files) |file| {
        const path = if (std.mem.eql(u8, file, libm_dummy)) ctx.libm_dummy else ctx.crt.path(b, file);
        mod.addCSourceFile(.{ .file = path, .flags = flags });
    }
    const lib = b.addLibrary(.{ .name = b.fmt("{s}_{s}", .{ name, @tagName(target.result.cpu.arch) }), .linkage = .static, .root_module = mod });
    return lib.getEmittedBin();
}

fn startupObject(
    ctx: Context,
    target: std.Build.ResolvedTarget,
    name: []const u8,
    file: []const u8,
    extra: []const []const u8,
) std.Build.LazyPath {
    const b = ctx.b;
    const mod = module(ctx, target);
    mod.addConfigHeader(ctx.crt_config);
    mod.addIncludePath(ctx.crt);
    mod.addIncludePath(ctx.crt.path(b, "include"));
    mod.addCSourceFile(.{ .file = ctx.crt.path(b, file), .flags = concat(b, &.{ crt_cflags, extra }) });
    const obj = b.addObject(.{ .name = name, .root_module = mod });
    return obj.getEmittedBin();
}

/// `libwinpthread.a`, as mingw-w64-libraries/winpthreads builds its static library
fn winpthreads(ctx: Context, target: std.Build.ResolvedTarget) std.Build.LazyPath {
    const b = ctx.b;
    const mod = module(ctx, target);
    mod.addConfigHeader(ctx.winpthreads_config);
    mod.addIncludePath(ctx.winpthreads);
    mod.addIncludePath(ctx.winpthreads.path(b, "include"));
    mod.addCSourceFiles(.{
        .root = ctx.winpthreads,
        .files = &sources.winpthreads,
        .flags = &.{ "-DIN_WINPTHREAD", "-D__USE_MINGW_ANSI_STDIO=0", "-DHAVE_CONFIG_H", "-w" },
    });
    const lib = b.addLibrary(.{ .name = b.fmt("winpthread_{s}", .{@tagName(target.result.cpu.arch)}), .linkage = .static, .root_module = mod });
    return lib.getEmittedBin();
}

/// The import library of `dll` on `arch`, from the `.def` (or preprocessed `.def.in`) mingw-w64-crt's rules use
fn importLibrary(ctx: Context, arch: Arch, dll: []const u8) ?std.Build.LazyPath {
    const b = ctx.b;
    const io = b.graph.io;
    const candidates = [_][]const u8{
        b.fmt("{s}/{s}.def", .{ arch.def_dir, dll }),
        b.fmt("{s}/{s}.def.in", .{ arch.def_dir, dll }),
        b.fmt("lib-common/{s}.def", .{dll}),
        b.fmt("lib-common/{s}.def.in", .{dll}),
    };
    const found = for (candidates) |candidate| {
        const full = b.pathJoin(&.{ ctx.crt_dir, candidate });
        if (std.Io.Dir.cwd().access(io, full, .{})) |_| break candidate else |_| {}
    } else return null;

    var def = ctx.crt.path(b, found);
    if (std.mem.endsWith(u8, found, ".def.in")) {
        // As its `%.def: %.def.in` rules do: the target's own preprocessor, with `def-include`
        const pp = b.addSystemCommand(&.{ b.graph.zig_exe, "cc", "-E", "-P", "-x", "c", "-w", "-nostdinc" });
        pp.addArgs(&.{ "-target", b.fmt("{s}-windows-gnu", .{@tagName(arch.cpu)}) });
        pp.addPrefixedDirectoryArg("-I", ctx.crt.path(b, "def-include"));
        pp.addFileArg(def);
        pp.addArg("-o");
        def = pp.addOutputFileArg(b.fmt("{s}.def", .{dll}));
    }

    // `AM_DLLTOOLFLAGS`' `-k` drops the `@n` stdcall suffix on every architecture
    const dlltool = b.addSystemCommand(&.{ b.graph.zig_exe, "dlltool", "-m", arch.machine, "-k", "-d" });
    dlltool.addFileArg(def);
    dlltool.addArg("-l");
    return dlltool.addOutputFileArg(b.fmt("lib{s}.a", .{dll}));
}
