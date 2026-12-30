//! Build steps that need paths only known once the build runs (install and cache paths), which
//! Zig 0.17 no longer hands to build.zig.
//!
//! Usage:
//!   build_helper env [KEY=VALUE]... -- <exe> [arg]...
//!   build_helper shards --jobs=N --count=N --seed=N [KEY=VALUE]... -- <test-exe>...
//!   build_helper header <out-dir> <include-path> [NAME=VALUE]...
//!   build_helper builtins <out-dir> <include-path> <table.json>
//!   build_helper keywords <out-dir> <include-path> <table.json>
//!   build_helper attributes <out-dir> <include-path> <table.json>
//!   build_helper bundle <out-dir> <include-path> <file>...
//!   build_helper tidy <clang-tidy> <compile_commands.json> <build-root> <cache-dir> <config-file> [--fix-with=<clang-apply-replacements>] [--jobs=N] [--resource-headers=<dir>] <dir>...
const std = @import("std");
const Io = std.Io;

const clang_tidy = @import("clang_tidy.zig");
const shards = @import("shards.zig");

pub fn main(init: std.process.Init) !void {
    const gpa = init.arena.allocator();
    const io = init.io;
    const args = try init.minimal.args.toSlice(gpa);
    if (args.len < 2) usage();

    const command = args[1];
    const rest = args[2..];
    if (std.mem.eql(u8, command, "env")) {
        try runWithEnv(io, init.environ_map, rest);
    } else if (std.mem.eql(u8, command, "shards")) {
        try runShards(gpa, io, init.environ_map, rest);
    } else if (std.mem.eql(u8, command, "header")) {
        if (rest.len < 2) usage();
        try writeHeader(gpa, io, rest[0], rest[1], rest[2..]);
    } else if (std.mem.eql(u8, command, "builtins")) {
        if (rest.len != 3) usage();
        try writeBuiltinRows(gpa, io, rest[0], rest[1], rest[2]);
    } else if (std.mem.eql(u8, command, "keywords")) {
        if (rest.len != 3) usage();
        try writeKeywordRows(gpa, io, rest[0], rest[1], rest[2]);
    } else if (std.mem.eql(u8, command, "attributes")) {
        if (rest.len != 3) usage();
        try writeAttributeRows(gpa, io, rest[0], rest[1], rest[2]);
    } else if (std.mem.eql(u8, command, "bundle")) {
        if (rest.len < 3) usage();
        try writeBundle(gpa, io, rest[0], rest[1], rest[2..]);
    } else if (std.mem.eql(u8, command, "tidy")) {
        if (rest.len < 6) usage();
        try runClangTidy(gpa, io, rest);
    } else usage();
}

fn splitPair(arg: []const u8) struct { []const u8, []const u8 } {
    const eq = std.mem.indexOfScalar(u8, arg, '=') orelse std.process.fatal("expected KEY=VALUE, found '{s}'", .{arg});
    return .{ arg[0..eq], arg[eq + 1 ..] };
}

/// Adds each `KEY=VALUE` before `--` to the environment, giving what comes after it
fn addEnv(environ_map: *std.process.Environ.Map, args: []const []const u8) ![]const []const u8 {
    const split = for (args, 0..) |arg, i| {
        if (std.mem.eql(u8, arg, "--")) break i;
    } else usage();
    if (split + 1 >= args.len) usage();

    for (args[0..split]) |arg| {
        const key, const value = splitPair(arg);
        try environ_map.put(key, value);
    }
    return args[split + 1 ..];
}

/// Runs each test executable after `--` split into shards, several at once
fn runShards(gpa: std.mem.Allocator, io: Io, environ_map: *std.process.Environ.Map, args: []const []const u8) !void {
    if (args.len < 3) usage();
    const jobs = std.mem.cutPrefix(u8, args[0], "--jobs=") orelse usage();
    const count = std.mem.cutPrefix(u8, args[1], "--count=") orelse usage();
    const seed = std.mem.cutPrefix(u8, args[2], "--seed=") orelse usage();
    const passed = try shards.run(gpa, io, .{
        .jobs = std.fmt.parseInt(usize, jobs, 10) catch usage(),
        .count = std.fmt.parseInt(usize, count, 10) catch usage(),
        .seed = seed,
        .executables = try addEnv(environ_map, args[3..]),
        .environ_map = environ_map,
    });
    if (!passed) std.process.exit(1);
}

/// Runs the program after `--` with each `KEY=VALUE` before it added to its environment
fn runWithEnv(io: Io, environ_map: *std.process.Environ.Map, args: []const []const u8) !void {
    const argv = try addEnv(environ_map, args);
    var child = try std.process.spawn(io, .{ .argv = argv, .environ_map = environ_map });
    switch (try child.wait(io)) {
        .exited => |code| std.process.exit(code),
        else => |term| std.process.fatal("{s} terminated abnormally: {any}", .{ argv[0], term }),
    }
}

/// Writes `<out-dir>/<include-path>` defining each `NAME` as the string literal `VALUE`
fn writeHeader(gpa: std.mem.Allocator, io: Io, out_dir: []const u8, include_path: []const u8, defines: []const []const u8) !void {
    var contents: std.Io.Writer.Allocating = .init(gpa);
    const w = &contents.writer;
    try w.writeAll("#pragma once\n\n");
    for (defines) |define| {
        const name, const value = splitPair(define);
        try w.print("#define {s} \"", .{name});
        for (value) |c| switch (c) {
            '\\', '"' => try w.print("\\{c}", .{c}),
            else => try w.writeByte(c),
        };
        try w.writeAll("\"\n");
    }

    var dir = try Io.Dir.cwd().createDirPathOpen(io, out_dir, .{});
    defer dir.close(io);
    if (std.fs.path.dirname(include_path)) |parent| try dir.createDirPath(io, parent);
    try dir.writeFile(io, .{ .sub_path = include_path, .data = contents.written() });
}

/// The builtin table the compiler and the docs site share, as its JSON file spells it
const BuiltinTable = struct {
    intro: []const []const u8 = &.{},
    sections: []const Section,

    const Section = struct {
        title: []const u8,
        intro: []const []const u8 = &.{},
        builtins: []const Builtin,
    };

    const Builtin = struct {
        name: []const u8,
        signature: []const u8,
        doc: []const []const u8,
        /// A form the parser handles itself, which has no `builtin_t` member
        special: bool = false,
    };
};

/// One `GHOTI_BUILTIN(ALIGN_CAST, "@alignCast")` line per builtin in the table `json`, read from `json_path`
pub fn builtinNames(gpa: std.mem.Allocator, json_path: []const u8, json: []const u8) ![]const u8 {
    const table = std.json.parseFromSliceLeaky(BuiltinTable, gpa, json, .{}) catch |err|
        std.process.fatal("{s}: malformed builtin table: {t}", .{ json_path, err });

    var out: std.ArrayList(u8) = .empty;
    for (table.sections) |section| {
        for (section.builtins) |builtin| {
            if (builtin.special) continue;
            if (builtin.name.len < 2 or builtin.name[0] != '@') {
                std.process.fatal("{s}: '{s}' must be an `@name`", .{ json_path, builtin.name });
            }

            // `@bitSizeOf` is `BIT_SIZE_OF`: a capital after a small letter or digit starts a word
            try out.appendSlice(gpa, "GHOTI_BUILTIN(");
            for (builtin.name[1..], 1..) |c, i| {
                const previous = builtin.name[i - 1];
                if (std.ascii.isUpper(c) and (std.ascii.isLower(previous) or std.ascii.isDigit(previous))) {
                    try out.append(gpa, '_');
                }
                try out.append(gpa, std.ascii.toUpper(c));
            }
            try out.print(gpa, ", \"{s}\")\n", .{builtin.name});
        }
    }
    return out.items;
}

/// Writes `<out-dir>/<include-path>` holding one `{name, signature, section, doc},` row per builtin
fn writeBuiltinRows(gpa: std.mem.Allocator, io: Io, out_dir: []const u8, include_path: []const u8, json_path: []const u8) !void {
    const json = try Io.Dir.cwd().readFileAlloc(io, json_path, gpa, .unlimited);
    const table = std.json.parseFromSliceLeaky(BuiltinTable, gpa, json, .{}) catch |err|
        std.process.fatal("{s}: malformed builtin table: {t}", .{ json_path, err });

    var contents: std.Io.Writer.Allocating = .init(gpa);
    const w = &contents.writer;
    var seen: std.StringHashMapUnmanaged(void) = .empty;
    for (table.sections) |section| {
        for (section.builtins) |builtin| {
            if (!std.mem.startsWith(u8, builtin.signature, builtin.name)) {
                std.process.fatal("{s}: the signature of '{s}' must start with its name", .{ json_path, builtin.name });
            }
            if (builtin.doc.len == 0) std.process.fatal("{s}: '{s}' has no doc", .{ json_path, builtin.name });
            if ((try seen.getOrPut(gpa, builtin.name)).found_existing) {
                std.process.fatal("{s}: '{s}' is listed twice", .{ json_path, builtin.name });
            }

            try w.writeByte('{');
            try writeCxxString(w, builtin.name);
            try w.writeAll(", ");
            try writeCxxString(w, builtin.signature);
            try w.writeAll(", ");
            try writeCxxString(w, section.title);
            try w.writeAll(", ");
            try writeCxxString(w, try plainDoc(gpa, builtin.doc));
            try w.writeAll("},\n");
        }
    }

    var dir = try Io.Dir.cwd().createDirPathOpen(io, out_dir, .{});
    defer dir.close(io);
    if (std.fs.path.dirname(include_path)) |parent| try dir.createDirPath(io, parent);
    try dir.writeFile(io, .{ .sub_path = include_path, .data = contents.written() });
}

/// The keyword table the compiler and the docs site share, as its JSON file spells it
const KeywordTable = struct {
    intro: []const []const u8 = &.{},
    sections: []const Section,

    const Section = struct {
        title: []const u8,
        keywords: []const Keyword,
    };

    const Keyword = struct {
        name: []const u8,
        doc: []const []const u8,
        /// An integer type family or an operator, which the lexer has no keyword for
        keyword: bool = true,
        /// The `keywords::` constant's name, when it isn't the spelling in capitals
        id: ?[]const u8 = null,
        /// The `token_type_t` member it lexes as, when it isn't the constant's name
        token: ?[]const u8 = null,
    };
};

/// One `GHOTI_KEYWORD(FN, "fn", FUNCTION)` line per keyword in the table `json`, read from `json_path`
pub fn keywordNames(gpa: std.mem.Allocator, json_path: []const u8, json: []const u8) ![]const u8 {
    const table = std.json.parseFromSliceLeaky(KeywordTable, gpa, json, .{}) catch |err|
        std.process.fatal("{s}: malformed keyword table: {t}", .{ json_path, err });

    var out: std.ArrayList(u8) = .empty;
    for (table.sections) |section| {
        for (section.keywords) |keyword| {
            if (!keyword.keyword) continue;
            for (keyword.name) |c| {
                if (!std.ascii.isLower(c) and !std.ascii.isDigit(c) and c != '_') {
                    std.process.fatal("{s}: keyword '{s}' must be lowercase letters, digits and '_'", .{ json_path, keyword.name });
                }
            }

            const id = keyword.id orelse try std.ascii.allocUpperString(gpa, keyword.name);
            try out.print(gpa, "GHOTI_KEYWORD({s}, \"{s}\", {s})\n", .{ id, keyword.name, keyword.token orelse id });
        }
    }
    return out.items;
}

/// Writes `<out-dir>/<include-path>` holding one `{name, section, doc, keyword},` row per entry
fn writeKeywordRows(gpa: std.mem.Allocator, io: Io, out_dir: []const u8, include_path: []const u8, json_path: []const u8) !void {
    const json = try Io.Dir.cwd().readFileAlloc(io, json_path, gpa, .unlimited);
    const table = std.json.parseFromSliceLeaky(KeywordTable, gpa, json, .{}) catch |err|
        std.process.fatal("{s}: malformed keyword table: {t}", .{ json_path, err });

    var contents: std.Io.Writer.Allocating = .init(gpa);
    const w = &contents.writer;
    var seen: std.StringHashMapUnmanaged(void) = .empty;
    for (table.sections) |section| {
        for (section.keywords) |keyword| {
            if (keyword.doc.len == 0) std.process.fatal("{s}: '{s}' has no doc", .{ json_path, keyword.name });
            if ((try seen.getOrPut(gpa, keyword.name)).found_existing) {
                std.process.fatal("{s}: '{s}' is listed twice", .{ json_path, keyword.name });
            }

            try w.writeByte('{');
            try writeCxxString(w, keyword.name);
            try w.writeAll(", ");
            try writeCxxString(w, section.title);
            try w.writeAll(", ");
            try writeCxxString(w, try plainDoc(gpa, keyword.doc));
            try w.print(", {}}},\n", .{keyword.keyword});
        }
    }

    var dir = try Io.Dir.cwd().createDirPathOpen(io, out_dir, .{});
    defer dir.close(io);
    if (std.fs.path.dirname(include_path)) |parent| try dir.createDirPath(io, parent);
    try dir.writeFile(io, .{ .sub_path = include_path, .data = contents.written() });
}

/// The attribute table the compiler and the docs site share, as its JSON file spells it
const AttributeTable = struct {
    intro: []const []const u8 = &.{},
    attributes: []const Attribute,

    const Attribute = struct {
        name: []const u8,
        signature: []const u8,
        min_args: u8,
        max_args: u8,
        /// What it may be written on, each an `attribute_target` in small letters
        targets: []const []const u8,
        repeatable: bool = false,
        doc: []const []const u8,
    };

    const targets = [_][]const u8{ "decl", "fn_decl", "fn", "field", "import", "impl", "param" };
};

/// One `GHOTI_ATTRIBUTE(ALIGN, "align", 1, 1, DECL | FN, false)` line per attribute in the table `json`
pub fn attributeNames(gpa: std.mem.Allocator, json_path: []const u8, json: []const u8) ![]const u8 {
    const table = std.json.parseFromSliceLeaky(AttributeTable, gpa, json, .{}) catch |err|
        std.process.fatal("{s}: malformed attribute table: {t}", .{ json_path, err });

    var out: std.ArrayList(u8) = .empty;
    for (table.attributes) |attribute| {
        for (attribute.name) |c| {
            if (!std.ascii.isLower(c) and !std.ascii.isDigit(c) and c != '_') {
                std.process.fatal("{s}: attribute '{s}' must be lowercase letters, digits and '_'", .{ json_path, attribute.name });
            }
        }
        if (attribute.max_args < attribute.min_args) {
            std.process.fatal("{s}: '{s}' takes at most fewer arguments than at least", .{ json_path, attribute.name });
        }
        if (attribute.targets.len == 0) std.process.fatal("{s}: '{s}' has no targets", .{ json_path, attribute.name });

        try out.print(gpa, "GHOTI_ATTRIBUTE({s}, \"{s}\", {d}, {d}, ", .{
            try std.ascii.allocUpperString(gpa, attribute.name), attribute.name, attribute.min_args, attribute.max_args,
        });
        for (attribute.targets, 0..) |target, n| {
            const known = for (AttributeTable.targets) |each| {
                if (std.mem.eql(u8, each, target)) break true;
            } else false;
            if (!known) std.process.fatal("{s}: '{s}' names the unknown target '{s}'", .{ json_path, attribute.name, target });
            if (n > 0) try out.appendSlice(gpa, " | ");
            try out.print(gpa, "attribute_target::{s}", .{try std.ascii.allocUpperString(gpa, target)});
        }
        try out.print(gpa, ", {})\n", .{attribute.repeatable});
    }
    return out.items;
}

/// Writes `<out-dir>/<include-path>` holding one `{name, signature, doc},` row per attribute
fn writeAttributeRows(gpa: std.mem.Allocator, io: Io, out_dir: []const u8, include_path: []const u8, json_path: []const u8) !void {
    const json = try Io.Dir.cwd().readFileAlloc(io, json_path, gpa, .unlimited);
    const table = std.json.parseFromSliceLeaky(AttributeTable, gpa, json, .{}) catch |err|
        std.process.fatal("{s}: malformed attribute table: {t}", .{ json_path, err });

    var contents: std.Io.Writer.Allocating = .init(gpa);
    const w = &contents.writer;
    var seen: std.StringHashMapUnmanaged(void) = .empty;
    for (table.attributes) |attribute| {
        if (!std.mem.startsWith(u8, attribute.signature, attribute.name)) {
            std.process.fatal("{s}: the signature of '{s}' must start with its name", .{ json_path, attribute.name });
        }
        if (attribute.doc.len == 0) std.process.fatal("{s}: '{s}' has no doc", .{ json_path, attribute.name });
        if ((try seen.getOrPut(gpa, attribute.name)).found_existing) {
            std.process.fatal("{s}: '{s}' is listed twice", .{ json_path, attribute.name });
        }

        try w.writeByte('{');
        try writeCxxString(w, attribute.name);
        try w.writeAll(", ");
        try writeCxxString(w, attribute.signature);
        try w.writeAll(", ");
        try writeCxxString(w, try plainDoc(gpa, attribute.doc));
        try w.writeAll("},\n");
    }

    var dir = try Io.Dir.cwd().createDirPathOpen(io, out_dir, .{});
    defer dir.close(io);
    if (std.fs.path.dirname(include_path)) |parent| try dir.createDirPath(io, parent);
    try dir.writeFile(io, .{ .sub_path = include_path, .data = contents.written() });
}

/// `blocks` as one markdown text, each `[text](target)` link cut to its text since an editor can't follow a site path
fn plainDoc(gpa: std.mem.Allocator, blocks: []const []const u8) ![]const u8 {
    var out: std.ArrayList(u8) = .empty;
    for (blocks, 0..) |block, n| {
        if (n > 0) try out.appendSlice(gpa, "\n\n");
        var in_code = false;
        var i: usize = 0;
        while (i < block.len) : (i += 1) {
            const c = block[i];
            if (c == '`') in_code = !in_code;
            const link = if (c == '[' and !in_code) linkAt(block[i..]) else null;
            if (link) |found| {
                try out.appendSlice(gpa, found.text);
                i += found.len - 1;
            } else try out.append(gpa, c);
        }
    }
    return out.items;
}

/// The link `text` starts with, and how many bytes it takes
fn linkAt(text: []const u8) ?struct { text: []const u8, len: usize } {
    const close = std.mem.indexOf(u8, text, "](") orelse return null;
    if (std.mem.indexOfAny(u8, text[1..close], "[\n") != null) return null;
    const end = std.mem.indexOfScalarPos(u8, text, close, ')') orelse return null;
    return .{ .text = text[1..close], .len = end + 1 };
}

/// Writes `<out-dir>/<include-path>` defining `const char <file_name>[]` per file, dots as underscores
fn writeBundle(gpa: std.mem.Allocator, io: Io, out_dir: []const u8, include_path: []const u8, files: []const []const u8) !void {
    var contents: std.Io.Writer.Allocating = .init(gpa);
    const w = &contents.writer;
    for (files) |file| {
        const name = try gpa.dupe(u8, std.fs.path.basename(file));
        std.mem.replaceScalar(u8, name, '.', '_');
        try w.print("const char {s}[] =\n", .{name});

        // One raw literal per line keeps each under the length some compilers cap a literal at
        const text = try Io.Dir.cwd().readFileAlloc(io, file, gpa, .unlimited);
        var lines = std.mem.splitScalar(u8, text, '\n');
        while (lines.next()) |line| {
            try w.print("  R\"x({s})x\" \"\\n\"\n", .{std.mem.trimEnd(u8, line, "\r")});
        }
        try w.writeAll("  ;\n");
    }

    var dir = try Io.Dir.cwd().createDirPathOpen(io, out_dir, .{});
    defer dir.close(io);
    if (std.fs.path.dirname(include_path)) |parent| try dir.createDirPath(io, parent);
    try dir.writeFile(io, .{ .sub_path = include_path, .data = contents.written() });
}

/// Checks every translation unit under each `<dir>`, a path prefix relative to the build root
fn runClangTidy(gpa: std.mem.Allocator, io: Io, args: []const []const u8) !void {
    var options: clang_tidy.Options = .{
        .clang_tidy = args[0],
        .database = args[1],
        .build_root = args[2],
        .cache_dir = args[3],
        .config_file = args[4],
        .scopes = &.{},
    };

    var scopes: std.ArrayList([]const u8) = .empty;
    for (args[5..]) |arg| {
        if (std.mem.startsWith(u8, arg, "--fix-with=")) {
            options.apply_replacements = arg["--fix-with=".len..];
        } else if (std.mem.startsWith(u8, arg, "--resource-headers=")) {
            options.resource_headers = arg["--resource-headers=".len..];
        } else if (std.mem.startsWith(u8, arg, "--jobs=")) {
            options.jobs = std.fmt.parseInt(usize, arg["--jobs=".len..], 10) catch
                std.process.fatal("expected a job count, found '{s}'", .{arg});
        } else try scopes.append(gpa, arg);
    }
    if (scopes.items.len == 0) usage();
    options.scopes = scopes.items;

    try clang_tidy.run(gpa, io, options);
}

fn writeCxxString(w: *std.Io.Writer, text: []const u8) !void {
    try w.writeByte('"');
    for (text) |c| switch (c) {
        '\\', '"' => try w.print("\\{c}", .{c}),
        '\n' => try w.writeAll("\\n"),
        else => try w.writeByte(c),
    };
    try w.writeByte('"');
}

fn usage() noreturn {
    std.process.fatal(
        \\usage:
        \\  build_helper env [KEY=VALUE]... -- <exe> [arg]...
        \\  build_helper shards --jobs=N --count=N --seed=N [KEY=VALUE]... -- <test-exe>...
        \\  build_helper header <out-dir> <include-path> [NAME=VALUE]...
        \\  build_helper builtins <out-dir> <include-path> <table.json>
        \\  build_helper keywords <out-dir> <include-path> <table.json>
        \\  build_helper attributes <out-dir> <include-path> <table.json>
        \\  build_helper bundle <out-dir> <include-path> <file>...
        \\  build_helper tidy <clang-tidy> <compile_commands.json> <build-root> <cache-dir> <config-file> [--fix-with=<clang-apply-replacements>] [--jobs=N] [--resource-headers=<dir>] <dir>...
    , .{});
}
