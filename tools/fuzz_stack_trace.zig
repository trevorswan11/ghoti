//! Stack traces for the fuzz build, whose failed assertions would otherwise print only a message

const std = @import("std");

/// Prints the calling thread's stack to stderr, with source lines where debug info has them
export fn ghoti_dump_stack_trace() void {
    std.debug.dumpCurrentStackTrace(.{ .first_address = @returnAddress() });
}
