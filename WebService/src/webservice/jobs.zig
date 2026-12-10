//! Thread-safe registry of live jobs.
//!
//! Each job owns one engine environment. Expiry uses a monotonic clock
//! (`std.Io` clock `.awake`). Mutations are serialized with a blocking
//! `std.Io.Mutex` (futex-backed: waiting threads sleep instead of
//! spin-burning). The lock is never held across script evaluation, so one
//! slow job cannot stall the others.
//!
//! Lifetime rule: `close` removes the job from the registry immediately
//! (later lookups report "not found"), but the environment is only
//! destroyed once in-flight evaluations finish (reference counted; closed
//! jobs with live evaluations wait in a zombie list). `OpenJob` follows
//! the original semantics: create the environment, set the expiry, then
//! execute — a failed script still leaves the job behind.

const std = @import("std");
const abi = @import("../abi.zig");
const value = @import("value.zig");

pub const JobError = error{
    InvalidJobId,
    BadTimeout,
    JobNotFound,
    OutOfMemory,
};

/// Upper bound for timeouts: just over one year. Keeps `timeout_s * ns_per_s`
/// finite and the i128 nanosecond math far from overflow.
pub const max_timeout_s: f64 = 366.0 * 24.0 * 3600.0;

fn checkTimeout(timeout_s: f64) JobError!void {
    if (!std.math.isFinite(timeout_s) or timeout_s < 0 or timeout_s > max_timeout_s) {
        return error.BadTimeout;
    }
}

pub const Job = struct {
    id: []u8, // also the registry map key (same allocation)
    env: abi.Environment,
    expires_ns: i128,
    refs: usize = 0, // in-flight evaluations
    dead: bool = false, // closed/replaced; destroy when refs hit 0
};

pub const JobRegistry = struct {
    allocator: std.mem.Allocator,
    io: std.Io,
    lock: std.Io.Mutex = .init,
    map: std.StringHashMap(*Job) = undefined,
    zombies: std.ArrayListUnmanaged(*Job) = .empty,
    bridge: *const abi.Bridge,

    pub fn init(allocator: std.mem.Allocator, io: std.Io, bridge: *const abi.Bridge) JobRegistry {
        return .{
            .allocator = allocator,
            .io = io,
            .map = std.StringHashMap(*Job).init(allocator),
            .bridge = bridge,
        };
    }

    pub fn deinit(self: *JobRegistry) void {
        self.acquire();
        defer self.release();
        var it = self.map.iterator();
        while (it.next()) |entry| self.destroyJob(entry.value_ptr.*);
        self.map.deinit();
        for (self.zombies.items) |job| self.destroyJob(job);
        self.zombies.deinit(self.allocator);
    }

    fn acquire(self: *JobRegistry) void {
        self.lock.lockUncancelable(self.io);
    }

    fn release(self: *JobRegistry) void {
        self.lock.unlock(self.io);
    }

    fn nowNs(self: *JobRegistry) i128 {
        return @intCast(std.Io.Timestamp.now(self.io, .awake).nanoseconds);
    }

    fn expiryNs(self: *JobRegistry, timeout_s: f64) i128 {
        // `timeout_s` is validated by checkTimeout: finite, >= 0, bounded.
        const delta: i128 = @intFromFloat(timeout_s * @as(f64, std.time.ns_per_s));
        return self.nowNs() + delta;
    }

    fn destroyJob(self: *JobRegistry, job: *Job) void {
        // NOTE: this runs under the registry mutex, so a real engine's
        // environment destructor briefly blocks other registry ops. That is
        // intentional: the env must not be destroyed while any evaluation
        // still references it (see refs/zombies below).
        job.env.deinit();
        self.allocator.free(job.id);
        self.allocator.destroy(job);
    }

    /// Mark a registry-resident job dead and detach it. The caller must hold
    /// the lock. The job is destroyed immediately when no evaluation is
    /// in flight, otherwise parked on the zombie list.
    fn detachLocked(self: *JobRegistry, id: []const u8) void {
        const kv = self.map.fetchRemove(id) orelse return;
        const job = kv.value;
        job.dead = true;
        if (job.refs == 0) {
            self.destroyJob(job);
        } else {
            // Parked until the last in-flight evaluation calls
            // releaseRefLocked (which holds a raw pointer to this job).
            self.zombies.append(self.allocator, job) catch {
                // Allocation failure path: the job is unreachable from the
                // map and the zombie list, but every in-flight evaluation
                // still holds its pointer and releaseRefLocked destroys it
                // exactly once. Leaking here would only strand memory, so
                // prefer a leak over use-after-free.
                return;
            };
        }
    }

    fn removeZombieLocked(self: *JobRegistry, job: *Job) void {
        for (self.zombies.items, 0..) |z, i| {
            if (z == job) {
                _ = self.zombies.swapRemove(i);
                return;
            }
        }
    }

    /// Release one evaluation reference. The caller must hold the lock.
    /// Destroys the job when the last in-flight evaluation of a dead
    /// (closed/replaced) job ends. Shared by `open` and `execute` so the
    /// two paths cannot drift.
    fn releaseRefLocked(self: *JobRegistry, job: *Job) void {
        job.refs -= 1;
        if (job.refs == 0 and job.dead) {
            self.removeZombieLocked(job);
            self.destroyJob(job);
        }
    }

    pub fn count(self: *JobRegistry) usize {
        self.acquire();
        defer self.release();
        return self.map.count();
    }

    /// Open (or replace) a job: create the environment, set the expiry, then
    /// evaluate `script`. The job remains registered even when evaluation
    /// fails (matches the original `CWebService::OpenJob` order).
    /// Returns engine-owned-message outcomes; the caller must `deinit`.
    pub fn open(
        self: *JobRegistry,
        id: []const u8,
        script: [:0]const u8,
        args: []const [:0]const u8,
        timeout_s: f64,
    ) (JobError || std.mem.Allocator.Error)!abi.EvalOutcome {
        if (!value.isValidJobId(id)) return error.InvalidJobId;
        try checkTimeout(timeout_s);

        // Fast, lock-free setup first; only map surgery takes the lock.
        var env = self.bridge.createEnv() catch return error.OutOfMemory;
        errdefer env.deinit();
        const owned_id = self.allocator.dupe(u8, id) catch {
            return error.OutOfMemory;
        };
        errdefer self.allocator.free(owned_id);
        const job = self.allocator.create(Job) catch {
            return error.OutOfMemory;
        };
        errdefer self.allocator.destroy(job);

        self.acquire();
        self.detachLocked(id); // replace semantics: retire any existing job
        job.* = .{
            .id = owned_id,
            .env = env,
            .expires_ns = self.expiryNs(timeout_s),
        };
        self.map.put(owned_id, job) catch {
            self.release();
            return error.OutOfMemory;
        };
        // H1.1: hold a reference across the evaluation below, exactly like
        // `execute` does — otherwise a concurrent close would destroy the
        // environment out from under the in-flight eval.
        job.refs += 1;
        const live_env = job.env;
        self.release();

        // Evaluated outside the lock so slow scripts don't stall the registry.
        const outcome = live_env.eval(.{ .source = script, .args = args }, self.allocator) catch |e| e;

        self.acquire();
        defer self.release();
        self.releaseRefLocked(job);
        return outcome;
    }

    pub fn execute(
        self: *JobRegistry,
        id: []const u8,
        script: [:0]const u8,
        args: []const [:0]const u8,
    ) (JobError || std.mem.Allocator.Error)!abi.EvalOutcome {
        if (!value.isValidJobId(id)) return error.InvalidJobId;
        self.acquire();
        const job = self.map.get(id) orelse {
            self.release();
            return error.JobNotFound;
        };
        job.refs += 1;
        const live_env = job.env;
        self.release();

        const outcome = live_env.eval(.{ .source = script, .args = args }, self.allocator) catch |e| e;

        self.acquire();
        defer self.release();
        self.releaseRefLocked(job);
        return outcome;
    }

    fn acquireEnv(self: *JobRegistry, id: []const u8) JobError!struct { job: *Job, env: abi.Environment } {
        if (!value.isValidJobId(id)) return error.InvalidJobId;
        self.acquire();
        errdefer self.release();
        const job = self.map.get(id) orelse return error.JobNotFound;
        job.refs += 1;
        self.release();
        // Balanced by releaseEnv; errdefer above fired only on early return.
        return .{ .job = job, .env = job.env };
    }

    fn releaseEnv(self: *JobRegistry, job: *Job) void {
        self.acquire();
        defer self.release();
        self.releaseRefLocked(job);
    }

    /// Studio remote play: load a serialized place into the job env.
    pub fn loadPlace(self: *JobRegistry, id: []const u8, xml: [:0]const u8) (JobError || std.mem.Allocator.Error)!abi.PlaceOutcome {
        const held = try self.acquireEnv(id);
        defer self.releaseEnv(held.job);
        return held.env.loadPlace(xml, self.allocator);
    }

    /// Studio remote play: step physics + scripts by dt seconds.
    /// `parts` optionally streams client-authoritative transforms
    /// (the local character) into the engine before stepping.
    pub fn step(self: *JobRegistry, id: []const u8, dt: f64, parts: []const abi.PartTransform) (JobError || std.mem.Allocator.Error)!abi.StepOutcome {
        const held = try self.acquireEnv(id);
        defer self.releaseEnv(held.job);
        for (parts) |part| {
            var applied = held.env.setPart(part, self.allocator) catch return error.OutOfMemory;
            defer applied.deinit(self.allocator);
            if (applied == .err and applied.err.status != .not_found) {
                // Includes engines without pfws_env_set_part: character
                // streaming is skipped, world stepping continues.
                return .{ .err = .{ .status = applied.err.status, .message = try self.allocator.dupe(u8, applied.err.message) } };
            }
            // not_found = stale part guid (respawn): ignore.
        }
        return held.env.step(dt, self.allocator);
    }

    /// Studio remote play: JSON snapshot of the job env's parts.
    pub fn snapshot(self: *JobRegistry, id: []const u8) (JobError || std.mem.Allocator.Error)!abi.SnapshotOutcome {
        const held = try self.acquireEnv(id);
        defer self.releaseEnv(held.job);
        return held.env.snapshot(self.allocator);
    }

    /// Refresh the expiry; returns seconds remaining afterwards.
    pub fn touch(self: *JobRegistry, id: []const u8, timeout_s: f64) JobError!f64 {
        if (!value.isValidJobId(id)) return error.InvalidJobId;
        try checkTimeout(timeout_s);
        self.acquire();
        defer self.release();
        const job = self.map.get(id) orelse return error.JobNotFound;
        job.expires_ns = self.expiryNs(timeout_s);
        const remaining_ns = job.expires_ns - self.nowNs();
        return @as(f64, @floatFromInt(remaining_ns)) / @as(f64, std.time.ns_per_s);
    }

    /// Closing a missing job is a no-op success (matches the original).
    /// Destruction of the environment is deferred while evaluations fly.
    pub fn close(self: *JobRegistry, id: []const u8) JobError!void {
        if (!value.isValidJobId(id)) return error.InvalidJobId;
        self.acquire();
        defer self.release();
        self.detachLocked(id);
    }

    /// Seconds remaining; negative when already expired.
    pub fn getTimeout(self: *JobRegistry, id: []const u8) JobError!f64 {
        if (!value.isValidJobId(id)) return error.InvalidJobId;
        self.acquire();
        defer self.release();
        const job = self.map.get(id) orelse return error.JobNotFound;
        const remaining_ns = job.expires_ns - self.nowNs();
        return @as(f64, @floatFromInt(remaining_ns)) / @as(f64, std.time.ns_per_s);
    }

    /// Close every job not in `active`. Returns the number closed.
    pub fn closeOrphaned(self: *JobRegistry, active: []const []const u8) std.mem.Allocator.Error!usize {
        self.acquire();
        defer self.release();
        var doomed: std.ArrayListUnmanaged([]const u8) = .empty;
        defer doomed.deinit(self.allocator);
        var it = self.map.iterator();
        while (it.next()) |entry| {
            var keep = false;
            for (active) |a| {
                if (std.mem.eql(u8, a, entry.key_ptr.*)) {
                    keep = true;
                    break;
                }
            }
            if (!keep) try doomed.append(self.allocator, entry.key_ptr.*);
        }
        for (doomed.items) |key| self.detachLocked(key);
        return doomed.items.len;
    }

    pub fn closeAll(self: *JobRegistry) std.mem.Allocator.Error!usize {
        self.acquire();
        defer self.release();
        var doomed: std.ArrayListUnmanaged([]const u8) = .empty;
        defer doomed.deinit(self.allocator);
        var it = self.map.iterator();
        while (it.next()) |entry| {
            doomed.append(self.allocator, entry.key_ptr.*) catch continue;
        }
        for (doomed.items) |key| self.detachLocked(key);
        return doomed.items.len;
    }

    pub fn closeTimedout(self: *JobRegistry) std.mem.Allocator.Error!usize {
        self.acquire();
        defer self.release();
        const now = self.nowNs();
        var doomed: std.ArrayListUnmanaged([]const u8) = .empty;
        defer doomed.deinit(self.allocator);
        var it = self.map.iterator();
        while (it.next()) |entry| {
            if (entry.value_ptr.*.expires_ns <= now) {
                doomed.append(self.allocator, entry.key_ptr.*) catch continue;
            }
        }
        for (doomed.items) |key| self.detachLocked(key);
        return doomed.items.len;
    }

    pub fn allIds(self: *JobRegistry, allocator: std.mem.Allocator) std.mem.Allocator.Error![][]u8 {
        self.acquire();
        defer self.release();
        var out = try allocator.alloc([]u8, self.map.count());
        var it = self.map.iterator();
        var i: usize = 0;
        errdefer {
            for (out[0..i]) |id| allocator.free(id);
            allocator.free(out);
        }
        while (it.next()) |entry| {
            out[i] = try allocator.dupe(u8, entry.key_ptr.*);
            i += 1;
        }
        return out;
    }

    /// Test-only hook: force a job's expiry to an absolute monotonic
    /// timestamp (lets timeout tests be deterministic).
    pub fn debugSetExpiry(self: *JobRegistry, id: []const u8, expires_ns: i128) JobError!void {
        if (!value.isValidJobId(id)) return error.InvalidJobId;
        self.acquire();
        defer self.release();
        const job = self.map.get(id) orelse return error.JobNotFound;
        job.expires_ns = expires_ns;
    }

    /// Test-only hook: current monotonic time in nanoseconds.
    pub fn debugNowNs(self: *JobRegistry) i128 {
        return self.nowNs();
    }
};

const testing = std.testing;

test "open / execute / close" {
    var bridge = try abi.Bridge.initMock();
    defer bridge.deinit();
    var reg = JobRegistry.init(testing.allocator, testing.io, &bridge);
    defer reg.deinit();

    var opened = try reg.open("job1", "return 1 + 2", &.{}, 60);
    defer opened.deinit(testing.allocator);
    try testing.expect(opened == .ok);
    try testing.expectEqualStrings("3", opened.ok[0].text.?);
    try testing.expectEqual(@as(usize, 1), reg.count());

    var ran = try reg.execute("job1", "return 40 + 2", &.{});
    defer ran.deinit(testing.allocator);
    try testing.expectEqualStrings("42", ran.ok[0].text.?);

    try reg.close("job1");
    try testing.expectEqual(@as(usize, 0), reg.count());
    // Missing close is a no-op success.
    try reg.close("job1");
    // Missing execute is an error.
    try testing.expectError(error.JobNotFound, reg.execute("job1", "return 1", &.{}));
}

test "invalid ids and timeouts rejected" {
    var bridge = try abi.Bridge.initMock();
    defer bridge.deinit();
    var reg = JobRegistry.init(testing.allocator, testing.io, &bridge);
    defer reg.deinit();
    try testing.expectError(error.InvalidJobId, reg.open("has space", "return 1", &.{}, 60));
    try testing.expectError(error.InvalidJobId, reg.execute("", "return 1", &.{}));
    try testing.expectError(error.InvalidJobId, reg.touch("has space", 60));
    try testing.expectError(error.JobNotFound, reg.touch("ghost", 60));
    try testing.expectError(error.BadTimeout, reg.touch("job1", -1));
    try testing.expectError(error.BadTimeout, reg.open("job1", "return 1", &.{}, std.math.nan(f64)));
    // C1: astronomic timeouts must be rejected, not crash the process.
    try testing.expectError(error.BadTimeout, reg.open("job1", "return 1", &.{}, 1e300));
    try testing.expectError(error.BadTimeout, reg.open("job1", "return 1", &.{}, std.math.inf(f64)));
    try testing.expectError(error.BadTimeout, reg.open("job1", "return 1", &.{}, max_timeout_s + 1));
    var ok = try reg.open("job1", "return 1", &.{}, max_timeout_s);
    ok.deinit(testing.allocator);
    try testing.expectEqual(@as(usize, 1), reg.count());
}

test "touch refreshes timeout and returns remaining" {    var bridge = try abi.Bridge.initMock();
    defer bridge.deinit();
    var reg = JobRegistry.init(testing.allocator, testing.io, &bridge);
    defer reg.deinit();

    var opened = try reg.open("j", "return 1", &.{}, 0.001);
    opened.deinit(testing.allocator);
    const before = try reg.getTimeout("j");
    const after = try reg.touch("j", 60);
    try testing.expect(after > before);
    try testing.expect(after > 50 and after <= 60);
}

test "negative timeout and deterministic timedout" {
    var bridge = try abi.Bridge.initMock();
    defer bridge.deinit();
    var reg = JobRegistry.init(testing.allocator, testing.io, &bridge);
    defer reg.deinit();

    var opened = try reg.open("neg", "return 1", &.{}, 60);
    opened.deinit(testing.allocator);
    // Force expiry into the past: GetTimeout must report negative seconds.
    try reg.debugSetExpiry("neg", reg.debugNowNs() - 5 * std.time.ns_per_s);
    const remaining = try reg.getTimeout("neg");
    try testing.expect(remaining < 0 and remaining <= -4.9);
    // CloseTimedoutJobs closes exactly this one, deterministically.
    try testing.expectEqual(@as(usize, 1), try reg.closeTimedout());
    try testing.expectEqual(@as(usize, 0), reg.count());
}

test "orphans / timedout / all" {
    var bridge = try abi.Bridge.initMock();
    defer bridge.deinit();
    var reg = JobRegistry.init(testing.allocator, testing.io, &bridge);
    defer reg.deinit();

    var a = try reg.open("a", "return 1", &.{}, 60);
    a.deinit(testing.allocator);
    var b = try reg.open("b", "return 1", &.{}, 60);
    b.deinit(testing.allocator);
    var c = try reg.open("c", "return 1", &.{}, 60);
    c.deinit(testing.allocator);
    // Expire "c" deterministically instead of racing the clock.
    try reg.debugSetExpiry("c", reg.debugNowNs() - 1);

    const closed = try reg.closeOrphaned(&.{ "a", "missing-ok" });
    try testing.expectEqual(@as(usize, 2), closed);
    try testing.expectEqual(@as(usize, 1), reg.count());

    try testing.expectEqual(@as(usize, 0), try reg.closeTimedout());

    const n = try reg.closeAll();
    try testing.expectEqual(@as(usize, 1), n);
    try testing.expectEqual(@as(usize, 0), try reg.closeTimedout());
}

test "failed script still leaves the job (OpenJob order)" {
    var bridge = try abi.Bridge.initMock();
    defer bridge.deinit();
    var reg = JobRegistry.init(testing.allocator, testing.io, &bridge);
    defer reg.deinit();

    var bad = try reg.open("bad", "this is not lua", &.{}, 60);
    defer bad.deinit(testing.allocator);
    try testing.expect(bad == .err);
    // M1: create, set expiry, then execute — the job survives eval failure.
    try testing.expectEqual(@as(usize, 1), reg.count());
    var retry = try reg.execute("bad", "return 7", &.{});
    defer retry.deinit(testing.allocator);
    try testing.expectEqualStrings("7", retry.ok[0].text.?);
}

test "concurrent open/execute/touch/close" {
    var bridge = try abi.Bridge.initMock();
    defer bridge.deinit();
    var reg = JobRegistry.init(testing.allocator, testing.io, &bridge);
    defer reg.deinit();

    const Worker = struct {
        fn run(r: *JobRegistry, seed: usize) void {
            var buf: [32]u8 = undefined;
            var i: usize = 0;
            while (i < 25) : (i += 1) {
                const id = std.fmt.bufPrint(&buf, "w{d}-{d}", .{ seed, i }) catch continue;
                var opened = r.open(id, "return 1 + 1", &.{}, 60) catch continue;
                opened.deinit(testing.allocator);
                var ran = r.execute(id, "return 2 + 2", &.{}) catch continue;
                ran.deinit(testing.allocator);
                _ = r.touch(id, 60) catch {};
                _ = r.getTimeout(id) catch {};
                r.close(id) catch {};
            }
        }
    };

    var threads: [8]std.Thread = undefined;
    for (&threads, 0..) |*t, i| {
        t.* = std.Thread.spawn(.{}, Worker.run, .{ &reg, i }) catch @panic("spawn failed");
    }
    for (&threads) |*t| t.join();

    try testing.expectEqual(@as(usize, 0), reg.count());
    const leftovers = try reg.allIds(testing.allocator);
    defer {
        for (leftovers) |id| testing.allocator.free(id);
        testing.allocator.free(leftovers);
    }
    try testing.expectEqual(@as(usize, 0), leftovers.len);
}

test "close during in-flight open eval defers env destruction (H1.1)" {
    // Deterministic regression test for the open/eval race: a fake engine
    // whose eval blocks on a test gate lets us overlap close() with an
    // in-flight open() evaluation exactly. The environment must not be
    // destroyed while the eval runs, and must be destroyed exactly once.
    const Gate = struct {
        var entered: std.atomic.Value(bool) = std.atomic.Value(bool).init(false);
        var release_eval: std.atomic.Value(bool) = std.atomic.Value(bool).init(false);
        var eval_active: std.atomic.Value(bool) = std.atomic.Value(bool).init(false);
        var destroyed_while_active: std.atomic.Value(bool) = std.atomic.Value(bool).init(false);
        var destroy_count: std.atomic.Value(u32) = std.atomic.Value(u32).init(0);
        var dummy_engine: u8 = 0;
        var dummy_env: u8 = 1;

        fn abiVersion() callconv(.c) u32 {
            return abi.ABI_VERSION;
        }
        fn engineCreate(opts: *const abi.Options, out: *?*abi.OpaqueEngine, out_error: *? [*:0]const u8) callconv(.c) abi.Status {
            _ = opts;
            _ = out_error;
            out.* = @ptrCast(&dummy_engine);
            return .ok;
        }
        fn engineDestroy(engine: *abi.OpaqueEngine) callconv(.c) void {
            _ = engine;
        }
        fn envCreate(engine: *abi.OpaqueEngine, out: *?*abi.OpaqueEnv, out_error: *? [*:0]const u8) callconv(.c) abi.Status {
            _ = engine;
            _ = out_error;
            out.* = @ptrCast(&dummy_env);
            return .ok;
        }
        fn envDestroy(env: *abi.OpaqueEnv) callconv(.c) void {
            _ = env;
            if (eval_active.load(.seq_cst)) destroyed_while_active.store(true, .seq_cst);
            _ = destroy_count.fetchAdd(1, .seq_cst);
        }
        fn envEval(
            env: *abi.OpaqueEnv,
            req: *const abi.EvalRequest,
            out_values: *?[*]abi.Value,
            out_count: *usize,
            out_error: *? [*:0]const u8,
        ) callconv(.c) abi.Status {
            _ = env;
            _ = req;
            _ = out_error;
            eval_active.store(true, .seq_cst);
            entered.store(true, .seq_cst);
            while (!release_eval.load(.seq_cst)) std.atomic.spinLoopHint();
            eval_active.store(false, .seq_cst);
            out_values.* = null;
            out_count.* = 0;
            return .ok;
        }
        fn takeLogs(engine: *abi.OpaqueEngine, max: usize, out: *?[*]abi.LogMessage, out_count: *usize) callconv(.c) abi.Status {
            _ = engine;
            _ = max;
            out.* = null;
            out_count.* = 0;
            return .ok;
        }
        fn freeString(s: [*:0]const u8) callconv(.c) void {
            _ = s;
        }
        fn freeValues(values: ?[*]abi.Value, count: usize) callconv(.c) void {
            _ = values;
            _ = count;
        }
        fn freeLogs(msgs: ?[*]abi.LogMessage, count: usize) callconv(.c) void {
            _ = msgs;
            _ = count;
        }
    };

    var gate_bridge = abi.Bridge{
        .vt = .{
            .abi_version = Gate.abiVersion,
            .engine_create = Gate.engineCreate,
            .engine_destroy = Gate.engineDestroy,
            .env_create = Gate.envCreate,
            .env_destroy = Gate.envDestroy,
            .env_eval = Gate.envEval,
            .take_logs = Gate.takeLogs,
            .free_string = Gate.freeString,
            .free_values = Gate.freeValues,
            .free_logs = Gate.freeLogs,
        },
        .lib = null,
        .engine = @ptrCast(&Gate.dummy_engine),
        .backend_name = "gate",
    };
    var reg = JobRegistry.init(testing.allocator, testing.io, &gate_bridge);
    defer reg.deinit();

    const Worker = struct {
        fn run(r: *JobRegistry) void {
            var outcome = r.open("x", "slow", &.{}, 60) catch return;
            outcome.deinit(testing.allocator);
        }
    };
    const t = try std.Thread.spawn(.{}, Worker.run, .{&reg});

    // Wait (bounded) until the worker is inside the gate's eval.
    var spins: usize = 0;
    while (!Gate.entered.load(.seq_cst)) : (spins += 1) {
        if (spins > 100_000_000) return error.TestUnexpectedResult;
        std.atomic.spinLoopHint();
    }

    // Close must succeed while the eval is in flight, without destroying
    // the environment out from under it.
    try reg.close("x");
    try testing.expect(!Gate.destroyed_while_active.load(.seq_cst));
    try testing.expectEqual(@as(u32, 0), Gate.destroy_count.load(.seq_cst));
    try testing.expectEqual(@as(usize, 0), reg.count());

    Gate.release_eval.store(true, .seq_cst);
    t.join();

    // Exactly-once destruction after the eval finished.
    try testing.expect(!Gate.destroyed_while_active.load(.seq_cst));
    try testing.expectEqual(@as(u32, 1), Gate.destroy_count.load(.seq_cst));
    try testing.expectEqual(@as(usize, 0), reg.count());
}
