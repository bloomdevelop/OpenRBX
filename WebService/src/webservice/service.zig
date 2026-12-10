//! Operation dispatch: the 15 WebService operations.
//!
//! `Service` owns a `JobRegistry`, the engine `Bridge`, and the version
//! string. Fallible operations return `Outcome(T)`, which carries either the
//! payload or a `ServiceFault` (code + message) with engine messages
//! preserved. The HTTP layer renders outcomes as SOAP responses/faults or
//! JSON. Call `outcome.deinit(service.allocator)` when done.

const std = @import("std");
const abi = @import("../abi.zig");
const jobs = @import("jobs.zig");
const eval_mod = @import("eval.zig");

pub const FaultCode = enum {
    invalid_job_id,
    job_not_found,
    eval_failed,
    unsupported_language,
    engine_error,
    invalid_argument,

    pub fn name(self: FaultCode) []const u8 {
        return @tagName(self);
    }
};

pub const ServiceFault = struct {
    code: FaultCode,
    message: []u8,
};

pub fn Outcome(comptime T: type) type {
    return union(enum) {
        ok: T,
        err: ServiceFault,

        pub fn deinit(self: *@This(), allocator: std.mem.Allocator) void {
            switch (self.*) {
                .ok => |*payload| freePayload(allocator, payload),
                .err => |*f| allocator.free(f.message),
            }
            self.* = undefined;
        }

        fn freePayload(allocator: std.mem.Allocator, payload: *T) void {
            if (T == []abi.OwnedValue) {
                abi.OwnedValue.deinitSlice(payload.*, allocator);
            } else if (T == []abi.OwnedLog) {
                abi.OwnedLog.deinitSlice(payload.*, allocator);
            } else if (T == JobList) {
                for (payload.jobs) |id| allocator.free(id);
                allocator.free(payload.jobs);
            } else if (T == []u8) {
                allocator.free(payload.*);
            } else {
                // Scalars (f64, usize, void) and borrowed strings need no cleanup.
            }
        }
    };
}

pub const JobList = struct {
    jobs: [][]u8,
};

pub const StatusInfo = struct {
    version: []const u8,
    environment_count: usize,
};

pub const Service = struct {
    allocator: std.mem.Allocator,
    jobs: jobs.JobRegistry,
    bridge: *abi.Bridge,
    version: []u8,

    /// Takes ownership of `bridge_box` (heap-allocated Bridge).
    pub fn init(
        allocator: std.mem.Allocator,
        io: std.Io,
        bridge_box: *abi.Bridge,
        version: []const u8,
    ) std.mem.Allocator.Error!Service {
        const owned_version = try allocator.dupe(u8, version);
        errdefer allocator.free(owned_version);
        return .{
            .allocator = allocator,
            .jobs = jobs.JobRegistry.init(allocator, io, bridge_box),
            .bridge = bridge_box,
            .version = owned_version,
        };
    }

    pub fn deinit(self: *Service) void {
        self.jobs.deinit();
        self.bridge.deinit();
        self.allocator.destroy(self.bridge);
        self.allocator.free(self.version);
        self.* = undefined;
    }

    // -- trivial ops ---------------------------------------------------------

    pub fn helloWorld(self: *const Service) []const u8 {
        _ = self;
        return "Hello World";
    }

    pub fn getVersion(self: *const Service) []const u8 {
        return self.version;
    }

    pub fn getStatus(self: *Service) StatusInfo {
        return .{ .version = self.version, .environment_count = self.jobs.count() };
    }

    /// The original throws "not implemented"; here it is a documented no-op.
    pub fn update(self: *const Service) []const u8 {
        _ = self;
        return "OK";
    }

    // -- job ops ---------------------------------------------------------------

    fn fault(self: *const Service, code: FaultCode, text: []const u8) ServiceFault {
        return .{ .code = code, .message = self.allocator.dupe(u8, text) catch ""[0..0] };
    }

    fn faultf(self: *const Service, code: FaultCode, comptime fmt: []const u8, args: anytype) ServiceFault {
        const msg = std.fmt.allocPrint(self.allocator, fmt, args) catch return self.fault(code, @tagName(code));
        return .{ .code = code, .message = msg };
    }

    fn mapEvalOutcome(self: *const Service, outcome: abi.EvalOutcome) Outcome([]abi.OwnedValue) {
        switch (outcome) {
            .ok => |vals| return .{ .ok = vals },
            .err => |*f| {
                defer self.allocator.free(f.message);
                const code: FaultCode = switch (f.status) {
                    .eval => .eval_failed,
                    .unsupported_lang => .unsupported_language,
                    else => .engine_error,
                };
                return .{ .err = self.faultf(code, "{s}", .{f.message}) };
            },
        }
    }

    pub fn openJob(
        self: *Service,
        id: []const u8,
        script: [:0]const u8,
        args: []const [:0]const u8,
        timeout_s: f64,
    ) Outcome([]abi.OwnedValue) {
        var outcome = self.jobs.open(id, script, args, timeout_s) catch |err| {
            return .{ .err = switch (err) {
                error.InvalidJobId => self.faultf(.invalid_job_id, "invalid job id '{s}'", .{id}),
                error.BadTimeout => self.faultf(.invalid_argument, "invalid timeout {d}", .{timeout_s}),
                error.JobNotFound => unreachable,
                error.OutOfMemory => self.fault(.engine_error, "out of memory"),
            } };
        };
        // jobs.open returns abi.EvalOutcome; detach values before the
        // deferred deinit runs (fault messages are already copies).
        defer outcome.deinit(self.allocator);
        if (outcome == .ok) {
            const detached = outcome.ok;
            outcome = .{ .ok = &.{} };
            return .{ .ok = detached };
        }
        const code: FaultCode = switch (outcome.err.status) {
            .eval => .eval_failed,
            .unsupported_lang => .unsupported_language,
            else => .engine_error,
        };
        return .{ .err = self.faultf(code, "{s}", .{outcome.err.message}) };
    }

    pub fn execute(
        self: *Service,
        id: []const u8,
        script: [:0]const u8,
        args: []const [:0]const u8,
    ) Outcome([]abi.OwnedValue) {
        var outcome = self.jobs.execute(id, script, args) catch |err| {
            return .{ .err = switch (err) {
                error.InvalidJobId => self.faultf(.invalid_job_id, "invalid job id '{s}'", .{id}),
                error.BadTimeout => self.faultf(.invalid_argument, "invalid timeout", .{}),
                error.JobNotFound => self.faultf(.job_not_found, "job '{s}' not found", .{id}),
                error.OutOfMemory => self.fault(.engine_error, "out of memory"),
            } };
        };
        defer outcome.deinit(self.allocator);
        if (outcome == .ok) {
            const detached = outcome.ok;
            outcome = .{ .ok = &.{} };
            return .{ .ok = detached };
        }
        const code: FaultCode = switch (outcome.err.status) {
            .eval => .eval_failed,
            .unsupported_lang => .unsupported_language,
            else => .engine_error,
        };
        return .{ .err = self.faultf(code, "{s}", .{outcome.err.message}) };
    }

    pub fn evalInline(
        self: *Service,
        language: eval_mod.Language,
        source: [:0]const u8,
        args: []const [:0]const u8,
    ) Outcome([]abi.OwnedValue) {
        const outcome = eval_mod.evaluate(self.bridge, language, source, args, self.allocator) catch {
            return .{ .err = self.fault(.engine_error, "out of memory") };
        };
        return self.mapEvalOutcome(outcome);
    }

    fn mapPlaceOutcome(self: *const Service, outcome: abi.PlaceOutcome) Outcome(void) {
        var o = outcome;
        defer o.deinit(self.allocator);
        if (o == .ok) return .{ .ok = {} };
        const code: FaultCode = if (o.err.status == .not_found) .job_not_found else .engine_error;
        return .{ .err = self.faultf(code, "{s}", .{o.err.message}) };
    }

    /// Studio remote play: load a serialized place into a job environment.
    pub fn loadPlace(self: *Service, id: []const u8, xml: [:0]const u8) Outcome(void) {
        const outcome = self.jobs.loadPlace(id, xml) catch |err| {
            return .{ .err = switch (err) {
                error.InvalidJobId => self.faultf(.invalid_job_id, "invalid job id '{s}'", .{id}),
                error.JobNotFound => self.faultf(.job_not_found, "job '{s}' not found", .{id}),
                error.BadTimeout => self.fault(.invalid_argument, "invalid timeout"),
                error.OutOfMemory => self.fault(.engine_error, "out of memory"),
            } };
        };
        return self.mapPlaceOutcome(outcome);
    }

    /// Studio remote play: step physics + scripts; returns simulated time.
    pub fn stepJob(self: *Service, id: []const u8, dt: f64, parts: []const abi.PartTransform) Outcome(f64) {
        var outcome = self.jobs.step(id, dt, parts) catch |err| {
            return .{ .err = switch (err) {
                error.InvalidJobId => self.faultf(.invalid_job_id, "invalid job id '{s}'", .{id}),
                error.JobNotFound => self.faultf(.job_not_found, "job '{s}' not found", .{id}),
                error.BadTimeout => self.fault(.invalid_argument, "invalid timeout"),
                error.OutOfMemory => self.fault(.engine_error, "out of memory"),
            } };
        };
        defer outcome.deinit(self.allocator);
        if (outcome == .ok) return .{ .ok = outcome.ok };
        const code: FaultCode = if (outcome.err.status == .not_found) .job_not_found else .engine_error;
        return .{ .err = self.faultf(code, "{s}", .{outcome.err.message}) };
    }

    /// Studio remote play: JSON snapshot text of the job env's parts.
    pub fn snapshotJob(self: *Service, id: []const u8) Outcome([]u8) {
        var outcome = self.jobs.snapshot(id) catch |err| {
            return .{ .err = switch (err) {
                error.InvalidJobId => self.faultf(.invalid_job_id, "invalid job id '{s}'", .{id}),
                error.JobNotFound => self.faultf(.job_not_found, "job '{s}' not found", .{id}),
                error.BadTimeout => self.fault(.invalid_argument, "invalid timeout"),
                error.OutOfMemory => self.fault(.engine_error, "out of memory"),
            } };
        };
        defer outcome.deinit(self.allocator);
        if (outcome == .ok) {
            const text = self.allocator.dupe(u8, outcome.ok) catch
                return .{ .err = self.fault(.engine_error, "out of memory") };
            return .{ .ok = text };
        }
        const code: FaultCode = if (outcome.err.status == .not_found) .job_not_found else .engine_error;
        return .{ .err = self.faultf(code, "{s}", .{outcome.err.message}) };
    }

    /// Refresh the expiry; returns seconds remaining afterwards.
    pub fn touchJob(self: *Service, id: []const u8, timeout_s: f64) Outcome(f64) {
        const remaining = self.jobs.touch(id, timeout_s) catch |err| {
            return .{ .err = switch (err) {
                error.InvalidJobId => self.faultf(.invalid_job_id, "invalid job id '{s}'", .{id}),
                error.BadTimeout => self.faultf(.invalid_argument, "invalid timeout {d}", .{timeout_s}),
                error.JobNotFound => self.faultf(.job_not_found, "job '{s}' not found", .{id}),
                error.OutOfMemory => self.fault(.engine_error, "out of memory"),
            } };
        };
        return .{ .ok = remaining };
    }

    pub fn closeJob(self: *Service, id: []const u8) Outcome(void) {
        self.jobs.close(id) catch |err| {
            return .{ .err = switch (err) {
                error.InvalidJobId => self.faultf(.invalid_job_id, "invalid job id '{s}'", .{id}),
                error.BadTimeout => self.faultf(.invalid_argument, "invalid timeout", .{}),
                error.JobNotFound => unreachable, // close is a no-op for missing jobs
                error.OutOfMemory => self.fault(.engine_error, "out of memory"),
            } };
        };
        return .{ .ok = {} };
    }

    pub fn getTimeout(self: *Service, id: []const u8) Outcome(f64) {
        const t = self.jobs.getTimeout(id) catch |err| {
            return .{ .err = switch (err) {
                error.InvalidJobId => self.faultf(.invalid_job_id, "invalid job id '{s}'", .{id}),
                error.BadTimeout => self.faultf(.invalid_argument, "invalid timeout", .{}),
                error.JobNotFound => self.faultf(.job_not_found, "job '{s}' not found", .{id}),
                error.OutOfMemory => self.fault(.engine_error, "out of memory"),
            } };
        };
        return .{ .ok = t };
    }

    /// `BatchJob(id, script, timeout)` = `OpenJob` then `CloseJob`.
    /// The intermediate job is always closed, even on evaluation failure.
    pub fn batchJob(
        self: *Service,
        id: []const u8,
        script: [:0]const u8,
        args: []const [:0]const u8,
        timeout_s: f64,
    ) Outcome([]abi.OwnedValue) {
        var outcome = self.openJob(id, script, args, timeout_s);
        defer {
            // Always close: OpenJob leaves the job behind even when
            // evaluation failed, so BatchJob must clean it up itself.
            var closed = self.closeJob(id);
            closed.deinit(self.allocator);
            outcome.deinit(self.allocator);
        }
        // Detach before the deferred deinit runs (fault path copies).
        if (outcome == .ok) {
            const detached = outcome.ok;
            outcome = .{ .ok = &.{} };
            return .{ .ok = detached };
        }
        return .{ .err = self.faultf(outcome.err.code, "{s}", .{outcome.err.message}) };
    }

    pub fn closeOrphaned(self: *Service, active: []const []const u8) Outcome(usize) {
        const n = self.jobs.closeOrphaned(active) catch {
            return .{ .err = self.fault(.engine_error, "out of memory") };
        };
        return .{ .ok = n };
    }

    pub fn closeAll(self: *Service) Outcome(usize) {
        const n = self.jobs.closeAll() catch {
            return .{ .err = self.fault(.engine_error, "out of memory") };
        };
        return .{ .ok = n };
    }

    pub fn closeTimedout(self: *Service) Outcome(usize) {
        const n = self.jobs.closeTimedout() catch {
            return .{ .err = self.fault(.engine_error, "out of memory") };
        };
        return .{ .ok = n };
    }

    pub fn getAllJobs(self: *Service) Outcome(JobList) {
        const ids = self.jobs.allIds(self.allocator) catch {
            return .{ .err = self.fault(.engine_error, "out of memory") };
        };
        return .{ .ok = .{ .jobs = ids } };
    }

    pub fn takeLogs(self: *Service, max: usize) Outcome([]abi.OwnedLog) {
        const logs = self.bridge.takeLogs(max, self.allocator) catch {
            return .{ .err = self.fault(.engine_error, "failed to drain log buffer") };
        };
        return .{ .ok = logs };
    }
};

const testing = std.testing;

fn testService() !Service {
    const box = try testing.allocator.create(abi.Bridge);
    box.* = try abi.Bridge.initMock();
    return Service.init(testing.allocator, testing.io, box, "1.0.0-test");
}

test "hello / version / status / update" {
    var svc = try testService();
    defer svc.deinit();
    try testing.expectEqualStrings("Hello World", svc.helloWorld());
    try testing.expectEqualStrings("1.0.0-test", svc.getVersion());
    try testing.expectEqualStrings("OK", svc.update());
    try testing.expectEqual(@as(usize, 0), svc.getStatus().environment_count);
}

test "open / execute / touch / timeout / close" {
    var svc = try testService();
    defer svc.deinit();

    var opened = svc.openJob("job1", "return 1 + 2", &.{}, 60);
    defer opened.deinit(testing.allocator);
    try testing.expect(opened == .ok);
    try testing.expectEqualStrings("3", opened.ok[0].text.?);
    try testing.expectEqual(@as(usize, 1), svc.getStatus().environment_count);

    var t = svc.getTimeout("job1");
    defer t.deinit(testing.allocator);
    try testing.expect(t == .ok and t.ok > 50 and t.ok <= 60);

    var touched = svc.touchJob("job1", 120);
    defer touched.deinit(testing.allocator);
    try testing.expect(touched == .ok and touched.ok > 110);

    var ran = svc.execute("job1", "return \"hi\"", &.{});
    defer ran.deinit(testing.allocator);
    try testing.expectEqualStrings("hi", ran.ok[0].text.?);

    var closed = svc.closeJob("job1");
    defer closed.deinit(testing.allocator);
    try testing.expect(closed == .ok);

    var missing = svc.execute("job1", "return 1", &.{});
    defer missing.deinit(testing.allocator);
    try testing.expect(missing == .err);
    try testing.expectEqual(FaultCode.job_not_found, missing.err.code);
}

test "eval failure carries message; bad id rejected" {
    var svc = try testService();
    defer svc.deinit();

    var bad = svc.openJob("job1", "frobnicate", &.{}, 60);
    defer bad.deinit(testing.allocator);
    try testing.expect(bad == .err);
    try testing.expectEqual(FaultCode.eval_failed, bad.err.code);
    try testing.expect(bad.err.message.len > 0);
    // M1: failed evaluation still leaves the job behind.
    try testing.expectEqual(@as(usize, 1), svc.getStatus().environment_count);

    var bad_id = svc.openJob("no spaces", "return 1", &.{}, 60);
    defer bad_id.deinit(testing.allocator);
    try testing.expectEqual(FaultCode.invalid_job_id, bad_id.err.code);
    try testing.expectEqual(@as(usize, 1), svc.getStatus().environment_count);

    // C1: astronomic timeouts are rejected as invalid arguments (400), and
    // the service survives them (rejected before any job is created).
    var bad_timeout = svc.openJob("job2", "return 1", &.{}, 1e300);
    defer bad_timeout.deinit(testing.allocator);
    try testing.expectEqual(FaultCode.invalid_argument, bad_timeout.err.code);
    try testing.expectEqual(@as(usize, 1), svc.getStatus().environment_count);

    var scheme = svc.evalInline(.scheme, "(+ 1 2)", &.{});
    defer scheme.deinit(testing.allocator);
    try testing.expectEqual(FaultCode.unsupported_language, scheme.err.code);
}

test "args flow into evaluation (vararg echo)" {
    var svc = try testService();
    defer svc.deinit();

    const args: []const [:0]const u8 = &.{ "41", "\"hi\"" };
    var r = svc.evalInline(.lua, "return ...", args);
    defer r.deinit(testing.allocator);
    try testing.expect(r == .ok);
    try testing.expectEqual(@as(usize, 2), r.ok.len);
    try testing.expectEqualStrings("41", r.ok[0].text.?);
    try testing.expectEqualStrings("hi", r.ok[1].text.?);

    var opened = svc.openJob("argjob", "return ...", args, 60);
    defer opened.deinit(testing.allocator);
    try testing.expectEqual(@as(usize, 2), opened.ok.len);
}

test "batch opens, evaluates and closes" {
    var svc = try testService();
    defer svc.deinit();

    var b = svc.batchJob("batch1", "return 6 * 7", &.{}, 60);
    defer b.deinit(testing.allocator);
    try testing.expectEqualStrings("42", b.ok[0].text.?);
    try testing.expectEqual(@as(usize, 0), svc.getStatus().environment_count);

    var bf = svc.batchJob("batch2", "junk !!!", &.{}, 60);
    defer bf.deinit(testing.allocator);
    try testing.expect(bf == .err);
    try testing.expectEqual(@as(usize, 0), svc.getStatus().environment_count);
}

test "orphans / timedout / all / list" {
    var svc = try testService();
    defer svc.deinit();

    var a = svc.openJob("a", "return 1", &.{}, 60);
    a.deinit(testing.allocator);
    var b = svc.openJob("b", "return 1", &.{}, 60);
    b.deinit(testing.allocator);

    var list = svc.getAllJobs();
    defer list.deinit(testing.allocator);
    try testing.expectEqual(@as(usize, 2), list.ok.jobs.len);

    var orphans = svc.closeOrphaned(&.{"a"});
    defer orphans.deinit(testing.allocator);
    try testing.expectEqual(@as(usize, 1), orphans.ok);

    var timed = svc.closeTimedout();
    defer timed.deinit(testing.allocator);
    try testing.expectEqual(@as(usize, 0), timed.ok);

    var all = svc.closeAll();
    defer all.deinit(testing.allocator);
    try testing.expectEqual(@as(usize, 1), all.ok);
}

test "log draining" {
    var svc = try testService();
    defer svc.deinit();

    // Drain anything left by other tests (global engine log buffer).
    var pre = svc.takeLogs(1 << 20);
    defer pre.deinit(testing.allocator);

    var p = svc.openJob("logjob", "print(\"line1\")", &.{}, 60);
    p.deinit(testing.allocator);

    var logs = svc.takeLogs(10);
    defer logs.deinit(testing.allocator);
    try testing.expect(logs == .ok);
    try testing.expectEqual(@as(usize, 1), logs.ok.len);
    try testing.expectEqualStrings("line1", logs.ok[0].text);
}
