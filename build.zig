const std = @import("std");
const builtin = @import("builtin");
const zon = @import("build.zig.zon");

pub const stdx = @import("stdx");
pub const zlib = stdx.zlib;
pub const zstd = stdx.zstd;
const replxx = @import("third-party/replxx.zig");

const CDBGenerator = stdx.CDBGenerator;
const LOCCounter = stdx.LOCCounter;
const RemoveDir = stdx.RemoveDir;

const LLVMBuilder = @import("third-party/llvm/LLVMBuilder.zig");
const ClangBuilder = @import("third-party/llvm/ClangBuilder.zig");
const LLDBuilder = @import("third-party/llvm/LLDBuilder.zig");
const MingwRuntime = @import("third-party/mingw/MingwRuntime.zig");
const SiteBuilder = @import("third-party/go/SiteBuilder.zig");
const licenses = @import("third-party/licenses.zig");
const build_helper = @import("tools/build_helper.zig");

pub fn build(b: *std.Build) !void {
    // Without --release the build is ReleaseSafe, which the suites need, or Debug with -Ddebug
    const debug = b.option(bool, "debug", "Without --release, build ghoti's own code in Debug instead of ReleaseSafe (default: false)") orelse false;
    const requested = b.standardOptimizeOption(.{
        .preferred_optimize_mode = .ReleaseFast,
    });
    const optimize: std.builtin.OptimizeMode = switch (requested) {
        .Debug => if (debug) .Debug else .ReleaseSafe,
        else => requested,
    };

    const profile = b.option(bool, "profile", "Enable chromium tracing") orelse false;
    const profile_fine = b.option(bool, "profile-fine", "With -Dprofile, also trace each token, node, instruction and allocation") orelse false;
    const stdx_dep = b.dependency("stdx", .{
        .target = b.graph.host,
        .optimize = optimize,
        .profile = profile,
        .building_for_dep = true,
        .run_cdb_gen = false,
    });

    // LLVM's assertions cost about half its speed, so only a build that isn't ReleaseFast keeps them
    const llvm: *LLVMBuilder = .init(b, .{ .optimize = switch (optimize) {
        .ReleaseFast => .ReleaseFast,
        else => null,
    } });
    const lld: *LLDBuilder = .init(llvm);
    const clang: *ClangBuilder = .init(llvm);
    const cdb_gen: *CDBGenerator = .init(b);

    var compiler_flags: stdx.ArrayList([]const u8) = .fromSlice(b, &stdx.utils.base_cxx_flags);
    compiler_flags.appendSlice(&.{
        "-DMAGIC_ENUM_RANGE_MAX=255",
        "-DREPLXX_STATIC",
        "-fno-rtti",
        "-DINCBIN_PREFIX=g_",
        "-DINCBIN_STYLE=1",
        "-DINCBIN_SILENCE_BITCODE_WARNING",
        "-DSPDLOG_COMPILED_LIB",
    });
    const dist_flags: []const []const u8 = &.{ "-DNDEBUG", "-DGHOTI_DIST" };

    var package_flags = compiler_flags.clone();
    package_flags.appendSlice(dist_flags);

    var fuzz_flags = compiler_flags.clone();
    fuzz_flags.appendSlice(&.{
        "-DGHOTI_RELEASE",
        "-DGHOTI_FUZZ", // compiles in the hooks that the coverage flag calls
        "-g", // so a failed assertion's stack trace names functions and lines
        "-fsanitize-coverage=trace-pc-guard",
        "-fno-autolink", // off so the coverage flag doesn't pull in a sanitizer runtime, since support has the hooks
    });
    stdx.CDBGenerator.addCdbFlags(b, &compiler_flags.wrapped);
    // `main` opens the trace session only when it sees this define
    if (profile) compiler_flags.append(stdx.builders.stdx_profile_define);
    // The per-token, per-node, per-instruction and per-allocation hooks are stdx's fine ones
    if (profile and profile_fine) compiler_flags.append(stdx.builders.stdx_profile_fine_define);

    switch (optimize) {
        .Debug => compiler_flags.appendSlice(&.{ "-g", "-DGHOTI_DEBUG" }),
        .ReleaseSafe => compiler_flags.appendSlice(&.{"-DGHOTI_RELEASE"}),
        .ReleaseFast, .ReleaseSmall => compiler_flags.appendSlice(dist_flags),
    }

    const install_tests_only = b.option(
        bool,
        "install-tests-only",
        "Install tests without running them; plain `zig build` then also installs them (default: false)",
    ) orelse false;

    const site_builder = try SiteBuilder.init(b, optimize);
    if (site_builder) |site| try site.build();

    var cdb_steps: stdx.ArrayList(*std.Build.Step) = .init(b);
    const artifacts = try addArtifacts(b, .{
        .optimize = optimize,
        .llvm = llvm,
        .lld = lld,
        .clang = clang,
        .cxx_flags = compiler_flags.wrapped.items,
        .cdb_steps = &cdb_steps,
        .install_tests_only = install_tests_only,
        .site_builder = site_builder,
        .stdx_dep = stdx_dep,
        .profile = profile,
    });
    for (cdb_steps.wrapped.items) |cdb_step| cdb_gen.step.dependOn(cdb_step);

    if (artifacts.tests) |tests| {
        const fuzz_stdx_dep = b.dependency("stdx", .{
            .target = b.graph.host,
            .optimize = .ReleaseSafe,
            .building_for_dep = true,
            .run_cdb_gen = false,
        });
        const fuzz_llvm = llvm.clone(.{ .optimize = .ReleaseSafe });
        const fuzz_artifacts = try addArtifacts(b, .{
            .target = b.graph.host,
            .optimize = .ReleaseSafe,
            .llvm = fuzz_llvm,
            .lld = LLDBuilder.init(fuzz_llvm),
            .clang = ClangBuilder.init(fuzz_llvm),
            .cxx_flags = fuzz_flags.wrapped.items,
            .cdb_steps = null,
            .behavior = .standalone,
            .auto_install = false,
            .stdx_dep = fuzz_stdx_dep,
            .kaleidoscope = false,
            .stack_traces = true,
        });
        tests.addFuzzSteps(b, fuzz_artifacts.ghoti);
    }

    const cppcheck = stdx_dep.artifact("cppcheck");
    try addTooling(b, .{
        .analyze_step = if (artifacts.tests) |tests| tests.addAnalyzeStep(b) else null,
        .cdb_gen = cdb_gen,
        .clang = clang,
        .cppcheck = cppcheck,
        .site_builder = site_builder,
    });

    try addPackageStep(b, .{
        .llvm = llvm,
        .cxx_flags = package_flags.wrapped.items,
        .compressor = stdx_dep.artifact("compressor"),
    });
    try addInstallGhotiSteps(b, .{
        .llvm = llvm,
        .cxx_flags = package_flags.wrapped.items,
    });

    // Last, so the keep-list sees every install step. LLVM, LLD and Clang are protected.
    const llvm_root = try b.dependency("llvm", .{}).builder.root.joinString(b.graph.arena, ".");
    _ = try stdx.steps.addPrune(b, .{
        .runner = stdx_dep.artifact("prune"),
        .protected_roots = if (llvm_root.len > 0) &.{llvm_root} else &.{},
        .prune_install = false,
    });

    if (stdx.KcovBuilder.allowedTarget(b.graph.host)) {
        if (artifacts.tests) |tests| try stdx.steps.addCoverage(b, .{
            .curl = stdx_dep.artifact("execurl"),
            .kcov = stdx_dep.artifact("kcov"),
            .run_configs = &.{
                .{
                    .artifact = tests.support_tests,
                    .include_patterns = &.{ ProjectPaths.support.src, ProjectPaths.support.inc },
                },
                .{
                    .artifact = tests.compiler_tests,
                    .include_patterns = &ProjectPaths.compiler_roots,
                },
                .{
                    .artifact = tests.driver_tests,
                    .include_patterns = &.{ ProjectPaths.driver.src, ProjectPaths.driver.inc },
                },
            },
        });
    }
}

pub const ProjectPaths = struct {
    const Project = struct {
        inc: []const u8,
        src: []const u8,
        tests: []const u8,

        pub fn files(self: *const Project, b: *std.Build) ![][]const u8 {
            var counted_files: stdx.ArrayList([]const u8) = .init(b);
            try stdx.utils.collectFilesInto(b, self.inc, .{ .allowed_extensions = &.{".hh"} }, &counted_files);
            try stdx.utils.collectFilesInto(b, self.src, .{ .allowed_extensions = &.{".cc"} }, &counted_files);
            if (self.tests.len > 0) {
                try stdx.utils.collectFilesInto(b, self.tests, .{ .allowed_extensions = &.{ ".hh", ".cc" } }, &counted_files);
            }
            return counted_files.wrapped.items;
        }
    };

    // The compiler's libraries, each `lib/<name>` with `include/<name>`, `src` and its unit tests
    const compiler_lib = struct {
        const syntax = lib("syntax", true);
        const ast = lib("ast", true);
        const types = lib("types", true);
        const target = lib("target", false);
        const module = lib("module", true);
        const gir = lib("gir", true);
        const sema = lib("sema", true);
        const codegen = lib("codegen", true);
        const runtime = lib("runtime", false);

        const all = [_]Project{ syntax, ast, types, target, module, gir, sema, codegen, runtime };

        fn lib(comptime name: []const u8, comptime has_tests: bool) Project {
            return .{
                .inc = "lib/" ++ name ++ "/include/",
                .src = "lib/" ++ name ++ "/src/",
                .tests = if (has_tests) "lib/" ++ name ++ "/tests/" else "",
            };
        }
    };
    // Tests that run the whole pipeline (e2e, the C ABI fixtures) and the helpers every test shares
    const pipeline_tests = "lib/tests/";

    const driver: Project = .{
        .inc = "lib/driver/include/",
        .src = "lib/driver/src/",
        .tests = "lib/driver/tests/",
    };
    const translate_c: Project = .{
        .inc = "lib/translate_c/include/",
        .src = "lib/translate_c/src/",
        .tests = "lib/driver/tests/cmd/translate_c/",
    };
    // Clang's own headers in LLVM's tree
    const clang_headers = "clang/lib/Headers";
    const clang_include = "clang/include";
    const ghoti = "ghoti/main.cc";
    const ghoti_dir = "ghoti/";
    // Where the C++ that clang-tidy checks lives
    const tidied = [_][]const u8{ "lib/", ghoti_dir };
    const stack_trace = "tools/fuzz_stack_trace.zig";

    const support: Project = .{
        .inc = "lib/support/include/",
        .src = "lib/support/src/",
        .tests = "lib/support/tests/",
    };

    pub fn collectToolingPaths(b: *std.Build) !stdx.steps.FmtPaths {
        var cxx_paths: stdx.ArrayList([]const u8) = .init(b);
        for (compiler_lib.all) |project| cxx_paths.appendSlice(try project.files(b));
        try stdx.utils.collectFilesInto(b, pipeline_tests, .{ .allowed_extensions = &.{ ".hh", ".cc" } }, &cxx_paths);
        cxx_paths.appendSlice(try driver.files(b));
        cxx_paths.appendSlice(try support.files(b));
        try stdx.utils.collectFilesInto(b, translate_c.inc, .{ .allowed_extensions = &.{".hh"} }, &cxx_paths);
        try stdx.utils.collectFilesInto(b, translate_c.src, .{ .allowed_extensions = &.{ ".hh", ".cc" } }, &cxx_paths);

        return .{
            .zig = &.{
                "build.zig",
                "build.zig.zon",
                stack_trace,
                "tools/build_helper.zig",
                "tools/clang_tidy.zig",
                site ++ "rebuild.zig",
                third_party ++ "go/SiteBuilder.zig",
            },
            .cxx = cxx_paths.wrapped.items,
        };
    }

    // The builtin module `context.cc` embeds with `INCBIN`
    const builtin_module = "lib/sema/builtin.gh";
    const builtin_embedder = "lib/sema/src/context.cc";
    const builtin_module_dir = "lib/sema/";

    // The generated copy of LLVM's CPU feature tables
    const cpu_tables = "lib/target/src/cpu_tables.inc";
    const cpu_tables_generator = "tools/gen_cpu_tables.cc";

    // The builtin table the docs site renders
    const builtin_table = site ++ "internal/builtins/builtins.json";
    const builtin_table_reader = "lib/syntax/src/builtin_docs.cc";

    // The keyword table the docs site renders
    const keyword_table = site ++ "internal/keywords/keywords.json";
    const keyword_table_reader = "lib/syntax/src/keyword_docs.cc";

    // The attribute table the docs site shares
    const attribute_table = site ++ "internal/attributes/attributes.json";
    const attribute_table_reader = "lib/ast/src/attribute_docs.cc";

    // Header roots each artifact can see, hashed into its dependency stamp
    const support_deps = [_][]const u8{ support.inc, support.src };
    // Every compiler library's header and source root
    const compiler_roots = blk: {
        var roots: [compiler_lib.all.len * 2][]const u8 = undefined;
        for (compiler_lib.all, 0..) |project, i| {
            roots[2 * i] = project.inc;
            roots[2 * i + 1] = project.src;
        }
        break :blk roots;
    };
    const compiler_deps = support_deps ++ compiler_roots;
    // The compiler libraries' unit test roots, for the test executable's dependency stamp
    const compiler_test_roots = blk: {
        var roots: [compiler_lib.all.len][]const u8 = undefined;
        var n: usize = 0;
        for (compiler_lib.all) |project| {
            if (project.tests.len == 0) continue;
            roots[n] = project.tests;
            n += 1;
        }
        break :blk roots[0..n].*;
    };
    const translate_c_deps = support_deps ++ [_][]const u8{ translate_c.inc, translate_c.src };
    const driver_deps = compiler_deps ++ [_][]const u8{ driver.inc, driver.src, translate_c.inc };

    const stdlib = "lib/std/";
    const darwin_sdk = "lib/libc/darwin/";
    const compiler_rt = "lib/compiler_rt/";
    const core = "lib/core/";
    const build_module = "lib/build/";
    pub const stdlib_entry = "lib/std/mod.gh";
    pub const core_entry = "lib/core/mod.gh";
    pub const compiler_rt_entry = "lib/compiler_rt/mod.gh";
    pub const cabi_fixture = "lib/tests/ffi/cabi.c";
    pub const site = "site/";
    const third_party = "third-party/";
};

const TestArtifacts = struct {
    const WebserverTests = struct {
        run: *std.Build.Step.Run,
        install: *std.Build.Step.InstallDir,
    };

    support_tests: *std.Build.Step.Compile = undefined,
    compiler_tests: *std.Build.Step.Compile = undefined,
    driver_tests: *std.Build.Step.Compile = undefined,
    ghoti: *std.Build.Step.Compile = undefined,
    clang_headers: std.Build.LazyPath = undefined,

    // What every test runner is given
    fn baseEnv(self: *const TestArtifacts, b: *std.Build) []const BuildHelper.Pair {
        var env: stdx.ArrayList(BuildHelper.Pair) = .fromSlice(b, &.{
            .{ .name = "GHOTI_STDLIB", .value = .{ .file = b.path(ProjectPaths.stdlib_entry) } },
            .{ .name = "GHOTI_CLANG_INCLUDE", .value = .{ .directory = self.clang_headers } },
            .{ .name = "GHOTI_MINGW_RUNTIME", .value = .{ .directory = MingwRuntime.build(b) } },
        });
        if (b.graph.host.result.os.tag == .windows and b.graph.environ_map.get("GHOTI_TEST_C_INCLUDE") == null) {
            env.append(.{ .name = "GHOTI_TEST_C_INCLUDE", .value = .{ .directory = MingwRuntime.headers(b) } });
        }
        return env.wrapped.items;
    }

    // The base environment with `extra` after it
    fn envWith(self: *const TestArtifacts, b: *std.Build, extra: []const BuildHelper.Pair) []const BuildHelper.Pair {
        return std.mem.concat(b.allocator, BuildHelper.Pair, &.{ self.baseEnv(b), extra }) catch @panic("OOM");
    }

    pub fn configure(
        self: *const TestArtifacts,
        b: *std.Build,
        cdb_steps: ?*stdx.ArrayList(*std.Build.Step),
        install_dir: ?[]const u8,
        install_only: bool,
    ) !void {
        if (cdb_steps) |cdb| {
            cdb.append(&self.support_tests.step);
            cdb.append(&self.compiler_tests.step);
            cdb.append(&self.driver_tests.step);
        }

        const artifacts = [_]*std.Build.Step.Compile{
            self.support_tests,
            self.compiler_tests,
            self.driver_tests,
        };

        const base_env = self.baseEnv(b);
        const test_step = b.step("test", "Run all unit tests");
        // The compiler and driver suites are minutes of independent tests. A language server in one
        // of them uses several threads, so fewer run at once than there are cores
        const cores = std.Thread.getCpuCount() catch 2;
        const shards = b.option(u32, "test-shards", "Processes `test` splits the compiler and driver suites across (default: the cores, at most 16)") orelse @as(u32, @intCast(@max(1, @min(16, cores))));
        const jobs = b.option(u32, "test-jobs", "Processes of those `test` runs at once (default: a quarter of the cores)") orelse @as(u32, @intCast(@max(1, cores / 4)));
        const shard_seed = b.fmt("{d}", .{b.option(u32, "test-seed", "The order `test` shuffles the sharded suites into (default: 1)") orelse 1});
        const SuiteStep = struct { name: []const u8, desc: []const u8 };
        const suite_steps = [_]SuiteStep{
            .{ .name = "test-support", .desc = "Build/run support's unit tests" },
            .{ .name = "test-compiler", .desc = "Build/run compiler unit tests" },
            .{ .name = "test-driver", .desc = "Build/run the driver's unit tests" },
        };
        for (artifacts, suite_steps) |artifact, suite| {
            _ = stdx.utils.ExecutableBehavior.installArtifact(b, artifact, test_step, install_dir, true);

            // Each suite alone, with the same environment `test` gives it
            const suite_step = b.step(suite.name, suite.desc);
            _ = stdx.utils.ExecutableBehavior.installArtifact(b, artifact, suite_step, install_dir, true);
            if (install_only) continue;
            const alone = BuildHelper.runArtifactWithEnv(b, artifact, base_env);
            alone.addPassthruArgs();
            alone.step.dependOn(b.getInstallStep());
            suite_step.dependOn(&alone.step);

            if (artifact == self.support_tests) {
                const run = BuildHelper.runArtifactWithEnv(b, artifact, base_env);
                run.step.dependOn(b.getInstallStep());
                test_step.dependOn(&run.step);
            }
        }
        if (!install_only) {
            const run = BuildHelper.runShardsWithEnv(b, &.{ self.driver_tests, self.compiler_tests }, base_env, .{
                .jobs = jobs,
                .count = @max(1, shards),
                .seed = shard_seed,
            });
            run.step.dependOn(b.getInstallStep());
            test_step.dependOn(&run.step);
        }

        // The ghoti-side suites, each run through `ghoti test` on its library's root
        const GhotiSuite = struct { name: []const u8, root: []const u8, desc: []const u8 };
        const suites = [_]GhotiSuite{
            .{ .name = "std", .root = ProjectPaths.stdlib_entry, .desc = "the standard library" },
            .{ .name = "core", .root = ProjectPaths.core_entry, .desc = "core" },
            .{ .name = "compiler-rt", .root = ProjectPaths.compiler_rt_entry, .desc = "compiler_rt" },
        };
        const ghoti_step = b.step("test-ghoti", "Run the std, core and compiler_rt tests with `ghoti test`");
        for (suites) |suite| {
            const run = BuildHelper.runArtifactWithEnv(b, self.ghoti, base_env);
            run.addArg("test");
            run.addFileArg2(b.path(suite.root), .{ .make_absolute = true });
            run.has_side_effects = true;
            const step = b.step(b.fmt("test-ghoti-{s}", .{suite.name}), b.fmt("Run {s}'s tests with `ghoti test`", .{suite.desc}));
            step.dependOn(&run.step);
            ghoti_step.dependOn(&run.step);
            if (!install_only) test_step.dependOn(&run.step);
        }

        // The ghoti-side suites under shuffled field orders, to find code that depends on them
        const layout_seeds = [_][]const u8{ "1", "2", "3", "4", "5" };
        const layout_step = b.step("test-layout-seeds", "Run the std, core, and compiler_rt tests with fields shuffled by several `--randomize-layout` seeds");
        for (suites) |suite| {
            for (layout_seeds) |seed| {
                const run = BuildHelper.runArtifactWithEnv(b, self.ghoti, base_env);
                run.addArg("test");
                run.addFileArg2(b.path(suite.root), .{ .make_absolute = true });
                run.addArg(b.fmt("--randomize-layout={s}", .{seed}));
                run.has_side_effects = true;
                layout_step.dependOn(&run.step);
            }
        }

        // The differential suite over every type and boundary value: slow, for release prep
        const full = BuildHelper.runArtifactWithEnv(b, self.compiler_tests, self.envWith(b, &.{
            .{ .name = "GHOTI_DIFF_FULL", .value = .{ .string = "1" } },
        }));
        full.addArgs(&.{ "-#", "[#test_semantics_differential]" });
        full.has_side_effects = true;
        const full_step = b.step("test-semantics", "Run the compile-time vs runtime differential suite over every type and boundary value");
        full_step.dependOn(&full.step);

        // The language server's answers over all of std: slow, for changes to the index or rename
        const lsp_std = BuildHelper.runArtifactWithEnv(b, self.driver_tests, base_env);
        lsp_std.addArg("[.lsp-std]");
        lsp_std.has_side_effects = true;
        const lsp_std_step = b.step("test-lsp-std", "Check the language server's hover, definitions and renames over all of std");
        lsp_std_step.dependOn(&lsp_std.step);

        // Edit scripts over a workspace that reads much of std, each revision also analyzed afresh
        const lsp_incremental = BuildHelper.runArtifactWithEnv(b, self.driver_tests, base_env);
        lsp_incremental.addArg("[.lsp-incremental]");
        lsp_incremental.has_side_effects = true;
        const lsp_incremental_step = b.step("test-lsp-incremental", "Check the language server's layered analyses against fresh ones over scripted edits (use --release)");
        lsp_incremental_step.dependOn(&lsp_incremental.step);

        // A long editing session over the repo, failing if the server's memory keeps climbing
        const soak_minutes = b.option(u32, "soak-minutes", "How long soak-lsp edits for (default: 120)") orelse 120;
        const soak = BuildHelper.runArtifactWithEnv(b, self.driver_tests, self.envWith(b, &.{
            .{ .name = "GHOTI_REPO_ROOT", .value = .{ .directory = b.path(".") } },
            .{ .name = "GHOTI_SOAK_MINUTES", .value = .{ .string = b.fmt("{d}", .{soak_minutes}) } },
        }));
        soak.addArg("[.lsp-soak]");
        soak.has_side_effects = true;
        soak.step.dependOn(b.getInstallStep());
        const soak_step = b.step("soak-lsp", "Edit with the language server for -Dsoak-minutes, failing if its memory keeps growing (use --release)");
        soak_step.dependOn(&soak.step);

        // The language server's latency, held to a baseline kept in zig-out/bench-lsp
        const bench_record = b.option(bool, "bench-record", "Make this bench-lsp run the baseline later runs are held to") orelse false;
        const bench_budget = b.option([]const u8, "bench-budget", "Also hold bench-lsp to the plan's budgets after a phase: none, phase1 or phase2 (default: none)") orelse "none";
        const bench = BuildHelper.runArtifactWithEnv(b, self.driver_tests, self.envWith(b, &.{
            .{ .name = "GHOTI_REPO_ROOT", .value = .{ .directory = b.path(".") } },
            .{ .name = "GHOTI_BENCH_RECORD", .value = .{ .string = if (bench_record) "1" else "0" } },
            .{ .name = "GHOTI_BENCH_BUDGET", .value = .{ .string = bench_budget } },
        }));
        bench.addArg("[.bench-lsp]");
        bench.has_side_effects = true;
        bench.step.dependOn(b.getInstallStep());
        const bench_step = b.step("bench-lsp", "Measure the language server's latency against this machine's baseline");
        bench_step.dependOn(&bench.step);

        // Otherwise `zig build -Dinstall-tests-only=true` silently leaves stale test binaries behind
        if (install_only) b.getInstallStep().dependOn(test_step);
    }

    /// `ghoti analyze` over every declaration of the ghoti-side libraries, for each OS they support
    pub fn addAnalyzeStep(self: *const TestArtifacts, b: *std.Build) *std.Build.Step {
        const step = b.step("analyze", "Check every declaration of std, core and compiler_rt with `ghoti analyze`");
        // One file of std alone too, as a program that imports std reaches only some of it
        const roots = [_][]const u8{ ProjectPaths.stdlib_entry, "lib/std/sort/mod.gh", ProjectPaths.core_entry, ProjectPaths.compiler_rt_entry };
        const targets = [_][]const u8{ "x86_64-windows-gnu", "x86_64-linux-gnu", "aarch64-linux-gnu", "aarch64-apple-darwin" };
        for (roots) |root| {
            for (targets) |target| {
                const run = BuildHelper.runArtifactWithEnv(b, self.ghoti, self.baseEnv(b));
                run.addArgs(&.{ "analyze", "--test", "--target", target });
                run.addFileArg2(b.path(root), .{ .make_absolute = true });
                run.has_side_effects = true;
                step.dependOn(&run.step);
            }
        }
        return step;
    }

    // The fuzzing steps, never part of `test`. The program fuzzers drive `fuzz_ghoti`, a build with
    // assertions, the GIR verifier and edge coverage
    pub fn addFuzzSteps(self: *const TestArtifacts, b: *std.Build, fuzz_ghoti: *std.Build.Step.Compile) void {
        const fuzz_minutes = b.option(u32, "fuzz-minutes", "Time budget for the fuzz steps (default: 20)") orelse 20;
        const fuzz_dir = b.option([]const u8, "fuzz-dir", "Where the fuzz steps keep their corpus and crashes (default: zig-out/fuzz)");
        const fuzz_replay = b.option([]const u8, "fuzz-replay", "Rerun every .gh file in this directory through fuzz-crash instead of mutating");
        const fuzz_case = b.option([]const u8, "fuzz-case", "The crashing .gh file or .lsp session fuzz-reduce shrinks");

        // Random-seed differential rounds for a time budget
        const semantics = BuildHelper.runArtifactWithEnv(b, self.compiler_tests, self.envWith(b, &.{
            .{ .name = "GHOTI_DIFF_FUZZ_MINUTES", .value = .{ .string = b.fmt("{d}", .{fuzz_minutes}) } },
        }));
        semantics.addArg("[.fuzz-semantics]");
        semantics.has_side_effects = true;
        const semantics_step = b.step("fuzz-semantics", "Check compile-time folding against runtime results on random operands");
        semantics_step.dependOn(&semantics.step);

        // Its own name gives it its own pdb beside it, which its stack traces read
        const fuzz_name = b.fmt("ghoti-fuzz{s}", .{fuzz_ghoti.rootModuleTarget().exeFileExt()});
        fuzz_ghoti.name = "ghoti-fuzz";
        fuzz_ghoti.out_filename = fuzz_name;
        const install_fuzz_ghoti = b.addInstallArtifact(fuzz_ghoti, .{});

        const Runner = struct {
            name: []const u8,
            filter: []const u8,
            desc: []const u8,
        };
        const runners = [_]Runner{
            .{
                .name = "fuzz-crash",
                .filter = if (fuzz_replay != null) "[.fuzz-replay]" else "[.fuzz-crash]",
                .desc = "Evolve a corpus of programs by coverage, reporting the ones that crash ghoti",
            },
            .{
                .name = "fuzz-lsp",
                .filter = "[.fuzz-lsp]",
                .desc = "Feed random edits and requests to the language server, reporting the sessions that crash it",
            },
            .{
                .name = "fuzz-reduce",
                .filter = "[.fuzz-reduce]",
                .desc = "Shrink the crashing program -Dfuzz-case names while it keeps crashing the same way",
            },
        };
        for (runners) |runner| {
            var env: stdx.ArrayList(BuildHelper.Pair) = .fromSlice(b, self.envWith(b, &.{
                .{ .name = "GHOTI_REPO_ROOT", .value = .{ .directory = b.path(".") } },
                .{ .name = "GHOTI", .value = .{ .artifact = fuzz_ghoti } },
                .{ .name = "GHOTI_FUZZ_MINUTES", .value = .{ .string = b.fmt("{d}", .{fuzz_minutes}) } },
                .{ .name = "GHOTI_FUZZ_DIR", .value = .{ .string = absoluteFromRoot(b, fuzz_dir orelse "zig-out/fuzz") } },
            }));
            if (fuzz_replay) |dir| env.append(.{ .name = "GHOTI_FUZZ_REPLAY", .value = .{ .string = absoluteFromRoot(b, dir) } });
            if (fuzz_case) |file| env.append(.{ .name = "GHOTI_FUZZ_CASE", .value = .{ .string = absoluteFromRoot(b, file) } });
            const run = BuildHelper.runArtifactWithEnv(b, self.driver_tests, env.wrapped.items);
            run.addArg(runner.filter);
            run.has_side_effects = true;
            run.step.dependOn(&install_fuzz_ghoti.step);
            b.step(runner.name, runner.desc).dependOn(&run.step);
        }
    }
};

/// Runs `tools/build_helper.zig`, for steps that need paths only known once the build runs
pub const BuildHelper = struct {
    var tool: ?*std.Build.Step.Compile = null;

    pub const Value = union(enum) {
        string: []const u8,
        file: std.Build.LazyPath,
        directory: std.Build.LazyPath,
        artifact: *std.Build.Step.Compile,
    };

    pub const Pair = struct {
        name: []const u8,
        value: Value,
        suffix: []const u8 = "",
    };

    fn compile(b: *std.Build) *std.Build.Step.Compile {
        if (tool) |t| return t;
        tool = b.addExecutable(.{
            .name = "build_helper",
            .root_module = b.createModule(.{
                .root_source_file = b.path("tools/build_helper.zig"),
                .target = b.graph.host,
                .optimize = .Debug,
            }),
        });
        return tool.?;
    }

    fn addPair(run: *std.Build.Step.Run, pair: Pair) void {
        const b = run.step.owner;
        const options: std.Build.Step.Run.PathArgOptions = .{
            .prefix = b.fmt("{s}=", .{pair.name}),
            .suffix = pair.suffix,
            .make_absolute = true,
        };
        switch (pair.value) {
            .string => |s| run.addArg(b.fmt("{s}={s}{s}", .{ pair.name, s, pair.suffix })),
            .file => |path| run.addFileArg2(path, options),
            .directory => |path| run.addDirectoryArg2(path, options),
            .artifact => |artifact| run.addArtifactArg2(artifact, options),
        }
    }

    /// Runs `exe` with `env` added to its environment
    pub fn runWithEnv(b: *std.Build, exe: std.Build.LazyPath, env: []const Pair) *std.Build.Step.Run {
        const run = b.addRunArtifact(compile(b));
        run.addArg("env");
        for (env) |pair| addPair(run, pair);
        run.addArg("--");
        run.addFileArg2(exe, .{ .make_absolute = true });
        return run;
    }

    pub fn runArtifactWithEnv(b: *std.Build, exe: *std.Build.Step.Compile, env: []const Pair) *std.Build.Step.Run {
        return runWithEnv(b, exe.getEmittedBin(), env);
    }

    const Shards = struct { jobs: u32, count: u32, seed: []const u8 };

    /// Runs each of `exes` split into shards, several at once, with `env` added to their environment
    pub fn runShardsWithEnv(b: *std.Build, exes: []const *std.Build.Step.Compile, env: []const Pair, shards: Shards) *std.Build.Step.Run {
        const run = b.addRunArtifact(compile(b));
        run.addArgs(&.{
            "shards",
            b.fmt("--jobs={d}", .{shards.jobs}),
            b.fmt("--count={d}", .{shards.count}),
            b.fmt("--seed={s}", .{shards.seed}),
        });
        for (env) |pair| addPair(run, pair);
        run.addArg("--");
        for (exes) |exe| run.addFileArg2(exe.getEmittedBin(), .{ .make_absolute = true });
        return run;
    }

    /// An include directory holding `include_path` that defines each name as a string literal
    pub fn header(b: *std.Build, include_path: []const u8, defines: []const Pair) std.Build.LazyPath {
        const run = b.addRunArtifact(compile(b));
        run.addArg("header");
        const dir = run.addOutputDirectoryArg("include");
        run.addArg(include_path);
        for (defines) |pair| addPair(run, pair);
        return dir;
    }

    /// A run of the helper's command `name`
    pub fn command(b: *std.Build, name: []const u8) *std.Build.Step.Run {
        const helper = b.addRunArtifact(compile(b));
        helper.addArg(name);
        return helper;
    }

    /// An include directory holding `include_path` that defines a string per file named after it
    pub fn bundle(b: *std.Build, include_path: []const u8, files: []const std.Build.LazyPath) std.Build.LazyPath {
        const run = b.addRunArtifact(compile(b));
        run.addArg("bundle");
        const dir = run.addOutputDirectoryArg("include");
        run.addArg(include_path);
        for (files) |file| run.addFileArg2(file, .{ .make_absolute = true });
        return dir;
    }

    pub fn attributeRows(b: *std.Build, include_path: []const u8, table: std.Build.LazyPath) std.Build.LazyPath {
        const run = b.addRunArtifact(compile(b));
        run.addArg("attributes");
        const dir = run.addOutputDirectoryArg("include");
        run.addArg(include_path);
        run.addFileArg2(table, .{ .make_absolute = true });
        return dir;
    }

    pub fn keywordRows(b: *std.Build, include_path: []const u8, table: std.Build.LazyPath) std.Build.LazyPath {
        const run = b.addRunArtifact(compile(b));
        run.addArg("keywords");
        const dir = run.addOutputDirectoryArg("include");
        run.addArg(include_path);
        run.addFileArg2(table, .{ .make_absolute = true });
        return dir;
    }

    pub fn builtinRows(b: *std.Build, include_path: []const u8, table: std.Build.LazyPath) std.Build.LazyPath {
        const run = b.addRunArtifact(compile(b));
        run.addArg("builtins");
        const dir = run.addOutputDirectoryArg("include");
        run.addArg(include_path);
        run.addFileArg2(table, .{ .make_absolute = true });
        return dir;
    }
};

/// Absolute path of `sub_path`, relative to the build root unless already absolute
fn absoluteFromRoot(b: *std.Build, sub_path: []const u8) []const u8 {
    if (std.fs.path.isAbsolute(sub_path)) return sub_path;
    const root = b.root.root_dir.handle.realPathFileAlloc(b.graph.io, ".", b.graph.arena) catch |err|
        std.debug.panic("unable to resolve the build root: {t}", .{err});
    return b.pathJoin(&.{ root, sub_path });
}

const version_str = zon.version;
const version = std.SemanticVersion.parse(version_str) catch @compileError("Malformed version");

fn addArtifacts(
    b: *std.Build,
    config: struct {
        target: ?std.Build.ResolvedTarget = null,
        optimize: std.builtin.OptimizeMode,
        llvm: *LLVMBuilder,
        lld: *LLDBuilder,
        clang: *ClangBuilder,
        cxx_flags: []const []const u8,
        cdb_steps: ?*stdx.ArrayList(*std.Build.Step),
        behavior: ?stdx.utils.ExecutableBehavior = null,
        auto_install: bool = true,
        packaging: bool = false,
        install_tests_only: bool = true,
        site_builder: ?*SiteBuilder = null,
        stdx_dep: *std.Build.Dependency,
        profile: bool = false,
        // False for a second host build, since kaleidoscope's options can only be declared once
        kaleidoscope: bool = true,
        // Whether `std::terminate`, as a failed assertion, prints a stack trace first
        stack_traces: bool = false,
    },
) !struct {
    libsupport: *std.Build.Step.Compile,
    libcompiler: *std.Build.Step.Compile,
    libdriver: *std.Build.Step.Compile,
    ghoti: *std.Build.Step.Compile,
    tests: ?TestArtifacts,
} {
    const target = config.target orelse b.graph.host;
    const config_h = b.addConfigHeader(.{ .include_path = "ghoti/config.h" }, .{
        .GHOTI_VERSION_STR = version_str,
        .GHOTI_VERSION_MAJOR = @as(i64, version.major),
        .GHOTI_VERSION_MINOR = @as(i64, version.minor),
        .GHOTI_VERSION_PATCH = @as(i64, version.patch),
        .GHOTI_VERSION_PRE = version.pre orelse "",
        .GHOTI_STDLIB_ENV = "GHOTI_STDLIB",
        .GHOTI_STDLIB_MAX_SEARCH_DEPTH = 5,
        .GHOTI_UNKNOWN_ERROR =
        \\Something went wrong internally that isn't reported through an error message.
        \\Submit a bug report by opening an issue at https://github.com/trevorswan11/ghoti/issues/new/choose
        ,
        .GHOTI_ISSUES_URL = "https://github.com/trevorswan11/ghoti/issues/new/choose",
        .GHOTI_GIT_INFO = if (config.packaging) stdx.utils.getGitInfo(b) else "dev",
        .GHOTI_BUILD_MODE = @tagName(config.optimize),
        .GHOTI_WINDOWS = target.result.os.tag == .windows,
        .GHOTI_LINUX = target.result.os.tag == .linux,
        .GHOTI_APPLE = target.result.os.tag == .macos,
        .GHOTI_ASM_HOST_X86_64 = target.result.cpu.arch == .x86_64,
        .GHOTI_ASM_HOST_AARCH64 = target.result.cpu.arch == .aarch64,
    });
    const libstdx = config.stdx_dep.artifact("stdx");
    const building_for_host = config.target == null;

    const cli11 = b.dependency("cli11", .{});
    const cli11_inc = cli11.path("include");

    const boost_int128 = b.dependency("boost_int128", .{});
    const boost_int128_inc = boost_int128.path("include");

    const incbin = b.dependency("incbin", .{});
    const incbin_inc = incbin.path(".");

    const replxx_dep = replxx.build(b, .{
        .target = target,
        .optimize = config.optimize,
    });

    // Shared core functionality
    const libsupport = b.addLibrary(.{
        .name = "support",
        .root_module = stdx.utils.createModule(b, .{
            .target = target,
            .optimize = config.optimize,
            .include_paths = &.{b.path(ProjectPaths.support.inc)},
            .system_include_paths = &.{ boost_int128_inc, incbin_inc },
            .cxx = .{
                .files = try stdx.utils.collectFiles(b, ProjectPaths.support.src, .{}),
                .flags = config.cxx_flags,
            },
            .config_headers = &.{config_h},
            .link_libraries = &.{ replxx_dep.artifact, libstdx },
        }),
    });
    if (config.auto_install) b.installArtifact(libsupport);
    try stdx.DepStamp.add(b, libsupport, &ProjectPaths.support_deps);
    if (config.cdb_steps) |cdb_steps| cdb_steps.append(&libsupport.step);

    // LLVM is compiled from source because I like burning compute or something
    config.llvm.build(.{
        .target = target,
        .behavior = if (config.packaging or !config.kaleidoscope)
            .package
        else
            .{ .allow_kaleidoscope = config.auto_install },
    });
    config.lld.build();
    config.clang.build();

    const name_tables_inc = try nameTablesInclude(b);

    // LLVM and lld, for the libraries that call into them
    const llvm_includes = config.llvm.allIncludePaths();
    const llvm_artifacts = config.llvm.allTargetArtifacts();
    const lld_includes = config.lld.allIncludePaths();
    const lld_artifacts = config.lld.allArtifacts();

    var compiler_system_includes: stdx.ArrayList(std.Build.LazyPath) = .fromSlice(b, llvm_includes.includes);
    compiler_system_includes.appendSlice(lld_includes.includes);
    compiler_system_includes.appendSlice(&.{ boost_int128_inc, incbin_inc });
    var compiler_config_headers: stdx.ArrayList(*std.Build.Step.ConfigHeader) = .fromSlice(b, llvm_includes.config_headers);
    compiler_config_headers.appendSlice(lld_includes.config_headers);
    compiler_config_headers.append(config_h);
    var compiler_link_libraries: stdx.ArrayList(*std.Build.Step.Compile) = .fromSlice(b, llvm_artifacts);
    compiler_link_libraries.appendSlice(lld_artifacts);
    compiler_link_libraries.append(libsupport);

    // Every compiler library's header root, for what sits above all of them
    var compiler_include_paths: stdx.ArrayList(std.Build.LazyPath) = .init(b);
    for (ProjectPaths.compiler_lib.all) |project| compiler_include_paths.append(b.path(project.inc));
    compiler_include_paths.append(name_tables_inc);

    // A library of its own, so a changed table recompiles one file and not the compiler
    const libdoc_tables = b.addLibrary(.{
        .name = "doc_tables",
        .root_module = stdx.utils.createModule(b, .{
            .target = target,
            .optimize = config.optimize,
            .include_paths = &.{
                b.path(ProjectPaths.compiler_lib.syntax.inc),
                b.path(ProjectPaths.compiler_lib.ast.inc),
                name_tables_inc,
                b.path(ProjectPaths.support.inc),
                BuildHelper.builtinRows(b, "ghoti/builtin_rows.inc", b.path(ProjectPaths.builtin_table)),
                BuildHelper.keywordRows(b, "ghoti/keyword_rows.inc", b.path(ProjectPaths.keyword_table)),
                BuildHelper.attributeRows(b, "ghoti/attribute_rows.inc", b.path(ProjectPaths.attribute_table)),
            },
            .system_include_paths = &.{ boost_int128_inc, incbin_inc },
            .config_headers = &.{config_h},
            .link_libraries = &.{libstdx},
            .cxx = .{
                .files = &.{ ProjectPaths.builtin_table_reader, ProjectPaths.keyword_table_reader, ProjectPaths.attribute_table_reader },
                .flags = config.cxx_flags,
            },
        }),
    });
    try stdx.DepStamp.add(b, libdoc_tables, &ProjectPaths.compiler_deps);
    if (config.auto_install) b.installArtifact(libdoc_tables);
    if (config.cdb_steps) |cdb_steps| cdb_steps.append(&libdoc_tables.step);

    // One library per directory, each compiled against only the headers of the libraries below it
    const lib_paths = ProjectPaths.compiler_lib;
    const shared: CompilerLibraryShared = .{
        .target = target,
        .optimize = config.optimize,
        .cxx_flags = config.cxx_flags,
        .auto_install = config.auto_install,
        .cdb_steps = config.cdb_steps,
        .name_tables_inc = name_tables_inc,
        .plain_system_includes = &.{ boost_int128_inc, incbin_inc },
        .llvm_system_includes = compiler_system_includes.wrapped.items,
        .config_h = config_h,
        .llvm_config_headers = compiler_config_headers.wrapped.items,
        .llvm_link_libraries = compiler_link_libraries.wrapped.items,
        .libsupport = libsupport,
        .libstdx = libstdx,
    };
    const libsyntax = try addCompilerLibrary(b, shared, .{
        .name = "syntax",
        .project = lib_paths.syntax,
        .visible = &.{},
        .deps = &.{libdoc_tables},
        .dropped = &.{ ProjectPaths.builtin_table_reader, ProjectPaths.keyword_table_reader },
    });
    const libast = try addCompilerLibrary(b, shared, .{
        .name = "ast",
        .project = lib_paths.ast,
        .visible = &.{lib_paths.syntax},
        .deps = &.{libsyntax},
        .dropped = &.{ProjectPaths.attribute_table_reader},
    });
    const libtypes = try addCompilerLibrary(b, shared, .{
        .name = "types",
        .project = lib_paths.types,
        .visible = &.{ lib_paths.syntax, lib_paths.ast },
        .deps = &.{libast},
    });
    // `type_layout` still asks LLVM's data layout, until ghoti owns its target tables
    const libtarget = try addCompilerLibrary(b, shared, .{
        .name = "target",
        .project = lib_paths.target,
        .visible = &.{},
        .deps = &.{},
        .llvm = true,
    });
    const libmodule = try addCompilerLibrary(b, shared, .{
        .name = "module",
        .project = lib_paths.module,
        .visible = &.{ lib_paths.syntax, lib_paths.ast, lib_paths.types },
        .deps = &.{libtypes},
    });
    const libgir = try addCompilerLibrary(b, shared, .{
        .name = "gir",
        .project = lib_paths.gir,
        .visible = &.{ lib_paths.syntax, lib_paths.ast, lib_paths.types, lib_paths.target, lib_paths.module },
        .deps = &.{ libmodule, libtarget },
    });
    // Reads everything about the target from `target`, so no LLVM header is in its reach
    const libsema = try addCompilerLibrary(b, shared, .{
        .name = "sema",
        .project = lib_paths.sema,
        .visible = &.{ lib_paths.syntax, lib_paths.ast, lib_paths.types, lib_paths.target, lib_paths.module, lib_paths.gir },
        .deps = &.{libgir},
        .dropped = &.{ProjectPaths.builtin_embedder},
    });
    var embedder_flags: stdx.ArrayList([]const u8) = .fromSlice(b, try builtinEmbedderFlags(b, config.cxx_flags));
    // `INCBIN` finds the builtin module beside sema's sources
    embedder_flags.appendSlice(&.{ "-I", absoluteFromRoot(b, ProjectPaths.builtin_module_dir) });
    libsema.root_module.addCSourceFile(.{
        .file = b.path(ProjectPaths.builtin_embedder),
        .flags = embedder_flags.wrapped.items,
        .language = .cpp,
    });
    const libcodegen = try addCompilerLibrary(b, shared, .{
        .name = "codegen",
        .project = lib_paths.codegen,
        .visible = &.{ lib_paths.syntax, lib_paths.ast, lib_paths.types, lib_paths.target, lib_paths.module, lib_paths.gir, lib_paths.sema },
        .deps = &.{libsema},
        .llvm = true,
    });
    const libruntime = try addCompilerLibrary(b, shared, .{
        .name = "runtime",
        .project = lib_paths.runtime,
        .visible = &.{ lib_paths.syntax, lib_paths.ast, lib_paths.types, lib_paths.target, lib_paths.module, lib_paths.gir, lib_paths.sema, lib_paths.codegen },
        .deps = &.{libcodegen},
        .llvm = true,
    });
    // The whole compiler, through the library at its top
    const libcompiler = libruntime;

    // Reads C headers through clang, which only this library's sources see
    const libtranslate_c = blk: {
        const clang = config.clang;
        const clang_includes = clang.allIncludePaths();
        var system_includes: stdx.ArrayList(std.Build.LazyPath) = .init(b);
        system_includes.appendSlice(llvm_includes.includes);
        system_includes.appendSlice(clang_includes.includes);
        var config_headers: stdx.ArrayList(*std.Build.Step.ConfigHeader) = .init(b);
        config_headers.appendSlice(llvm_includes.config_headers);
        config_headers.appendSlice(clang_includes.config_headers);
        config_headers.append(config_h);

        const parts = &clang.clang_artifacts;
        const lib = b.addLibrary(.{
            .name = "translate_c",
            .root_module = stdx.utils.createModule(b, .{
                .target = target,
                .optimize = config.optimize,
                .include_paths = &.{ b.path(ProjectPaths.translate_c.inc), b.path(ProjectPaths.support.inc) },
                .system_include_paths = system_includes.wrapped.items,
                .config_headers = config_headers.wrapped.items,
                .link_libraries = &.{
                    parts.codegen,
                    parts.frontend.core_lib,
                    parts.serialization.core_lib,
                    parts.parse.core_lib,
                    parts.sema.core_lib,
                    parts.analysis_lifetime_safety,
                    parts.analysis,
                    parts.edit,
                    parts.ast.core_lib,
                    parts.api_notes,
                    parts.lex,
                    parts.options.core_lib,
                    parts.basic.core_lib,
                    parts.support,
                    config.llvm.target_artifacts.support,
                    config.llvm.target_artifacts.target_backends.parser.core_lib,
                    config.llvm.target_artifacts.windows_support.driver,
                    libsupport,
                    libstdx,
                },
                .cxx = .{
                    .files = try stdx.utils.collectFiles(b, ProjectPaths.translate_c.src, .{}),
                    .flags = config.cxx_flags,
                },
            }),
        });
        if (config.auto_install) b.installArtifact(lib);
        try stdx.DepStamp.add(b, lib, &ProjectPaths.translate_c_deps);
        if (config.cdb_steps) |cdb_steps| cdb_steps.append(&lib.step);

        // Clang's own headers (`stddef.h`, `stdarg.h`), found as `lib/clang/include` at run time
        if (config.auto_install) {
            const headers = b.addInstallDirectory(.{
                .source_dir = clangHeaders(b, clang.metadata.root),
                .install_dir = .lib,
                .install_subdir = ProjectPaths.clang_include,
            });
            b.getInstallStep().dependOn(&headers.step);
            // A library is linked by whatever reads a header, which then finds them installed
            lib.step.dependOn(&headers.step);
        }
        break :blk lib;
    };

    // The user-facing library
    const libdriver = b.addLibrary(.{
        .name = "driver",
        .root_module = stdx.utils.createModule(b, .{
            .target = target,
            .optimize = config.optimize,
            .include_paths = concatPaths(b, &.{ &.{
                b.path(ProjectPaths.driver.inc),
                b.path(ProjectPaths.support.inc),
                b.path(ProjectPaths.translate_c.inc),
            }, compiler_include_paths.wrapped.items }),
            .system_include_paths = &.{ cli11_inc, boost_int128_inc, incbin_inc },
            .config_headers = &.{config_h},
            .link_libraries = &.{ libcompiler, libtranslate_c, libstdx, replxx_dep.artifact },
            .cxx = .{
                .files = try stdx.utils.collectFiles(b, ProjectPaths.driver.src, .{}),
                .flags = config.cxx_flags,
            },
        }),
    });
    if (config.auto_install) b.installArtifact(libdriver);
    try stdx.DepStamp.add(b, libdriver, &ProjectPaths.driver_deps);
    if (config.cdb_steps) |cdb_steps| cdb_steps.append(&libdriver.step);

    // The shippable executable
    const ghoti = stdx.utils.createExecutable(b, .{
        .target = target,
        .optimize = config.optimize,
        .include_paths = concatPaths(b, &.{ &.{
            b.path(ProjectPaths.driver.inc),
            b.path(ProjectPaths.support.inc),
        }, compiler_include_paths.wrapped.items }),
        .cxx = .{
            .files = &.{ProjectPaths.ghoti},
            .flags = config.cxx_flags,
        },
        .system_include_paths = &.{ cli11_inc, boost_int128_inc, incbin_inc },
        .link_libraries = &.{ libdriver, libstdx, replxx_dep.artifact },
    }, .{
        .name = "ghoti",
        .behavior = config.behavior orelse .{
            .installable = .{
                .cmd_name = "run",
                .cmd_desc = "Run ghoti with provided command line arguments",
            },
        },
    });
    // Deeply nested (or recursively instantiated) source recurses deeply through every pass
    // Every thread reserves as much, and a 32-bit process has few addresses but smaller frames
    ghoti.stack_size = if (target.result.ptrBitWidth() == 32) 32 * 1024 * 1024 else 64 * 1024 * 1024;
    config.llvm.linkSystemFrameworks(ghoti);
    if (config.stack_traces) {
        ghoti.root_module.addObject(b.addObject(.{
            .name = "stack_trace",
            .root_module = b.createModule(.{
                .root_source_file = b.path(ProjectPaths.stack_trace),
                .target = target,
                .optimize = config.optimize,
            }),
        }));
    }
    try stdx.DepStamp.add(b, ghoti, &(ProjectPaths.driver_deps ++ .{ProjectPaths.ghoti_dir}));
    if (config.auto_install) {
        const installed = b.addInstallArtifact(ghoti, .{});
        b.getInstallStep().dependOn(&installed.step);
        // The MinGW runtime a windows-gnu link brings, found as `lib/libc/mingw` at run time
        const mingw = b.addInstallDirectory(.{
            .source_dir = MingwRuntime.build(b),
            .install_dir = .lib,
            .install_subdir = "libc/mingw",
        });
        b.getInstallStep().dependOn(&mingw.step);

        const alone = b.step("compiler", "Build and install the compiler alone, without the tests");
        alone.dependOn(&installed.step);
        alone.dependOn(&mingw.step);
    }
    if (config.cdb_steps) |cdb_steps| cdb_steps.append(&ghoti.step);

    var tests: ?TestArtifacts = null;
    if (building_for_host) {
        const test_install_dir: ?[]const u8 = if (config.auto_install) "tests" else null;

        // Copies the linked LLVM's CPU feature tables into `target`, which reads no LLVM backend
        if (!b.top_level_steps.contains("gen-cpu-features")) {
            const gen_cpu_tables = stdx.utils.createExecutable(b, .{
                .target = target,
                .optimize = config.optimize,
                .system_include_paths = compiler_system_includes.wrapped.items,
                .config_headers = compiler_config_headers.wrapped.items,
                .link_libraries = compiler_link_libraries.wrapped.items,
                .cxx = .{
                    .files = &.{ProjectPaths.cpu_tables_generator},
                    .flags = config.cxx_flags,
                },
            }, .{ .name = "gen_cpu_tables", .behavior = .standalone });
            config.llvm.linkSystemFrameworks(gen_cpu_tables);
            const run_gen = b.addRunArtifact(gen_cpu_tables);
            run_gen.addArg(absoluteFromRoot(b, ProjectPaths.cpu_tables));
            run_gen.has_side_effects = true;
            const gen_step = b.step("gen-cpu-features", "Regenerate lib/target/src/cpu_tables.inc from the linked LLVM");
            gen_step.dependOn(&run_gen.step);
        }

        // Support's tests depend on the test runner but not LLVM
        const support_tests = stdx.builders.strappedTest(b, .{
            .target = target,
            .optimize = config.optimize,
            .stdx = .{ .dep = config.stdx_dep },
            .cxx_files = try stdx.utils.collectFiles(b, ProjectPaths.support.tests, .{}),
            .cxx_flags = config.cxx_flags,
            .profile = config.profile,
            .include_paths = &.{
                b.path(ProjectPaths.support.inc),
                b.path(ProjectPaths.support.tests),
            },
            .link_libraries = &.{libsupport},
            .config_headers = &.{config_h},
            .system_include_paths = &.{ cli11_inc, boost_int128_inc, incbin_inc },
            .executable_config = .{
                .name = "support",
                .behavior = .standalone,
            },
        });

        // Every library's unit tests and the pipeline's, in one executable
        var compiler_test_files: stdx.ArrayList([]const u8) = .init(b);
        for (ProjectPaths.compiler_lib.all) |project| {
            if (project.tests.len > 0) compiler_test_files.appendSlice(try stdx.utils.collectFiles(b, project.tests, .{}));
        }
        compiler_test_files.appendSlice(try stdx.utils.collectFiles(b, ProjectPaths.pipeline_tests, .{}));
        const compiler_tests = stdx.builders.strappedTest(b, .{
            .target = target,
            .optimize = config.optimize,
            .stdx = .{ .dep = config.stdx_dep },
            .cxx_files = compiler_test_files.wrapped.items,
            .cxx_flags = config.cxx_flags,
            .profile = config.profile,
            .include_paths = concatPaths(b, &.{ &.{
                b.path(ProjectPaths.support.inc),
                b.path(ProjectPaths.translate_c.inc),
                b.path(ProjectPaths.pipeline_tests),
            }, compiler_include_paths.wrapped.items }),
            .system_include_paths = compiler_system_includes.wrapped.items,
            .config_headers = compiler_config_headers.wrapped.items,
            .link_libraries = compiler_link_libraries.wrapped.items,
            .fail_on_leak = false,
            .executable_config = .{
                .name = "compiler",
                .behavior = .standalone,
            },
        });
        compiler_tests.root_module.linkLibrary(libcompiler);
        // C compiled by clang, for the tests of linking it with ghoti code
        compiler_tests.root_module.linkLibrary(libtranslate_c);
        compiler_tests.stack_size = 64 * 1024 * 1024;
        config.llvm.linkSystemFrameworks(compiler_tests);

        // Real C on the other side of the C ABI interop tests, installed where the tests find it
        const cabi_fixture = b.addObject(.{
            .name = "cabi",
            .root_module = b.createModule(.{
                .target = target,
                .optimize = .ReleaseFast,
                .sanitize_c = .off,
                .link_libc = false,
            }),
        });
        cabi_fixture.root_module.addCSourceFile(.{
            .file = b.path(ProjectPaths.cabi_fixture),
            .flags = &.{ "-std=c23", "-ffreestanding", "-fno-stack-protector", "-fno-builtin" },
        });
        const fixture_name = b.fmt("{s}cabi_fixture{s}", .{
            target.result.libPrefix(),
            target.result.staticLibSuffix(),
        });
        const archive_fixture = b.addSystemCommand(&.{ b.graph.zig_exe, "ar", "rcs" });
        const fixture_archive = archive_fixture.addOutputFileArg(fixture_name);
        archive_fixture.addFileArg2(cabi_fixture.getEmittedBin(), .{ .make_absolute = true });
        compiler_tests.root_module.addIncludePath(BuildHelper.header(b, "ghoti/test_fixtures.h", &.{
            .{ .name = "GHOTI_CABI_FIXTURE", .value = .{ .file = fixture_archive } },
        }));
        try stdx.DepStamp.add(b, support_tests, &(ProjectPaths.support_deps ++ .{ProjectPaths.support.tests}));
        try stdx.DepStamp.add(b, compiler_tests, &(ProjectPaths.compiler_deps ++ ProjectPaths.compiler_test_roots ++ .{ ProjectPaths.translate_c.inc, ProjectPaths.pipeline_tests }));

        const driver_tests = stdx.builders.strappedTest(b, .{
            .target = target,
            .optimize = config.optimize,
            .stdx = .{ .dep = config.stdx_dep },
            .cxx_files = try stdx.utils.collectFiles(b, ProjectPaths.driver.tests, .{}),
            .cxx_flags = config.cxx_flags,
            .profile = config.profile,
            .include_paths = concatPaths(b, &.{ &.{
                b.path(ProjectPaths.driver.inc),
                b.path(ProjectPaths.support.inc),
                b.path(ProjectPaths.translate_c.inc),
                b.path(ProjectPaths.driver.tests),
            }, compiler_include_paths.wrapped.items }),
            .link_libraries = &.{
                libcompiler,
                libdriver,
                replxx_dep.artifact,
            },
            .fail_on_leak = false,
            .config_headers = &.{config_h},
            .system_include_paths = &.{ cli11_inc, boost_int128_inc, incbin_inc },
            .executable_config = .{
                .name = "driver",
                .behavior = .standalone,
            },
        });
        // The C compiler the tests of `--emit-h` build its headers with: the one building this
        driver_tests.root_module.addIncludePath(BuildHelper.header(b, "ghoti/c_compiler.h", &.{
            .{ .name = "GHOTI_ZIG_EXE", .value = .{ .string = b.graph.zig_exe } },
        }));

        config.llvm.linkSystemFrameworks(driver_tests);
        try stdx.DepStamp.add(b, driver_tests, &(ProjectPaths.driver_deps ++ .{ProjectPaths.driver.tests}));

        tests = .{
            .support_tests = support_tests,
            .compiler_tests = compiler_tests,
            .driver_tests = driver_tests,
            .ghoti = ghoti,
            .clang_headers = clangHeaders(b, config.clang.metadata.root),
        };
        try tests.?.configure(b, config.cdb_steps, test_install_dir, config.install_tests_only);
    }

    return .{
        .libsupport = libsupport,
        .libcompiler = libcompiler,
        .libdriver = libdriver,
        .ghoti = ghoti,
        .tests = tests,
    };
}

/// clang-tidy over the sources under `ProjectPaths.tidied`
fn addClangTidy(
    b: *std.Build,
    clang: *ClangBuilder,
    cdb_gen: *CDBGenerator,
    mode: enum { check, fix },
    jobs: ?usize,
) *std.Build.Step.Run {
    const run = BuildHelper.command(b, "tidy");
    run.setName(if (mode == .fix) "clang-tidy --fix" else "clang-tidy");
    run.addArtifactArg(clang.clang_tools.clang_tidy);
    run.addFileArg(cdb_gen.getCdbPath());
    run.addArg(stdx.utils.buildRootPath(b));
    run.addArg(b.pathJoin(&.{ stdx.utils.buildRootPath(b), ".zig-cache", "clang-tidy" }));
    run.addFileArg(b.path(".clang-tidy"));
    if (mode == .fix) run.addArtifactArg2(clang.clang_tools.clang_apply_replacements, .{ .prefix = "--fix-with=" });
    // Zig's clang is a version behind so use LLVM's
    run.addDirectoryArg2(
        clang.metadata.root.path(b, ProjectPaths.clang_headers),
        .{ .prefix = "--resource-headers=", .make_absolute = true },
    );
    if (jobs) |count| run.addArg(b.fmt("--jobs={d}", .{count}));
    run.addArgs(&ProjectPaths.tidied);

    run.has_side_effects = true; // Header edits interact with cache weirdly
    run.stdio = .inherit; // Good to see output
    return run;
}

const counted_extensions = [_][]const u8{
    ".cc", ".hh",    ".inc",  ".zig", ".gh",
    ".go", ".templ", ".html", ".css", ".py",
};

fn addTooling(b: *std.Build, config: struct {
    analyze_step: ?*std.Build.Step,
    cdb_gen: *CDBGenerator,
    clang: *ClangBuilder,
    cppcheck: *std.Build.Step.Compile,
    site_builder: ?*SiteBuilder,
}) !void {
    const fmt_steps = try stdx.steps.addFmt(b, .{
        .paths = try ProjectPaths.collectToolingPaths(b),
        .formatter = .{ .artifact = config.clang.clang_tools.clang_format },
    });

    if (config.site_builder) |site| if (site.go_fmt_path) |go_fmt| {
        const go_paths = try stdx.utils.collectFiles(b, ProjectPaths.site, .{
            .allowed_extensions = &.{".go"},
            .dropped_extensions = &.{"_templ.go"},
        });

        const go_formatter = b.addSystemCommand(&.{ go_fmt, "-w" });
        go_formatter.addArgs(go_paths);
        fmt_steps.fmt.dependOn(&go_formatter.step);

        const templ_formatter = site.addRunTempl();
        templ_formatter.setCwd(site.site_path);
        templ_formatter.addArgs(&.{ "fmt", "." });
        fmt_steps.fmt.dependOn(&templ_formatter.step);

        const go_formatter_check = b.addSystemCommand(&.{ go_fmt, "-d" });
        go_formatter_check.addArgs(go_paths);
        fmt_steps.fmt_check.dependOn(&go_formatter_check.step);

        const templ_formatter_check = site.addRunTempl();
        templ_formatter_check.setCwd(site.site_path);
        templ_formatter_check.addArgs(&.{ "fmt", "-fail", "." });
        fmt_steps.fmt_check.dependOn(&templ_formatter_check.step);
    };

    const check_step = stdx.steps.addCppcheck(b, .{
        .cppcheck = config.cppcheck,
        .cdb_gen = config.cdb_gen,
        .extra_suppress_patterns = &.{
            "--suppress=*:*llvm/*",
            "--suppress=*:*CLI/*",
        },
    });

    const tidy_jobs = b.option(usize, "tidy-jobs", "How many clang-tidy processes run at once (default: one per core)");
    const tidy_step = b.step("tidy", "Run clang-tidy on the compiler, the driver and their tests");
    tidy_step.dependOn(&addClangTidy(b, config.clang, config.cdb_gen, .check, tidy_jobs).step);
    check_step.dependOn(tidy_step);
    if (config.analyze_step) |step| check_step.dependOn(step);

    const tidy_fix_step = b.step("tidy-fix", "Apply clang-tidy's fix-its to the files it has findings in");
    tidy_fix_step.dependOn(&addClangTidy(b, config.clang, config.cdb_gen, .fix, tidy_jobs).step);

    if (config.site_builder) |site| {
        const go_vet = b.addSystemCommand(&.{ site.go_exe_path, "vet", "./..." });
        go_vet.setCwd(site.site_path);
        go_vet.step.dependOn(&site.main_builder.step);
        check_step.dependOn(&go_vet.step);
    }
    check_step.dependOn(config.cdb_gen.step);

    var counted_files: stdx.ArrayList([]const u8) = .init(b);
    try stdx.utils.collectFilesInto(b, "third-party", .{
        .allowed_extensions = &counted_extensions,
        .extra_files = &.{"build.zig"},
    }, &counted_files);
    try stdx.utils.collectFilesInto(b, "lib", .{ .allowed_extensions = &counted_extensions }, &counted_files);
    try stdx.utils.collectFilesInto(b, "ghoti", .{ .allowed_extensions = &counted_extensions }, &counted_files);
    try stdx.utils.collectFilesInto(b, "site", .{ .allowed_extensions = &counted_extensions }, &counted_files);
    try stdx.utils.collectFilesInto(b, "examples", .{ .allowed_extensions = &counted_extensions }, &counted_files);
    try stdx.utils.collectFilesInto(b, "tools", .{ .allowed_extensions = &counted_extensions }, &counted_files);

    _ = LOCCounter.init(b, .{ .counted_files = counted_files.wrapped.items });
}

// Compilation takes a while and I don't have a data center to run this on
const minimal_target_queries: []const std.Target.Query = &.{
    .{ .cpu_arch = .x86_64, .os_tag = .macos },
    .{ .cpu_arch = .aarch64, .os_tag = .macos },
    .{ .cpu_arch = .x86, .os_tag = .linux },
    .{ .cpu_arch = .x86_64, .os_tag = .linux },
    .{ .cpu_arch = .x86, .os_tag = .windows },
    .{ .cpu_arch = .x86_64, .os_tag = .windows },
};

fn addPackageStep(b: *std.Build, config: struct {
    llvm: *LLVMBuilder,
    cxx_flags: []const []const u8,
    compressor: *std.Build.Step.Compile,
}) !void {
    const build_only = b.option(
        bool,
        "build-only",
        "With `package`, compile every target without bundling or compressing it (default: false)",
    ) orelse false;
    if (build_only) {
        const package_step = b.step("package", "Compile the artifacts of a new release for every target");
        for (minimal_target_queries) |query| {
            const dist = try addDistBuild(b, query, config.llvm, config.cxx_flags);
            // Zig skips the link of an executable whose binary nothing asks for
            dist.ghoti.getEmittedBin().addStepDependencies(package_step);
            for (dist.resources) |resource| resource.source.addStepDependencies(package_step);
        }
        return;
    }

    const packager: *stdx.Packager = .init(b, .{
        .compressor = config.compressor,
    });

    for (minimal_target_queries) |query| {
        const dist = try addDistBuild(b, query, config.llvm, config.cxx_flags);
        var copy_paths: stdx.ArrayList(stdx.Packager.CopyPath) = .init(b);
        copy_paths.append(.{ .source = dist.ghoti.getEmittedBin(), .destination = dist.ghoti.out_filename });
        copy_paths.appendSlice(&dist.resources);

        packager.addArchives(.{
            .target = dist.ghoti.root_module.resolved_target.?,
            .copy_paths = copy_paths.wrapped.items,
            .output_dir_basename = b.fmt("ghoti-{s}-{s}", .{ try query.zigTriple(b.allocator), version_str }),
        });
    }
}

/// Adds steps to installs the host's `ghoti` binary alone or the entire uncompressed packaged build
fn addInstallGhotiSteps(b: *std.Build, config: struct {
    llvm: *LLVMBuilder,
    cxx_flags: []const []const u8,
}) !void {
    const install_ghoti = b.step("install-ghoti", "Install a packaged build for the host to <prefix>/ghoti");
    const dest_dir = "ghoti";

    // Only the host's arch and OS so the build matches the shipped one
    const host = b.graph.host.result;
    const dist = try addDistBuild(b, .{
        .cpu_arch = host.cpu.arch,
        .os_tag = host.os.tag, // Linux will be built with musl
    }, config.llvm, config.cxx_flags);

    // Cleared first so files removed from the tree don't linger in the install
    const cleaner: *RemoveDir = .init(b, RemoveDir.installPath(dest_dir));

    const exe = b.addInstallArtifact(dist.ghoti, .{
        .dest_dir = .{ .override = .{ .custom = dest_dir ++ "/bin" } },
        .pdb_dir = .disabled,
        .implib_dir = .disabled,
    });
    exe.step.dependOn(cleaner.step);
    install_ghoti.dependOn(&exe.step);

    // Swaps only the binary
    const ghoti_step = b.step("ghoti", "Install only the host's packaged ghoti binary to <prefix>/ghoti/bin");
    const bin_cleaner: *RemoveDir = .init(b, RemoveDir.installPath(b.fmt("{s}/bin/{s}", .{ dest_dir, dist.ghoti.out_filename })));
    const bin_only = b.addInstallArtifact(dist.ghoti, .{
        .dest_dir = .{ .override = .{ .custom = dest_dir ++ "/bin" } },
        .pdb_dir = .disabled,
        .implib_dir = .disabled,
    });
    bin_only.step.dependOn(bin_cleaner.step);
    ghoti_step.dependOn(&bin_only.step);

    for (dist.resources) |resource| {
        const install = switch (resource.kind) {
            .file => &b.addInstallFileWithDir(resource.source, .{ .custom = dest_dir }, resource.destination).step,
            .dir => &b.addInstallDirectory(.{
                .source_dir = resource.source,
                .install_dir = .{ .custom = dest_dir },
                .install_subdir = resource.destination,
            }).step,
        };
        install.dependOn(cleaner.step);
        install_ghoti.dependOn(install);
    }
}

/// A stripped ReleaseFast ghoti for a target with the files shipped beside it
fn addDistBuild(
    b: *std.Build,
    query: std.Target.Query,
    base_llvm: *LLVMBuilder,
    cxx_flags: []const []const u8,
) !struct {
    ghoti: *std.Build.Step.Compile,
    resources: [11]stdx.Packager.CopyPath,
} {
    const target = b.resolveTargetQuery(query);
    const stdx_dep = b.dependency("stdx", .{
        .target = target,
        .optimize = .ReleaseFast,
        .building_for_dep = true,
        .run_cdb_gen = false,
        .packaging = true,
    });

    const llvm = base_llvm.clone(.{ .optimize = .ReleaseFast });
    const artifacts = try addArtifacts(b, .{
        .target = target,
        .optimize = .ReleaseFast,
        .llvm = llvm,
        .lld = LLDBuilder.init(llvm),
        .clang = ClangBuilder.init(llvm),
        .cxx_flags = cxx_flags,
        .cdb_steps = null,
        .behavior = .standalone,
        .auto_install = false,
        .packaging = true,
        .stdx_dep = stdx_dep,
    });
    artifacts.ghoti.root_module.strip = true;

    return .{
        .ghoti = artifacts.ghoti,
        .resources = .{
            .{ .source = b.path("LICENSE"), .destination = "LICENSE" },
            .{ .source = licenses.build(b, stdx_dep), .destination = "licenses", .kind = .dir },
            .{ .source = b.path("README.md"), .destination = "README.md" },
            .{ .source = b.path(".github/CHANGELOG.md"), .destination = "CHANGELOG.md" },
            .{ .source = b.path(ProjectPaths.stdlib), .destination = "lib/std", .kind = .dir },
            .{ .source = b.path(ProjectPaths.darwin_sdk), .destination = "lib/libc/darwin", .kind = .dir },
            .{ .source = MingwRuntime.build(b), .destination = "lib/libc/mingw", .kind = .dir },
            .{ .source = clangHeaders(b, llvm.metadata.root), .destination = "lib/" ++ ProjectPaths.clang_include, .kind = .dir },
            .{ .source = b.path(ProjectPaths.compiler_rt), .destination = "lib/compiler_rt", .kind = .dir },
            .{ .source = b.path(ProjectPaths.core), .destination = "lib/core", .kind = .dir },
            .{ .source = b.path(ProjectPaths.build_module), .destination = "lib/build", .kind = .dir },
        },
    };
}

/// Clang's headers nothing ghoti reads can reach: GPU and shader languages', and build files
const unused_clang_headers = [_][]const u8{
    "CMakeLists.txt",
    "module.modulemap",
    "__clang_cuda_builtin_vars.h",
    "__clang_cuda_cmath.h",
    "__clang_cuda_complex_builtins.h",
    "__clang_cuda_device_functions.h",
    "__clang_cuda_intrinsics.h",
    "__clang_cuda_libdevice_declares.h",
    "__clang_cuda_math.h",
    "__clang_cuda_math_forward_declares.h",
    "__clang_cuda_runtime_wrapper.h",
    "__clang_cuda_texture_intrinsics.h",
    "__clang_gpu_builtin_vars.h",
    "__clang_gpu_device_functions.h",
    "__clang_gpu_intrinsics.h",
    "__clang_hip_cmath.h",
    "__clang_hip_libdevice_declares.h",
    "__clang_hip_math.h",
    "__clang_hip_runtime_wrapper.h",
    "__clang_hip_stdlib.h",
    "__clang_spirv_builtins.h",
    "__clang_spirv_libdevice_declares.h",
    "__clang_spirv_math.h",
    "gpuintrin.h",
    "nvptxintrin.h",
    "spirvintrin.h",
    "hlsl.h",
    "opencl-c-base.h",
    "opencl-c.h",
};

/// Folders of clang's headers left out whole, each with the files and folders it holds
const unused_clang_header_dirs = [_]struct { []const u8, []const []const u8 }{
    .{ "cuda_wrappers", &.{ "algorithm", "bits", "bits/basic_string.h", "bits/basic_string.tcc", "bits/c++config.h", "bits/shared_ptr_base.h", "cmath", "complex", "new", "__utility", "__utility/declval.h" } },
    .{ "hlsl", &.{ "hlsl_alias_intrinsics.h", "hlsl_basic_types.h", "hlsl_compat_overloads.h", "hlsl_detail.h", "hlsl_intrinsics.h", "hlsl_intrinsic_helpers.h", "hlsl_spirv.h" } },
    .{ "llvm_libc_wrappers", &.{ "assert.h", "ctype.h", "inttypes.h", "stdio.h", "stdlib.h", "string.h", "time.h" } },
    .{ "llvm_offload_wrappers", &.{ "__llvm_offload.h", "__llvm_offload_device.h", "__llvm_offload_host.h" } },
    .{ "openmp_wrappers", &.{ "cmath", "complex", "complex.h", "complex_cmath.h", "math.h", "new", "stdlib.h", "time.h", "__clang_openmp_device_functions.h" } },
    .{ "zos_wrappers", &.{ "builtins.h", "grp.h", "locale.h", "math.h", "poll.h", "stdlib.h", "string.h", "time.h", "variant.h" } },
};

/// Every path the copy of clang's headers skips, as the suffix a path is matched by on any host
const unused_clang_header_paths = paths: {
    var paths: []const []const u8 = &unused_clang_headers;
    for (unused_clang_header_dirs) |dir| {
        const name, const entries = dir;
        paths = paths ++ [_][]const u8{name};
        for (entries) |entry| {
            var native: [entry.len]u8 = undefined;
            @memcpy(&native, entry);
            std.mem.replaceScalar(u8, &native, '/', '\\');
            const windows = native;
            paths = paths ++ [_][]const u8{ name ++ "/" ++ entry, name ++ "\\" ++ &windows };
        }
    }
    break :paths paths;
};

/// Clang's own headers from LLVM's tree at `root`, less the ones ghoti has no use for
/// The paths of every slice in `parts`, in order
fn concatPaths(b: *std.Build, parts: []const []const std.Build.LazyPath) []const std.Build.LazyPath {
    var all: stdx.ArrayList(std.Build.LazyPath) = .init(b);
    for (parts) |part| all.appendSlice(part);
    return all.wrapped.items;
}

/// What every compiler library is built with
const CompilerLibraryShared = struct {
    target: std.Build.ResolvedTarget,
    optimize: std.builtin.OptimizeMode,
    cxx_flags: []const []const u8,
    auto_install: bool,
    cdb_steps: ?*stdx.ArrayList(*std.Build.Step),
    name_tables_inc: std.Build.LazyPath,
    plain_system_includes: []const std.Build.LazyPath,
    llvm_system_includes: []const std.Build.LazyPath,
    config_h: *std.Build.Step.ConfigHeader,
    llvm_config_headers: []const *std.Build.Step.ConfigHeader,
    llvm_link_libraries: []const *std.Build.Step.Compile,
    libsupport: *std.Build.Step.Compile,
    libstdx: *std.Build.Step.Compile,
};

/// One compiler library: its directory, the libraries below it and whether it reads LLVM's headers
const CompilerLibrary = struct {
    name: []const u8,
    project: ProjectPaths.Project,
    // Every library whose headers it may include, its own dependencies' included
    visible: []const ProjectPaths.Project,
    deps: []const *std.Build.Step.Compile,
    // Sources under `project.src` some other step compiles
    dropped: []const []const u8 = &.{},
    llvm: bool = false,
};

/// Adds a compiler library that sees only its own headers and those of the libraries below it
fn addCompilerLibrary(b: *std.Build, shared: CompilerLibraryShared, spec: CompilerLibrary) !*std.Build.Step.Compile {
    var include_paths: stdx.ArrayList(std.Build.LazyPath) = .init(b);
    include_paths.append(b.path(spec.project.inc));
    for (spec.visible) |project| include_paths.append(b.path(project.inc));
    include_paths.appendSlice(&.{ shared.name_tables_inc, b.path(ProjectPaths.support.inc) });

    var link_libraries: stdx.ArrayList(*std.Build.Step.Compile) = .fromSlice(b, spec.deps);
    link_libraries.appendSlice(&.{ shared.libsupport, shared.libstdx });
    if (spec.llvm) link_libraries.appendSlice(shared.llvm_link_libraries);

    var config_headers: stdx.ArrayList(*std.Build.Step.ConfigHeader) = .init(b);
    if (spec.llvm) config_headers.appendSlice(shared.llvm_config_headers) else config_headers.append(shared.config_h);

    var dropped: stdx.ArrayList([]const u8) = .init(b);
    for (spec.dropped) |path| dropped.append(path[spec.project.src.len..]);

    const lib = b.addLibrary(.{
        .name = spec.name,
        .root_module = stdx.utils.createModule(b, .{
            .target = shared.target,
            .optimize = shared.optimize,
            .include_paths = include_paths.wrapped.items,
            .system_include_paths = if (spec.llvm) shared.llvm_system_includes else shared.plain_system_includes,
            .config_headers = config_headers.wrapped.items,
            .link_libraries = link_libraries.wrapped.items,
            .cxx = .{
                .files = try stdx.utils.collectFiles(b, spec.project.src, .{
                    .dropped_path_prefixes = dropped.wrapped.items,
                }),
                .flags = shared.cxx_flags,
            },
        }),
    });
    try stdx.DepStamp.add(b, lib, &ProjectPaths.compiler_deps);
    if (shared.auto_install) b.installArtifact(lib);
    if (shared.cdb_steps) |cdb_steps| cdb_steps.append(&lib.step);
    return lib;
}

fn clangHeaders(b: *std.Build, root: std.Build.LazyPath) std.Build.LazyPath {
    return b.addWriteFiles().addCopyDirectory(root.path(b, ProjectPaths.clang_headers), "", .{
        .exclude_extensions = unused_clang_header_paths,
    });
}

/// An include directory holding the builtin and keyword tables' names
fn nameTablesInclude(b: *std.Build) !std.Build.LazyPath {
    const files = b.addWriteFiles();
    _ = files.add("ghoti/builtin_names.inc", try build_helper.builtinNames(b.allocator, ProjectPaths.builtin_table, try readTable(b, ProjectPaths.builtin_table)));
    _ = files.add("ghoti/keyword_names.inc", try build_helper.keywordNames(b.allocator, ProjectPaths.keyword_table, try readTable(b, ProjectPaths.keyword_table)));
    _ = files.add("ghoti/attribute_names.inc", try build_helper.attributeNames(b.allocator, ProjectPaths.attribute_table, try readTable(b, ProjectPaths.attribute_table)));
    return files.getDirectory();
}

/// A table under the build root, read at configure time and rerun when it changes
fn readTable(b: *std.Build, path: []const u8) ![]const u8 {
    const io = b.graph.io;
    b.dependOnFileContents(b.path(path));
    var dir = try b.root.openDir(io, std.fs.path.dirname(path).?, .{});
    defer dir.close(io);
    return dir.readFileAlloc(io, std.fs.path.basename(path), b.allocator, .unlimited);
}

/// Defines a hash for the builtin module to force recompiles of INCBIN translation units
fn builtinEmbedderFlags(b: *std.Build, flags: []const []const u8) ![]const []const u8 {
    const io = b.graph.io;
    const path = ProjectPaths.builtin_module;
    b.dependOnFileContents(b.path(path));
    var dir = try b.root.openDir(io, std.fs.path.dirname(path).?, .{});
    defer dir.close(io);
    const contents = try dir.readFileAlloc(io, std.fs.path.basename(path), b.allocator, .unlimited);
    defer b.allocator.free(contents);

    var with_digest: stdx.ArrayList([]const u8) = .fromSlice(b, flags);
    with_digest.append(b.fmt("-DGHOTI_BUILTIN_DIGEST=0x{x:0>16}", .{std.hash.Wyhash.hash(0, contents)}));
    return with_digest.wrapped.items;
}
