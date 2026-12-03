//! Build steps that need paths only known once the build runs (install and cache paths), which
//! Zig 0.17 no longer hands to build.zig.
//!
//! Usage:
//!   build_helper env [KEY=VALUE]... -- <exe> [arg]...
//!   build_helper header <out-dir> <include-path> [NAME=VALUE]...
const std = @import("std");
const Io = std.Io;

pub fn main(init: std.process.Init) !void {
    const gpa = init.arena.allocator();
    const io = init.io;
    const args = try init.minimal.args.toSlice(gpa);
    if (args.len < 2) usage();

    const command = args[1];
    const rest = args[2..];
    if (std.mem.eql(u8, command, "env")) {
        try runWithEnv(io, init.environ_map, rest);
    } else if (std.mem.eql(u8, command, "header")) {
        if (rest.len < 2) usage();
        try writeHeader(gpa, io, rest[0], rest[1], rest[2..]);
    } else usage();
}

fn splitPair(arg: []const u8) struct { []const u8, []const u8 } {
    const eq = std.mem.indexOfScalar(u8, arg, '=') orelse std.process.fatal("expected KEY=VALUE, found '{s}'", .{arg});
    return .{ arg[0..eq], arg[eq + 1 ..] };
}

/// Runs the program after `--` with each `KEY=VALUE` before it added to its environment
fn runWithEnv(io: Io, environ_map: *std.process.Environ.Map, args: []const []const u8) !void {
    const split = for (args, 0..) |arg, i| {
        if (std.mem.eql(u8, arg, "--")) break i;
    } else usage();
    if (split + 1 >= args.len) usage();

    for (args[0..split]) |arg| {
        const key, const value = splitPair(arg);
        try environ_map.put(key, value);
    }

    const argv = args[split + 1 ..];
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

fn usage() noreturn {
    std.process.fatal(
        \\usage:
        \\  build_helper env [KEY=VALUE]... -- <exe> [arg]...
        \\  build_helper header <out-dir> <include-path> [NAME=VALUE]...
    , .{});
}
