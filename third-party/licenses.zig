//! The notices a release ships for the software in it
const std = @import("std");

const Notice = struct {
    name: []const u8,
    dependency: []const u8,
    path: []const u8 = "LICENSE",
};

const own_notices = [_]Notice{
    .{ .name = "llvm", .dependency = "llvm", .path = "llvm/LICENSE.TXT" },
    .{ .name = "llvm-blake3", .dependency = "llvm", .path = "llvm/lib/Support/BLAKE3/LICENSE" },
    .{ .name = "llvm-regex", .dependency = "llvm", .path = "llvm/lib/Support/COPYRIGHT.regex" },
    .{ .name = "libxml2", .dependency = "libxml2", .path = "Copyright" },
    .{ .name = "zlib", .dependency = "zlib" },
    .{ .name = "zstd", .dependency = "zstd" },
    .{ .name = "cli11", .dependency = "cli11" },
    .{ .name = "replxx", .dependency = "replxx", .path = "LICENSE.md" },
    .{ .name = "boost", .dependency = "boost_int128" },
    .{ .name = "incbin", .dependency = "incbin", .path = "UNLICENSE" },
    .{ .name = "mingw-w64", .dependency = "mingw_w64", .path = "COPYING" },
    .{ .name = "mingw-w64-runtime", .dependency = "mingw_w64", .path = "COPYING.MinGW-w64-runtime/COPYING.MinGW-w64-runtime.txt" },
    .{ .name = "winpthreads", .dependency = "mingw_w64", .path = "mingw-w64-libraries/winpthreads/COPYING" },
};

const stdx_notices = [_]Notice{
    .{ .name = "fmt", .dependency = "fmt" },
    .{ .name = "spdlog", .dependency = "spdlog" },
    .{ .name = "gsl", .dependency = "gsl" },
    .{ .name = "magic_enum", .dependency = "magic_enum" },
    .{ .name = "nlohmann_json", .dependency = "nlohmann_json", .path = "LICENSE.MIT" },
    .{ .name = "unordered_dense", .dependency = "unordered_dense" },
};

/// A folder of every notice and license
pub fn build(b: *std.Build, stdx_dep: *std.Build.Dependency) std.Build.LazyPath {
    const files = b.addWriteFiles();
    _ = files.addCopyDirectory(b.path("third-party/licenses"), "", .{});
    _ = files.addCopyFile(stdx_dep.path("LICENSE"), "stdx.txt");
    copyNotices(files, b, &own_notices);
    copyNotices(files, stdx_dep.builder, &stdx_notices);
    return files.getDirectory();
}

fn copyNotices(files: *std.Build.Step.WriteFile, owner: *std.Build, notices: []const Notice) void {
    for (notices) |notice| {
        const license = owner.dependency(notice.dependency, .{}).path(notice.path);
        _ = files.addCopyFile(license, owner.fmt("{s}.txt", .{notice.name}));
    }
}
