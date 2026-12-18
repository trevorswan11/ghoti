//! Writes a copy of an upstream source file with a patch applied, so LLVM's own sources stay as
//! fetched and the changes ghoti carries live in `third-party/llvm/patches`.
//!
//! Usage:
//!   patch_source <source> <patch> <output>
//!
//! A patch is a list of hunks, each text to find and the text to put in its place:
//!   @@@ find
//!   <text, which must occur exactly once in the source>
//!   @@@ replace
//!   <text>
//!   @@@ end
//! Lines outside a hunk are comments.
const std = @import("std");
const Io = std.Io;

pub fn main(init: std.process.Init) !void {
    const gpa = init.arena.allocator();
    const io = init.io;
    const args = try init.minimal.args.toSlice(gpa);
    if (args.len != 4) std.process.fatal("usage: patch_source <source> <patch> <output>", .{});

    const source_path, const patch_path, const output_path = .{ args[1], args[2], args[3] };
    const cwd = Io.Dir.cwd();
    var text = try cwd.readFileAlloc(io, source_path, gpa, .unlimited);
    const patch = try cwd.readFileAlloc(io, patch_path, gpa, .unlimited);

    var hunks: usize = 0;
    var lines = std.mem.splitScalar(u8, patch, '\n');
    while (nextHunk(gpa, &lines, patch_path)) |hunk| : (hunks += 1) {
        const at = std.mem.indexOf(u8, text, hunk.find) orelse
            std.process.fatal("{s}: hunk {d} is not in {s}", .{ patch_path, hunks + 1, source_path });
        if (std.mem.indexOfPos(u8, text, at + 1, hunk.find) != null) {
            std.process.fatal("{s}: hunk {d} occurs more than once in {s}", .{ patch_path, hunks + 1, source_path });
        }
        text = try std.mem.concat(gpa, u8, &.{ text[0..at], hunk.replace, text[at + hunk.find.len ..] });
    }
    if (hunks == 0) std.process.fatal("{s}: no hunks", .{patch_path});

    if (std.fs.path.dirname(output_path)) |parent| try cwd.createDirPath(io, parent);
    try cwd.writeFile(io, .{ .sub_path = output_path, .data = text });
}

const Hunk = struct { find: []const u8, replace: []const u8 };

/// The next hunk of the patch, each part with the line breaks it was written with
fn nextHunk(gpa: std.mem.Allocator, lines: *std.mem.SplitIterator(u8, .scalar), patch_path: []const u8) ?Hunk {
    while (lines.next()) |line| {
        if (!std.mem.eql(u8, trimCr(line), "@@@ find")) continue;
        const find = readUntil(gpa, lines, "@@@ replace", patch_path);
        const replace = readUntil(gpa, lines, "@@@ end", patch_path);
        if (find.len == 0) std.process.fatal("{s}: a hunk finds nothing", .{patch_path});
        return .{ .find = find, .replace = replace };
    }
    return null;
}

fn readUntil(gpa: std.mem.Allocator, lines: *std.mem.SplitIterator(u8, .scalar), marker: []const u8, patch_path: []const u8) []const u8 {
    var out: std.ArrayList(u8) = .empty;
    while (lines.next()) |line| {
        if (std.mem.eql(u8, trimCr(line), marker)) return out.items;
        out.appendSlice(gpa, trimCr(line)) catch @panic("OOM");
        out.append(gpa, '\n') catch @panic("OOM");
    }
    std.process.fatal("{s}: expected '{s}'", .{ patch_path, marker });
}

fn trimCr(line: []const u8) []const u8 {
    return std.mem.trimEnd(u8, line, "\r");
}
