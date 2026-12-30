//! Runs test executables split into shards, several at once, keeping each shard's output whole.
const std = @import("std");
const Io = std.Io;

pub const Options = struct {
    /// How many processes run at once
    jobs: usize,
    /// How many processes each executable is split across
    count: usize,
    /// The order the tests are shuffled into, which every shard has to share
    seed: []const u8,
    executables: []const []const u8,
    environ_map: *const std.process.Environ.Map,
};

const Runner = struct {
    gpa: std.mem.Allocator,
    io: Io,
    options: Options,
    next: std.atomic.Value(usize) = .init(0),
    mutex: Io.Mutex = .init,
    done: usize = 0,
    failed: std.ArrayList([]const u8) = .empty,

    fn total(self: *const Runner) usize {
        return self.options.executables.len * self.options.count;
    }

    fn worker(self: *Runner) Io.Cancelable!void {
        while (true) {
            const index = self.next.fetchAdd(1, .monotonic);
            if (index >= self.total()) return;
            // The executables take turns, so the slower one's shards don't all come last
            const executable = self.options.executables[index % self.options.executables.len];
            const shard = index / self.options.executables.len;
            const name = std.fmt.allocPrint(self.gpa, "{s} {d}/{d}", .{
                std.fs.path.stem(executable),
                shard + 1,
                self.options.count,
            }) catch @panic("out of memory");

            const began = Io.Timestamp.now(self.io, .awake);
            const result = self.run(executable, shard);
            const seconds = @divTrunc(began.durationTo(.now(self.io, .awake)).nanoseconds, std.time.ns_per_s);
            try self.report(name, @intCast(seconds), result);
        }
    }

    fn run(self: *Runner, executable: []const u8, shard: usize) std.process.RunError!std.process.RunResult {
        const count = std.fmt.allocPrint(self.gpa, "{d}", .{self.options.count}) catch @panic("out of memory");
        const index = std.fmt.allocPrint(self.gpa, "{d}", .{shard}) catch @panic("out of memory");
        // Shards only split a suite between them when they shuffle it the same way
        return std.process.run(self.gpa, self.io, .{
            .argv = &.{ executable, "--shard-count", count, "--shard-index", index, "--rng-seed", self.options.seed },
            .environ_map = self.options.environ_map,
        });
    }

    fn report(
        self: *Runner,
        name: []const u8,
        seconds: u64,
        result: std.process.RunError!std.process.RunResult,
    ) Io.Cancelable!void {
        try self.mutex.lock(self.io);
        defer self.mutex.unlock(self.io);
        self.done += 1;

        const ran = result catch |err| {
            std.debug.print("[{d}/{d}] {s} could not run: {t}\n", .{ self.done, self.total(), name, err });
            self.failed.append(self.gpa, name) catch @panic("out of memory");
            return;
        };
        const passed = switch (ran.term) {
            .exited => |code| code == 0,
            else => false,
        };
        if (passed) {
            std.debug.print("[{d}/{d}] {s} passed in {d} s\n", .{ self.done, self.total(), name, seconds });
            return;
        }

        std.debug.print("{s}{s}[{d}/{d}] {s} failed after {d} s: {any}\n", .{
            ran.stderr,
            ran.stdout,
            self.done,
            self.total(),
            name,
            seconds,
            ran.term,
        });
        self.failed.append(self.gpa, name) catch @panic("out of memory");
    }
};

/// Runs every shard, giving whether all of them passed
pub fn run(gpa: std.mem.Allocator, io: Io, options: Options) !bool {
    var runner: Runner = .{ .gpa = gpa, .io = io, .options = options };
    const jobs = @min(@max(options.jobs, 1), runner.total());
    std.debug.print("running {d} test shards, {d} at a time\n", .{ runner.total(), jobs });

    var group: Io.Group = .init;
    for (0..jobs) |_| group.concurrent(io, Runner.worker, .{&runner}) catch try runner.worker();
    try group.await(io);

    if (runner.failed.items.len == 0) return true;
    std.debug.print("{d} of {d} test shards failed:\n", .{ runner.failed.items.len, runner.total() });
    for (runner.failed.items) |name| std.debug.print("  {s}\n", .{name});
    return false;
}
