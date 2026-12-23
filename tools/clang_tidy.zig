//! Runs clang-tidy over the project's translation units for `build_helper tidy`.
//!
//! The database Zig's compiles leave behind names `zig` as the compiler and carries flags only
//! that driver takes, so a copy clang-tidy can read is written first. A unit's findings are cached
//! under a key of everything that can change them: the tool, its config, the unit's flags, and
//! the contents of the source and of every project header it reaches.
const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const Blake3 = std.crypto.hash.Blake3;

pub const Options = struct {
    clang_tidy: []const u8,
    database: []const u8,
    build_root: []const u8,
    cache_dir: []const u8,
    config_file: []const u8,
    /// Clang's own headers at clang-tidy's version, which stand in for the ones Zig's older clang ships
    resource_headers: ?[]const u8 = null,
    /// Root-relative path prefixes a source must sit under to be checked
    scopes: []const []const u8,
    /// `clang-apply-replacements`, which then applies the fix-its of every unit with findings
    apply_replacements: ?[]const u8 = null,
    jobs: ?usize = null,
};

const database_name = "compile_commands.json";
const results_dirname = "results";
const fixes_dirname = "fixes";
const apply_dirname = "apply";
// Bumped whenever a change here would make an old cached result wrong
const cache_version = "2";
// Generated and fetched code is the build's business, not the project's
const excluded_headers = "(zig-pkg|\\.zig-cache)";

const Digest = [16]u8;
const Key = [@sizeOf(Digest) * 2]u8;

const Entry = struct {
    directory: []const u8,
    file: []const u8,
    arguments: []const []const u8,
};

const Unit = struct {
    /// As the database spells it, which is how clang-tidy looks it up
    file: []const u8,
    /// Root-relative with forward slashes
    path: []const u8,
    key: Key,
};

const Outcome = struct {
    clean: bool,
    output: []const u8,
};

const Include = struct {
    name: []const u8,
    quoted: bool,
};

const Scanned = struct {
    digest: Digest,
    includes: []const Include,
};

/// Reads each file once, however many units reach it
const Scanner = struct {
    gpa: Allocator,
    io: Io,
    root: Io.Dir,
    files: std.StringHashMapUnmanaged(?*const Scanned) = .empty,

    /// Null when `path` doesn't name a readable file
    fn get(self: *Scanner, path: []const u8) !?*const Scanned {
        const slot = try self.files.getOrPut(self.gpa, path);
        if (slot.found_existing) return slot.value_ptr.*;
        slot.key_ptr.* = try self.gpa.dupe(u8, path);
        slot.value_ptr.* = null;

        const text = self.root.readFileAlloc(self.io, path, self.gpa, .unlimited) catch return null;
        const scanned = try self.gpa.create(Scanned);
        scanned.includes = try parseIncludes(self.gpa, text);
        Blake3.hash(text, &scanned.digest, .{});
        // `getOrPut` above may have been invalidated by a nested call, so the slot is looked up again
        self.files.getPtr(path).?.* = scanned;
        return scanned;
    }

    /// Mixes the source and every project header it reaches into `hasher`, in the order found
    fn hashClosure(self: *Scanner, hasher: *Blake3, source: []const u8, include_dirs: []const []const u8) !bool {
        var visited: std.StringArrayHashMapUnmanaged(void) = .empty;
        try visited.put(self.gpa, source, {});
        if (try self.get(source) == null) return false;

        // The set grows while it is walked, which is what makes this a worklist
        var index: usize = 0;
        while (index < visited.count()) : (index += 1) {
            const path = visited.keys()[index];
            const scanned = (try self.get(path)).?;
            hasher.update(withoutCacheDir(path));
            hasher.update(&scanned.digest);

            for (scanned.includes) |include| {
                const found = try self.resolve(path, include, include_dirs) orelse continue;
                try visited.put(self.gpa, found, {});
            }
        }
        return true;
    }

    /// A header outside the project resolves to nothing. Its identity is already in the unit's flags
    fn resolve(self: *Scanner, from: []const u8, include: Include, include_dirs: []const []const u8) !?[]const u8 {
        if (include.quoted) {
            const beside = try joinPath(self.gpa, std.fs.path.dirname(from) orelse ".", include.name);
            if (try self.get(beside) != null) return beside;
        }
        for (include_dirs) |dir| {
            const candidate = try joinPath(self.gpa, dir, include.name);
            if (try self.get(candidate) != null) return candidate;
        }
        return null;
    }
};

const Runner = struct {
    gpa: Allocator,
    io: Io,
    options: Options,
    results: Io.Dir,
    fixes: Io.Dir,
    fixes_path: []const u8,
    pending: []const Unit,
    total: usize,

    next: std.atomic.Value(usize) = .init(0),
    mutex: Io.Mutex = .init,
    done: usize = 0,
    failed: std.ArrayList(Unit) = .empty,
    printed: std.StringHashMapUnmanaged(void) = .empty,

    fn worker(self: *Runner) Io.Cancelable!void {
        while (true) {
            const index = self.next.fetchAdd(1, .monotonic);
            if (index >= self.pending.len) return;
            const unit = self.pending[index];

            const outcome = self.check(unit) catch |err| Outcome{
                .clean = false,
                .output = std.fmt.allocPrint(self.gpa, "{s}: unable to run clang-tidy: {t}\n", .{ unit.path, err }) catch "",
            };
            self.store(unit, outcome);
            self.report(unit, outcome);
        }
    }

    fn check(self: *Runner, unit: Unit) !Outcome {
        // Fix-its are exported rather than applied, as two units fixing one header at once would collide
        const fixes_name = fixesName(unit);
        self.fixes.deleteFile(self.io, &fixes_name) catch {};

        var argv: std.ArrayList([]const u8) = .empty;
        try argv.appendSlice(self.gpa, &.{
            self.options.clang_tidy,
            "-p",
            self.options.cache_dir,
            try std.fmt.allocPrint(self.gpa, "--config-file={s}", .{self.options.config_file}),
            "--quiet",
            "--header-filter=.*",
            "--exclude-header-filter=" ++ excluded_headers,
        });
        try argv.append(self.gpa, try std.fmt.allocPrint(self.gpa, "--export-fixes={s}/{s}", .{ self.fixes_path, fixes_name }));
        try argv.append(self.gpa, unit.file);

        const result = try std.process.run(self.gpa, self.io, .{
            .argv = argv.items,
            .cwd = .{ .path = self.options.build_root },
        });

        // Findings go to stdout. stderr holds only a count of them unless the run itself broke
        const findings = std.mem.trim(u8, result.stdout, " \t\r\n");
        const exited_cleanly = switch (result.term) {
            .exited => |code| code == 0,
            else => false,
        };
        if (exited_cleanly and findings.len == 0) return .{ .clean = true, .output = "" };
        if (findings.len != 0) return .{ .clean = false, .output = result.stdout };
        return .{ .clean = false, .output = result.stderr };
    }

    fn store(self: *Runner, unit: Unit, outcome: Outcome) void {
        const data = std.mem.concat(self.gpa, u8, &.{ if (outcome.clean) "ok\n" else "fail\n", outcome.output }) catch return;
        // A result that can't be saved only costs the next run a recheck
        self.results.writeFile(self.io, .{ .sub_path = &unit.key, .data = data }) catch {};
    }

    fn load(self: *Runner, unit: Unit) ?Outcome {
        const data = self.results.readFileAlloc(self.io, &unit.key, self.gpa, .unlimited) catch return null;
        const newline = std.mem.indexOfScalar(u8, data, '\n') orelse return null;
        const status = data[0..newline];
        if (std.mem.eql(u8, status, "ok")) return .{ .clean = true, .output = "" };
        if (std.mem.eql(u8, status, "fail")) return .{ .clean = false, .output = data[newline + 1 ..] };
        return null;
    }

    fn report(self: *Runner, unit: Unit, outcome: Outcome) void {
        self.mutex.lockUncancelable(self.io);
        defer self.mutex.unlock(self.io);

        self.done += 1;
        if (!outcome.clean) {
            self.failed.append(self.gpa, unit) catch @panic("OOM");
            self.printFindings(outcome.output) catch @panic("OOM");
        }
        // Cached results are reported before any unit is pending, and need no progress line
        if (self.pending.len != 0 and self.done % 50 == 0 and self.done != self.total) {
            std.debug.print("clang-tidy: {d}/{d} files\n", .{ self.done, self.total });
        }
    }

    /// A finding in a header comes back from every unit that includes it, so each prints once
    fn printFindings(self: *Runner, output: []const u8) !void {
        var block: std.ArrayList(u8) = .empty;
        var lines = std.mem.splitScalar(u8, output, '\n');
        while (lines.next()) |raw| {
            const line = std.mem.trimEnd(u8, raw, "\r");
            if (startsFinding(line)) try self.flush(&block);
            try block.appendSlice(self.gpa, line);
            try block.append(self.gpa, '\n');
        }
        try self.flush(&block);
    }

    fn flush(self: *Runner, block: *std.ArrayList(u8)) !void {
        defer block.clearRetainingCapacity();
        const text = std.mem.trim(u8, block.items, "\n");
        if (text.len == 0) return;

        // One header is spelled as many ways as there are `-I` flags that reach it
        const key = try self.gpa.alloc(u8, text.len - std.mem.countScalar(u8, text, '/') - std.mem.countScalar(u8, text, '\\'));
        var length: usize = 0;
        for (text) |c| {
            if (c == '/' or c == '\\') continue;
            key[length] = c;
            length += 1;
        }
        if ((try self.printed.getOrPut(self.gpa, key)).found_existing) return;
        std.debug.print("{s}\n", .{text});
    }
};

pub fn run(gpa: Allocator, io: Io, options: Options) !void {
    const cwd = Io.Dir.cwd();
    var root = cwd.openDir(io, options.build_root, .{}) catch |err|
        std.process.fatal("unable to open the build root '{s}': {t}", .{ options.build_root, err });
    defer root.close(io);

    const json = cwd.readFileAlloc(io, options.database, gpa, .unlimited) catch |err|
        std.process.fatal("unable to read '{s}': {t}", .{ options.database, err });
    const entries = std.json.parseFromSliceLeaky([]const Entry, gpa, json, .{ .ignore_unknown_fields = true }) catch |err|
        std.process.fatal("{s}: malformed compilation database: {t}", .{ options.database, err });

    const config = cwd.readFileAlloc(io, options.config_file, gpa, .unlimited) catch |err|
        std.process.fatal("unable to read '{s}': {t}", .{ options.config_file, err });
    // Hashed by content, as the build moves an unchanged tool to a new cache path when it relinks
    var tool: Digest = undefined;
    Blake3.hash(cwd.readFileAlloc(io, options.clang_tidy, gpa, .unlimited) catch |err|
        std.process.fatal("unable to read clang-tidy at '{s}': {t}", .{ options.clang_tidy, err }), &tool, .{});

    var scanner: Scanner = .{ .gpa = gpa, .io = io, .root = root };
    var units: std.ArrayList(Unit) = .empty;
    var rewritten: std.ArrayList(Entry) = .empty;
    var seen: std.StringHashMapUnmanaged(void) = .empty;

    for (entries) |entry| {
        const path = try projectPath(gpa, options.build_root, entry.file) orelse continue;
        if (!inScope(path, options.scopes)) continue;
        if ((try seen.getOrPut(gpa, path)).found_existing) continue;

        const arguments = try rewriteArguments(gpa, io, entry.arguments, options.resource_headers);
        var hasher: Blake3 = .init(.{});
        hasher.update(cache_version);
        hasher.update(&tool);
        hasher.update(config);
        for (arguments) |argument| {
            hasher.update(withoutCacheDir(argument));
            hasher.update("\x00");
        }
        // A source the tree no longer has lingers in the database until its fragment is dropped
        if (!try scanner.hashClosure(&hasher, path, try includeDirs(gpa, arguments))) continue;

        var digest: Digest = undefined;
        hasher.final(&digest);
        try units.append(gpa, .{ .file = entry.file, .path = path, .key = std.fmt.bytesToHex(digest, .lower) });
        try rewritten.append(gpa, .{ .directory = entry.directory, .file = entry.file, .arguments = arguments });
    }

    if (units.items.len == 0) {
        std.process.fatal("{s} has no translation unit under the checked directories", .{options.database});
    }

    try cwd.createDirPath(io, options.cache_dir);
    var cache = try cwd.openDir(io, options.cache_dir, .{});
    defer cache.close(io);
    try cache.writeFile(io, .{
        .sub_path = database_name,
        .data = try std.json.Stringify.valueAlloc(gpa, rewritten.items, .{ .whitespace = .indent_1 }),
    });
    try cache.createDirPath(io, results_dirname);
    var results = try cache.openDir(io, results_dirname, .{ .iterate = true });
    defer results.close(io);
    try cache.createDirPath(io, fixes_dirname);
    var fixes = try cache.openDir(io, fixes_dirname, .{ .iterate = true });
    defer fixes.close(io);

    var runner: Runner = .{
        .gpa = gpa,
        .io = io,
        .options = options,
        .results = results,
        .fixes = fixes,
        .fixes_path = try std.fs.path.join(gpa, &.{ options.cache_dir, fixes_dirname }),
        .pending = &.{},
        .total = units.items.len,
    };

    var pending: std.ArrayList(Unit) = .empty;
    for (units.items) |unit| {
        if (runner.load(unit)) |outcome| runner.report(unit, outcome) else try pending.append(gpa, unit);
    }
    runner.pending = pending.items;

    const jobs = @min(pending.items.len, options.jobs orelse (std.Thread.getCpuCount() catch 1));
    if (jobs != 0) {
        std.debug.print("clang-tidy: checking {d} of {d} files on {d} threads\n", .{ pending.items.len, units.items.len, jobs });
        var group: Io.Group = .init;
        for (0..jobs) |_| group.concurrent(io, Runner.worker, .{&runner}) catch try runner.worker();
        try group.await(io);
    }

    try prune(gpa, io, results, fixes, units.items);

    const failed = runner.failed.items;
    if (failed.len == 0) return;
    std.debug.print("clang-tidy: {d} of {d} files have findings\n", .{ failed.len, units.items.len });
    const apply = options.apply_replacements orelse std.process.exit(1);

    // Each unit spells a shared header its own way, and the same fix-it under two spellings is applied twice
    cache.deleteTree(io, apply_dirname) catch {};
    try cache.createDirPath(io, apply_dirname);
    var staged = try cache.openDir(io, apply_dirname, .{});
    defer staged.close(io);
    for (failed) |unit| {
        const name = fixesName(unit);
        const yaml = fixes.readFileAlloc(io, &name, gpa, .unlimited) catch continue;
        try staged.writeFile(io, .{ .sub_path = &name, .data = try withCanonicalPaths(gpa, options.build_root, yaml) });
    }

    var child = try std.process.spawn(io, .{
        .argv = &.{ apply, "-ignore-insert-conflict", try std.fs.path.join(gpa, &.{ options.cache_dir, apply_dirname }) },
        .cwd = .{ .path = options.build_root },
    });
    const term = try child.wait(io);
    cache.deleteTree(io, apply_dirname) catch {};
    switch (term) {
        .exited => |code| if (code != 0) std.process.exit(code),
        else => std.process.fatal("clang-apply-replacements terminated abnormally", .{}),
    }
    std.debug.print("clang-tidy: applied the fix-its it had, so run the check again to see what is left\n", .{});
}

/// The exported fix-its with every `FilePath` made absolute and spelled one way
fn withCanonicalPaths(gpa: Allocator, build_root: []const u8, yaml: []const u8) ![]const u8 {
    const field = "FilePath:";
    var out: std.ArrayList(u8) = .empty;
    var lines = std.mem.splitScalar(u8, yaml, '\n');
    while (lines.next()) |line| {
        if (out.items.len != 0) try out.append(gpa, '\n');
        const start = std.mem.indexOf(u8, line, field) orelse {
            try out.appendSlice(gpa, line);
            continue;
        };
        // The key sits at the start of its line, after indentation and maybe a list dash
        if (std.mem.trimStart(u8, line[0..start], " -").len != 0) {
            try out.appendSlice(gpa, line);
            continue;
        }

        const value = std.mem.trim(u8, line[start + field.len ..], " \r");
        const path = try joinPath(gpa, build_root, try yamlScalar(gpa, value));
        try out.appendSlice(gpa, line[0 .. start + field.len]);
        try out.appendSlice(gpa, " '");
        for (path) |c| {
            if (c == '\'') try out.append(gpa, '\'');
            try out.append(gpa, c);
        }
        try out.append(gpa, '\'');
    }
    return out.items;
}

/// The text of a one-line YAML scalar, which clang writes single-quoted when it needs quotes at all
fn yamlScalar(gpa: Allocator, value: []const u8) ![]const u8 {
    if (value.len < 2 or value[0] != '\'' or value[value.len - 1] != '\'') return value;
    return std.mem.replaceOwned(u8, gpa, value[1 .. value.len - 1], "''", "'");
}

fn fixesName(unit: Unit) [@sizeOf(Key) + ".yaml".len]u8 {
    return unit.key ++ ".yaml".*;
}

/// Drops the results and fix-its no current unit maps to, so the cache doesn't grow with every edit
fn prune(gpa: Allocator, io: Io, results: Io.Dir, fixes: Io.Dir, units: []const Unit) !void {
    var live: std.StringHashMapUnmanaged(void) = .empty;
    for (units) |*unit| try live.put(gpa, &unit.key, {});

    for ([_]Io.Dir{ results, fixes }) |dir| {
        var stale: std.ArrayList([]const u8) = .empty;
        var entries = dir.iterate();
        while (try entries.next(io)) |entry| {
            if (entry.kind != .file or live.contains(std.fs.path.stem(entry.name))) continue;
            try stale.append(gpa, try gpa.dupe(u8, entry.name));
        }
        for (stale.items) |name| dir.deleteFile(io, name) catch {};
    }
}

/// `file` relative to the build root with single forward slashes, or null when it sits outside the root
fn projectPath(gpa: Allocator, build_root: []const u8, file: []const u8) !?[]const u8 {
    const path = try normalized(gpa, file);
    if (!std.fs.path.isAbsolute(file)) return path;

    const root = try normalized(gpa, build_root);
    if (!std.ascii.startsWithIgnoreCase(path, root)) return null;
    if (path.len <= root.len or path[root.len] != '/') return null;
    return path[root.len + 1 ..];
}

/// The path with forward slashes and no empty or `.` component, which the database is full of
fn normalized(gpa: Allocator, path: []const u8) ![]const u8 {
    var out: std.ArrayList(u8) = .empty;
    if (path.len != 0 and std.fs.path.isSep(path[0])) try out.append(gpa, '/');

    var components = std.mem.tokenizeAny(u8, path, "/\\");
    var first = true;
    while (components.next()) |component| {
        if (std.mem.eql(u8, component, ".")) continue;
        if (!first) try out.append(gpa, '/');
        try out.appendSlice(gpa, component);
        first = false;
    }
    return out.items;
}

/// The path past a build cache output directory, whose name changes with how its contents were
/// made though the contents, which are hashed themselves, may not
fn withoutCacheDir(path: []const u8) []const u8 {
    const marker = ".zig-cache";
    const start = std.mem.indexOf(u8, path, marker) orelse return path;
    // `.zig-cache`, `o` and the directory's hash each end at a run of separators
    var rest = path[start..];
    for (0..3) |_| {
        const sep = std.mem.indexOfAny(u8, rest, "/\\") orelse return path;
        rest = std.mem.trimStart(u8, rest[sep..], "/\\");
    }
    return rest;
}

fn inScope(path: []const u8, scopes: []const []const u8) bool {
    for (scopes) |scope| {
        if (std.mem.startsWith(u8, path, scope)) return true;
    }
    return false;
}

fn joinPath(gpa: Allocator, dir: []const u8, name: []const u8) ![]const u8 {
    const joined = try std.fs.path.resolveAlloc(gpa, &.{ dir, name });
    std.mem.replaceScalar(u8, joined, '\\', '/');
    return joined;
}

/// The unit's command as clang itself would take it: a clang driver name, no outputs to write, and
/// builtin headers that match the clang doing the reading
fn rewriteArguments(gpa: Allocator, io: Io, arguments: []const []const u8, resource_headers: ?[]const u8) ![]const []const u8 {
    var out: std.ArrayList([]const u8) = .empty;
    try out.append(gpa, "clang++");

    var index: usize = 1;
    while (index < arguments.len) : (index += 1) {
        const argument = arguments[index];
        if (takesDroppedValue(argument)) {
            index += 1;
            continue;
        }
        try out.append(gpa, argument);

        const headers = resource_headers orelse continue;
        if (!std.mem.eql(u8, argument, "-isystem") or index + 1 == arguments.len) continue;
        index += 1;
        try out.append(gpa, if (holdsResourceHeaders(io, arguments[index])) headers else arguments[index]);
    }
    return out.items;
}

/// Whether the directory is a clang resource directory's `include`, told by a header only clang has
fn holdsResourceHeaders(io: Io, dir: []const u8) bool {
    if (!std.fs.path.isAbsolute(dir)) return false;
    var buffer: [std.fs.max_path_bytes]u8 = undefined;
    const probe = std.fmt.bufPrint(&buffer, "{s}/__stddef_size_t.h", .{dir}) catch return false;
    Io.Dir.cwd().access(io, probe, .{}) catch return false;
    return true;
}

fn takesDroppedValue(argument: []const u8) bool {
    for ([_][]const u8{ "-o", "--serialize-diagnostics", "-MF", "-MT", "-MQ" }) |flag| {
        if (std.mem.eql(u8, argument, flag)) return true;
    }
    return false;
}

/// The `-I` directories, which hold the project's own headers. `-isystem` ones hold everyone else's
fn includeDirs(gpa: Allocator, arguments: []const []const u8) ![]const []const u8 {
    var dirs: std.ArrayList([]const u8) = .empty;
    var index: usize = 0;
    while (index < arguments.len) : (index += 1) {
        const argument = arguments[index];
        if (!std.mem.startsWith(u8, argument, "-I")) continue;
        if (argument.len > 2) {
            try dirs.append(gpa, argument[2..]);
        } else if (index + 1 < arguments.len) {
            index += 1;
            try dirs.append(gpa, arguments[index]);
        }
    }
    return dirs.items;
}

/// Every `#include` the text spells out, taken or not, so a unit's key never misses a header
fn parseIncludes(gpa: Allocator, text: []const u8) ![]const Include {
    var includes: std.ArrayList(Include) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |raw| {
        var line = std.mem.trimStart(u8, raw, " \t");
        if (line.len == 0 or line[0] != '#') continue;
        line = std.mem.trimStart(u8, line[1..], " \t");
        if (!std.mem.startsWith(u8, line, "include")) continue;
        line = std.mem.trimStart(u8, line["include".len..], " \t");
        if (line.len < 2) continue;

        const close: u8 = switch (line[0]) {
            '"' => '"',
            '<' => '>',
            else => continue,
        };
        const end = std.mem.findScalarPos(u8, line, 1, close) orelse continue;
        try includes.append(gpa, .{ .name = line[1..end], .quoted = line[0] == '"' });
    }
    return includes.items;
}

/// Whether the line opens a finding, as opposed to continuing one with a note or a source excerpt
fn startsFinding(line: []const u8) bool {
    if (line.len == 0 or line[0] == ' ' or line[0] == '\t') return false;
    return std.mem.indexOf(u8, line, ": warning: ") != null or std.mem.indexOf(u8, line, ": error: ") != null;
}
