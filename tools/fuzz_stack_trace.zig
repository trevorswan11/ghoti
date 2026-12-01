//! Stack traces for the fuzz build, whose failed assertions would otherwise print only a message.
//! Prints the calling thread's stack to stderr, with source lines where debug info has them
const std = @import("std");

export fn ghoti_dump_stack_trace() void {
    std.debug.dumpCurrentStackTrace(.{ .first_address = @returnAddress() });
}
