//! HTTP transport: SOAP 1.1 endpoint plus a JSON facade.
//!
//! Routes (`urn:Roblox` namespace for SOAP):
//!   POST / | POST /WebService        SOAP envelope with one of the 15 ops
//!   GET  /                           server info (plain text)
//!   GET  /api/status                 {"version","environmentCount","engine"}
//!   GET  /api/jobs                   {"jobs":[...]}
//!   GET  /api/logs?max=N             {"messages":[{"level","time","text"}]}
//!   POST /api/jobs/{id}              open job {"script","timeout"?,"args"?}
//!   POST /api/jobs/{id}/execute      run script {"script","args"?}
//!   POST /api/jobs/{id}/touch        refresh expiry {"timeout"?} -> {"timeout":remaining}
//!   DELETE /api/jobs/{id}            close job (missing = success)
//!   POST /api/execute                batch {"id","script","timeout"?,"args"?}
//!   POST /api/eval                   language-selectable {"language"?,"script","args"?}
//!
//! "args" is an optional array of strings threaded into the engine ABI
//! (Lua `...` / `print(...)` echo them in the mock engine). SOAP siblings
//! `<arg>...</arg>` do the same for OpenJob/Execute/BatchJob.
//!
//! Keep-alive is honoured. Fault/status mapping: 400 invalid argument or
//! failed evaluation, 404 unknown job/path, 405 wrong method, 413 body too
//! large, 500 engine error, 501 scheme evaluator (hook, not implemented).

const std = @import("std");
const builtin = @import("builtin");
const abi = @import("../abi.zig");
const value = @import("value.zig");
const service_mod = @import("service.zig");
const eval_mod = @import("eval.zig");

const Service = service_mod.Service;
const FaultCode = service_mod.FaultCode;

pub const MAX_BODY: usize = 8 << 20;
pub const MAX_TARGET: usize = 4096;
/// Default cap on concurrent connections (slowloris/thread-exhaustion guard).
pub const default_max_connections: u32 = 128;

pub const Server = struct {
    svc: *Service,
    io: std.Io,
    gpa: std.mem.Allocator,
    shutdown: *const std.atomic.Value(bool),
    active: std.atomic.Value(u32) = .init(0),
    max_connections: u32 = default_max_connections,

    pub fn run(self: *Server, addr: std.Io.net.IpAddress) !void {
        var listener = try addr.listen(self.io, .{ .reuse_address = true });
        defer listener.deinit(self.io);

        const use_poll = comptime builtin.os.tag != .windows;
        while (!self.shutdown.load(.acquire)) {
            if (use_poll) {
                var fds = [_]std.posix.pollfd{.{
                    .fd = listener.socket.handle,
                    .events = std.posix.POLL.IN,
                    .revents = 0,
                }};
                const n = std.posix.poll(&fds, 250) catch continue;
                if (n == 0) continue;
            }
            const stream = listener.accept(self.io) catch continue;
            if (!tryAcquireSlot(&self.active, self.max_connections)) {
                stream.close(self.io);
                continue;
            }
            const arg = self.gpa.create(Conn) catch {
                _ = self.active.fetchSub(1, .monotonic);
                stream.close(self.io);
                continue;
            };
            arg.* = .{ .server = self, .stream = stream };
            const t = std.Thread.spawn(.{ .allocator = self.gpa }, handleConn, .{arg}) catch {
                self.gpa.destroy(arg);
                _ = self.active.fetchSub(1, .monotonic);
                stream.close(self.io);
                continue;
            };
            t.detach();
        }

        // Graceful drain: wait for in-flight requests to finish. Idle
        // workers always terminate (socket timeouts bound every read), so
        // this loop cannot spin forever; a second signal force-exits.
        while (self.active.load(.acquire) > 0) {
            std.Io.sleep(self.io, .fromMilliseconds(10), .awake) catch continue;
        }
    }
};

/// Slot accounting for the connection cap. Unit-tested below.
fn tryAcquireSlot(active: *std.atomic.Value(u32), max: u32) bool {
    const n = active.fetchAdd(1, .monotonic);
    if (n >= max) {
        _ = active.fetchSub(1, .monotonic);
        return false;
    }
    return true;
}

/// Bound every blocking read/write on a connection so a slowloris trickle
/// cannot park a worker thread forever. Best-effort: failures are ignored.
fn setSocketTimeouts(stream: *const std.Io.net.Stream) void {
    const supported = switch (builtin.os.tag) {
        .linux, .macos, .freebsd, .netbsd, .openbsd, .dragonfly => true,
        else => false,
    };
    if (!supported) return;
    const fd = stream.socket.handle;
    const tv = std.posix.timeval{ .sec = 30, .usec = 0 };
    const opt = std.mem.asBytes(&tv);
    std.posix.setsockopt(fd, std.posix.SOL.SOCKET, std.posix.SO.RCVTIMEO, opt) catch {};
    std.posix.setsockopt(fd, std.posix.SOL.SOCKET, std.posix.SO.SNDTIMEO, opt) catch {};
}

const Conn = struct {
    server: *Server,
    stream: std.Io.net.Stream,
};

fn handleConn(arg: *Conn) void {
    const srv = arg.server;
    const gpa = srv.gpa;
    defer gpa.destroy(arg);
    // Slot was acquired by the accept loop; release it on exit.
    defer _ = srv.active.fetchSub(1, .monotonic);

    var stream = arg.stream;
    defer stream.close(srv.io);
    setSocketTimeouts(&stream);

    var read_buf: [8192]u8 = undefined;
    var write_buf: [8192]u8 = undefined;
    var transfer_buf: [8192]u8 = undefined;
    var sreader = stream.reader(srv.io, &read_buf);
    var swriter = stream.writer(srv.io, &write_buf);
    var http = std.http.Server.init(&sreader.interface, &swriter.interface);

    while (!srv.shutdown.load(.acquire)) {
        const keep = serveOne(srv, &http, &transfer_buf) catch break;
        if (!keep) break;
    }
}

/// Serve a single request. Returns false when the connection must close.
fn serveOne(srv: *Server, http: *std.http.Server, transfer_buf: []u8) !bool {
    var req = http.receiveHead() catch return false;
    const method = req.head.method;
    const keep_alive = req.head.keep_alive;

    var arena = std.heap.ArenaAllocator.init(srv.gpa);
    defer arena.deinit();
    const aa = arena.allocator();

    const target = aa.dupe(u8, req.head.target) catch {
        try respondSimple(&req, .internal_server_error, "text/plain", "out of memory");
        return false;
    };
    if (target.len > MAX_TARGET) {
        try respondSimple(&req, .uri_too_long, "text/plain", "target too long");
        return false;
    }

    if (req.head.expect) |e| {
        if (!std.mem.eql(u8, e, "100-continue")) {
            try respondSimple(&req, .expectation_failed, "text/plain", "expectation failed");
            return false;
        }
        req.writeExpectContinue() catch return false;
    }

    const reader = req.readerExpectNone(transfer_buf);
    const body = readBody(reader, req.head.content_length, aa) catch |err| {
        const status: std.http.Status = if (err == error.BodyTooLarge) .payload_too_large else .bad_request;
        try respondSimple(&req, status, "text/plain", "cannot read request body");
        return false;
    };

    const out = route(srv, aa, method, target, body) catch {
        try respondSimple(&req, .internal_server_error, "text/plain", "out of memory");
        return false;
    };
    req.respond(out.body, .{
        .status = out.status,
        .extra_headers = &.{.{ .name = "Content-Type", .value = out.content_type }},
    }) catch return false;
    return keep_alive and !srv.shutdown.load(.acquire);
}

fn respondSimple(req: *std.http.Server.Request, status: std.http.Status, ct: []const u8, text: []const u8) !void {
    req.respond(text, .{
        .status = status,
        .extra_headers = &.{.{ .name = "Content-Type", .value = ct }},
    }) catch return;
}

fn readBody(reader: *std.Io.Reader, content_length: ?u64, arena: std.mem.Allocator) ![]u8 {
    if (content_length) |len| {
        if (len > MAX_BODY) return error.BodyTooLarge;
        const n: usize = @intCast(len);
        const dest = try arena.alloc(u8, n);
        reader.readSliceAll(dest) catch return error.Truncated;
        return dest;
    }
    var out: std.ArrayListUnmanaged(u8) = .empty;
    while (out.items.len < MAX_BODY) {
        const chunk = reader.take(4096) catch |err| switch (err) {
            error.EndOfStream => break,
            else => return err,
        };
        if (chunk.len == 0) break;
        try out.appendSlice(arena, chunk);
    } else {
        return error.BodyTooLarge;
    }
    return out.items;
}

// ---------------------------------------------------------------------------
// routing
// ---------------------------------------------------------------------------

const Out = struct {
    status: std.http.Status,
    content_type: []const u8,
    body: []u8,
};

fn route(srv: *Server, aa: std.mem.Allocator, method: std.http.Method, target: []const u8, body: []u8) !Out {
    const path, const query = splitTarget(target);

    if (std.mem.eql(u8, path, "/") or std.mem.eql(u8, path, "/WebService")) {
        if (method == .POST) return soapRoute(srv, aa, body);
        if (method == .GET or method == .HEAD) return infoRoute(srv, aa);
        return try methodNotAllowed(aa, "use POST for SOAP");
    }

    // Drop-in compatibility with the C++ WebService routes.
    if (try legacyRoute(srv, aa, method, path, query, body)) |out| return out;

    if (std.mem.eql(u8, path, "/api/status")) {
        if (method != .GET) return try methodNotAllowed(aa, "use GET");
        return jsonStatus(srv, aa);
    }
    if (std.mem.eql(u8, path, "/api/jobs")) {
        if (method != .GET) return try methodNotAllowed(aa, "use GET");
        return try jsonJobs(srv, aa);
    }
    if (std.mem.eql(u8, path, "/api/logs")) {
        if (method != .GET) return try methodNotAllowed(aa, "use GET");
        return jsonLogs(srv, aa, queryMax(query, 100));
    }
    if (std.mem.eql(u8, path, "/api/execute")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        return jsonBatch(srv, aa, body);
    }
    if (std.mem.eql(u8, path, "/api/eval")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        return jsonEval(srv, aa, body);
    }
    if (std.mem.startsWith(u8, path, "/api/jobs/")) {
        return jobsRoute(srv, aa, method, path["/api/jobs/".len..], body);
    }
    return notFound(aa);
}

fn splitTarget(target: []const u8) struct { []const u8, []const u8 } {
    if (std.mem.indexOfScalar(u8, target, '?')) |i| {
        return .{ target[0..i], target[i + 1 ..] };
    }
    return .{ target, "" };
}

fn queryMax(query: []const u8, default: usize) usize {
    var pairs = std.mem.splitSequence(u8, query, "&");
    while (pairs.next()) |pair| {
        if (std.mem.startsWith(u8, pair, "max=")) {
            const n = std.fmt.parseInt(usize, pair["max=".len..], 10) catch return default;
            return @min(n, 100_000);
        }
    }
    return default;
}

/// NUL-terminated copy (the engine ABI needs `[:0]` inputs).
fn dupeZ(aa: std.mem.Allocator, s: []const u8) std.mem.Allocator.Error![:0]u8 {
    const buf = try aa.alloc(u8, s.len + 1);
    @memcpy(buf[0..s.len], s);
    buf[s.len] = 0;
    return buf[0..s.len :0];
}

fn percentDecode(aa: std.mem.Allocator, s: []const u8) !?[]u8 {    var out: std.ArrayListUnmanaged(u8) = .empty;
    var i: usize = 0;
    while (i < s.len) : (i += 1) {
        if (s[i] != '%') {
            try out.append(aa, s[i]);
            continue;
        }
        if (i + 2 >= s.len) return null;
        const hi = std.fmt.charToDigit(s[i + 1], 16) catch return null;
        const lo = std.fmt.charToDigit(s[i + 2], 16) catch return null;
        try out.append(aa, hi * 16 + lo);
        i += 2;
    }
    return out.items;
}

fn jsonError(aa: std.mem.Allocator, status: std.http.Status, code: []const u8, message: []const u8) !Out {
    var aw = std.Io.Writer.Allocating.init(aa);
    const w = &aw.writer;
    try w.writeAll("{\"error\":{\"code\":");
    try value.writeJsonString(w, code);
    try w.writeAll(",\"message\":");
    try value.writeJsonString(w, message);
    try w.writeAll("}}");
    return .{ .status = status, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
}

fn faultStatus(code: FaultCode) std.http.Status {
    return switch (code) {
        .invalid_job_id, .invalid_argument, .eval_failed => .bad_request,
        .job_not_found => .not_found,
        .unsupported_language => .not_implemented,
        .engine_error => .internal_server_error,
    };
}

fn jsonFault(aa: std.mem.Allocator, f: *const service_mod.ServiceFault) !Out {
    return jsonError(aa, faultStatus(f.code), f.code.name(), f.message);
}

// ---------------------------------------------------------------------------
// legacy OpenRBX JSON routes
//
// These are the routes exposed by the C++ WebService.cpp that this service
// replaces. They stay as aliases so existing clients keep working; the
// /api/* facade and SOAP above remain the primary interfaces.
// ---------------------------------------------------------------------------

fn legacyError(aa: std.mem.Allocator, status: std.http.Status, message: []const u8) !Out {
    var aw = std.Io.Writer.Allocating.init(aa);
    try aw.writer.writeAll("{\"error\":");
    try value.writeJsonString(&aw.writer, message);
    try aw.writer.writeByte('}');
    return .{ .status = status, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
}

fn legacyFault(aa: std.mem.Allocator, f: *const service_mod.ServiceFault) !Out {
    return try legacyError(aa, faultStatus(f.code), f.message);
}

fn legacyOk(aa: std.mem.Allocator, body: []const u8) !Out {
    return .{ .status = .ok, .content_type = "application/json", .body = try aa.dupe(u8, body) };
}

fn legacyValues(srv: *Server, aa: std.mem.Allocator, outcome: service_mod.Outcome([]abi.OwnedValue)) !Out {
    var o = outcome;
    defer o.deinit(srv.svc.allocator);
    if (o == .err) return try legacyFault(aa, &o.err);
    var aw = std.Io.Writer.Allocating.init(aa);
    try aw.writer.writeAll("{\"result\":[");
    for (o.ok, 0..) |*v, i| {
        if (i > 0) try aw.writer.writeByte(',');
        try value.writeNativeJsonValue(&aw.writer, v);
    }
    try aw.writer.writeAll("]}");
    return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
}

/// The old `arguments` field accepts any JSON value; stringify each item so
/// the ABI receives Lua-compatible text (numbers, booleans, quoted strings).
fn legacyArgs(aa: std.mem.Allocator, obj: std.json.ObjectMap, name: []const u8) !?[][]const u8 {
    const v = obj.get(name) orelse return null;
    const arr = switch (v) {
        .array => |a| a,
        else => return error.InvalidArgs,
    };
    var out = std.ArrayListUnmanaged([]const u8).empty;
    errdefer out.deinit(aa);
    for (arr.items) |item| {
        const text = try std.json.Stringify.valueAlloc(aa, item, .{});
        if (value.hasNul(text)) return error.InvalidArgs;
        try out.append(aa, text);
    }
    return try out.toOwnedSlice(aa);
}

fn legacyBodyObject(aa: std.mem.Allocator, body: []const u8) !std.json.ObjectMap {
    var parsed = parseJsonBody(aa, body) orelse return error.InvalidBody;
    // The ObjectMap is owned by `parsed`'s arena, which is never deinit'ed
    // (the request arena frees it at the end of the connection).
    return jsonObject(&parsed) orelse return error.InvalidBody;
}

fn legacyRoute(srv: *Server, aa: std.mem.Allocator, method: std.http.Method, path: []const u8, query: []const u8, body: []const u8) !?Out {
    if (std.mem.eql(u8, path, "/version")) {
        if (method != .GET) return try methodNotAllowed(aa, "use GET");
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.writeAll("{\"version\":");
        try value.writeJsonString(&aw.writer, srv.svc.getVersion());
        try aw.writer.writeByte('}');
        return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
    }
    if (std.mem.eql(u8, path, "/status")) {
        if (method != .GET) return try methodNotAllowed(aa, "use GET");
        const st = srv.svc.getStatus();
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.writeAll("{\"version\":");
        try value.writeJsonString(&aw.writer, st.version);
        try aw.writer.print(",\"environmentCount\":{d}}}", .{st.environment_count});
        return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
    }
    if (std.mem.eql(u8, path, "/messages")) {
        if (method != .GET) return try methodNotAllowed(aa, "use GET");
        var logs = srv.svc.takeLogs(queryMax(query, 1000));
        defer logs.deinit(srv.svc.allocator);
        if (logs == .err) return try legacyFault(aa, &logs.err);
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.writeAll("{\"messages\":[");
        for (logs.ok, 0..) |*m, i| {
            if (i > 0) try aw.writer.writeByte(',');
            try aw.writer.print("{{\"type\":{d},\"time\":{d},\"text\":", .{ @intFromEnum(m.level), m.time });
            try value.writeJsonString(&aw.writer, m.text);
            try aw.writer.writeByte('}');
        }
        try aw.writer.writeAll("]}");
        return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
    }
    if (std.mem.eql(u8, path, "/jobs")) {
        switch (method) {
            .GET => return try jsonJobs(srv, aa), // same {"jobs":[...]} shape
            .DELETE => {
                var closed = srv.svc.closeAll();
                defer closed.deinit(srv.svc.allocator);
                if (closed == .err) return try legacyFault(aa, &closed.err);
                return try legacyOk(aa, "{}");
            },
            else => return try methodNotAllowed(aa, "use GET or DELETE"),
        }
    }
    if (std.mem.eql(u8, path, "/jobs/close-timedout")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        var closed = srv.svc.closeTimedout();
        defer closed.deinit(srv.svc.allocator);
        if (closed == .err) return try legacyFault(aa, &closed.err);
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.print("{{\"closed\":{d}}}", .{closed.ok});
        return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
    }
    if (std.mem.eql(u8, path, "/jobs/close-orphaned")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        const obj = legacyBodyObject(aa, body) catch
            return try legacyError(aa, .bad_request, "expected JSON object body");
        const actives = fieldStrList(aa, obj, "activeJobs") catch
            return try legacyError(aa, .bad_request, "invalid 'activeJobs' (want array of strings)");
        var closed = srv.svc.closeOrphaned(actives orelse &.{});
        defer closed.deinit(srv.svc.allocator);
        if (closed == .err) return try legacyFault(aa, &closed.err);
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.print("{{\"closed\":{d}}}", .{closed.ok});
        return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
    }
    if (!std.mem.startsWith(u8, path, "/jobs/")) return null;

    const rest = path["/jobs/".len..];
    const slash = std.mem.indexOfScalar(u8, rest, '/');
    const raw_id = if (slash) |i| rest[0..i] else rest;
    const action = if (slash) |i| rest[i + 1 ..] else "";
    const id = (try percentDecode(aa, raw_id)) orelse
        return try legacyError(aa, .bad_request, "bad percent-encoding in job id");
    if (value.hasNul(id)) return try legacyError(aa, .bad_request, "job id must not contain NUL");

    if (action.len == 0) {
        switch (method) {
            .PUT => {
                const obj = legacyBodyObject(aa, body) catch
                    return try legacyError(aa, .bad_request, "expected JSON object body");
                const script = fieldStr(obj, "script") orelse
                    return try legacyError(aa, .bad_request, "missing 'script'");
                if (value.hasNul(script)) return try legacyError(aa, .bad_request, "script must not contain NUL");
                const timeout = fieldNum(obj, "timeout") orelse 60;
                const args = legacyArgs(aa, obj, "arguments") catch
                    return try legacyError(aa, .bad_request, "invalid 'arguments'");
                const scriptz = try dupeZ(aa, script);
                const argsz = if (args) |a| try dupeArgsZ(aa, a) else &.{};
                return try legacyValues(srv, aa, srv.svc.openJob(id, scriptz, argsz, timeout));
            },
            .DELETE => {
                var closed = srv.svc.closeJob(id);
                defer closed.deinit(srv.svc.allocator);
                if (closed == .err) return try legacyFault(aa, &closed.err);
                return try legacyOk(aa, "{}");
            },
            else => return try methodNotAllowed(aa, "use PUT to open, DELETE to close"),
        }
    }
    if (std.mem.eql(u8, action, "execute") or std.mem.eql(u8, action, "batch")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        const obj = legacyBodyObject(aa, body) catch
            return try legacyError(aa, .bad_request, "expected JSON object body");
        const script = fieldStr(obj, "script") orelse
            return try legacyError(aa, .bad_request, "missing 'script'");
        if (value.hasNul(script)) return try legacyError(aa, .bad_request, "script must not contain NUL");
        const timeout = fieldNum(obj, "timeout") orelse 60;
        const args = legacyArgs(aa, obj, "arguments") catch
            return try legacyError(aa, .bad_request, "invalid 'arguments'");
        const scriptz = try dupeZ(aa, script);
        const argsz = if (args) |a| try dupeArgsZ(aa, a) else &.{};
        const outcome = if (std.mem.eql(u8, action, "batch"))
            srv.svc.batchJob(id, scriptz, argsz, timeout)
        else
            srv.svc.execute(id, scriptz, argsz);
        return try legacyValues(srv, aa, outcome);
    }
    if (std.mem.eql(u8, action, "touch")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        const obj = legacyBodyObject(aa, body) catch
            return try legacyError(aa, .bad_request, "expected JSON object body");
        const timeout = fieldNum(obj, "timeout") orelse 60;
        var touched = srv.svc.touchJob(id, timeout);
        defer touched.deinit(srv.svc.allocator);
        if (touched == .err) return try legacyFault(aa, &touched.err);
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.print("{{\"timeout\":{d}}}", .{touched.ok});
        return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
    }
    if (std.mem.eql(u8, action, "timeout")) {
        if (method != .GET) return try methodNotAllowed(aa, "use GET");
        var remaining = srv.svc.getTimeout(id);
        defer remaining.deinit(srv.svc.allocator);
        if (remaining == .err) return try legacyFault(aa, &remaining.err);
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.print("{{\"timeout\":{d}}}", .{remaining.ok});
        return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
    }
    return null;
}

fn notFound(aa: std.mem.Allocator) !Out {
    return jsonError(aa, .not_found, "not_found", "unknown path");
}

fn methodNotAllowed(aa: std.mem.Allocator, message: []const u8) !Out {
    return jsonError(aa, .method_not_allowed, "method_not_allowed", message);
}

fn infoRoute(srv: *Server, aa: std.mem.Allocator) !Out {
    const text = try std.fmt.allocPrint(aa,
        \\polyform-server {s} (ABI {d}, engine {s})
        \\SOAP 1.1: POST /  POST /WebService   (namespace urn:Roblox)
        \\JSON: GET /api/status  GET /api/jobs  GET /api/logs?max=
        \\      POST /api/jobs/{{id}}  POST /api/jobs/{{id}}/execute
        \\      POST /api/jobs/{{id}}/touch  DELETE /api/jobs/{{id}}
        \\      POST /api/execute  POST /api/eval
    , .{ srv.svc.getVersion(), abi.ABI_VERSION, srv.svc.bridge.backend_name });
    return .{ .status = .ok, .content_type = "text/plain", .body = text };
}

fn jsonStatus(srv: *Server, aa: std.mem.Allocator) !Out {
    const st = srv.svc.getStatus();
    var aw = std.Io.Writer.Allocating.init(aa);
    const w = &aw.writer;
    try w.writeAll("{\"version\":");
    try value.writeJsonString(w, st.version);
    try w.print(",\"environmentCount\":{d},\"engine\":", .{st.environment_count});
    try value.writeJsonString(w, srv.svc.bridge.backend_name);
    try w.writeByte('}');
    return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
}

fn jsonJobs(srv: *Server, aa: std.mem.Allocator) !Out {
    var list = srv.svc.getAllJobs();
    defer list.deinit(srv.svc.allocator);
    if (list == .err) return jsonFault(aa, &list.err);
    var aw = std.Io.Writer.Allocating.init(aa);
    const w = &aw.writer;
    try w.writeAll("{\"jobs\":[");
    for (list.ok.jobs, 0..) |id, i| {
        if (i > 0) try w.writeByte(',');
        try value.writeJsonString(w, id);
    }
    try w.writeAll("]}");
    return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
}

fn jsonLogs(srv: *Server, aa: std.mem.Allocator, max: usize) !Out {
    var logs = srv.svc.takeLogs(max);
    defer logs.deinit(srv.svc.allocator);
    if (logs == .err) return jsonFault(aa, &logs.err);
    var aw = std.Io.Writer.Allocating.init(aa);
    const w = &aw.writer;
    try w.writeAll("{\"messages\":[");
    for (logs.ok, 0..) |*m, i| {
        if (i > 0) try w.writeByte(',');
        try w.writeAll("{\"level\":");
        try value.writeJsonString(w, m.level.name());
        try w.print(",\"time\":{d},\"text\":", .{m.time});
        try value.writeJsonString(w, m.text);
        try w.writeByte('}');
    }
    try w.writeAll("]}");
    return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
}

fn writeValuesJson(w: *std.Io.Writer, vals: []abi.OwnedValue) !void {
    try w.writeAll("{\"values\":[");
    for (vals, 0..) |*v, i| {
        if (i > 0) try w.writeByte(',');
        try value.writeJsonValue(w, v);
    }
    try w.writeAll("]}");
}

/// Render an Outcome([]OwnedValue) as JSON, freeing it with the service allocator.
fn valuesJson(srv: *Server, aa: std.mem.Allocator, outcome: service_mod.Outcome([]abi.OwnedValue)) !Out {
    var o = outcome;
    defer o.deinit(srv.svc.allocator);
    if (o == .err) return jsonFault(aa, &o.err);
    var aw = std.Io.Writer.Allocating.init(aa);
    try writeValuesJson(&aw.writer, o.ok);
    return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
}

// --- JSON request parsing -----------------------------------------------------

fn parseJsonBody(aa: std.mem.Allocator, body: []const u8) ?std.json.Parsed(std.json.Value) {
    if (body.len == 0) return null;
    return std.json.parseFromSlice(std.json.Value, aa, body, .{}) catch null;
}

fn fieldStr(obj: std.json.ObjectMap, name: []const u8) ?[]const u8 {
    const v = obj.get(name) orelse return null;
    return switch (v) {
        .string => |s| s,
        else => null,
    };
}

fn fieldNum(obj: std.json.ObjectMap, name: []const u8) ?f64 {
    const v = obj.get(name) orelse return null;
    return switch (v) {
        .integer => |i| @as(f64, @floatFromInt(i)),
        .float => |f| f,
        else => null,
    };
}

/// Optional `{"args": ["...", ...]}` string array. Non-string items and
/// embedded NUL bytes are rejected.
fn fieldStrList(aa: std.mem.Allocator, obj: std.json.ObjectMap, name: []const u8) !?[][]const u8 {
    const v = obj.get(name) orelse return null;
    const arr = switch (v) {
        .array => |a| a,
        else => return error.InvalidArgs,
    };
    var out = std.ArrayListUnmanaged([]const u8).empty;
    errdefer out.deinit(aa);
    for (arr.items) |item| {
        const s = switch (item) {
            .string => |s| s,
            else => return error.InvalidArgs,
        };
        if (value.hasNul(s)) return error.InvalidArgs;
        try out.append(aa, s);
    }
    return try out.toOwnedSlice(aa);
}

/// NUL-terminated copies of caller-borrowed strings (callers must have
/// rejected embedded NULs already — see value.hasNul).
fn dupeArgsZ(aa: std.mem.Allocator, strs: []const []const u8) ![][:0]const u8 {
    var out = try aa.alloc([:0]const u8, strs.len);
    for (strs, 0..) |s, i| out[i] = try dupeZ(aa, s);
    return out;
}

fn jsonObject(parsed: *const std.json.Parsed(std.json.Value)) ?std.json.ObjectMap {
    return switch (parsed.value) {
        .object => |o| o,
        else => null,
    };
}

fn jobsRoute(srv: *Server, aa: std.mem.Allocator, method: std.http.Method, rest: []const u8, body: []u8) !Out {
    const slash = std.mem.indexOfScalar(u8, rest, '/');
    const raw_id = if (slash) |i| rest[0..i] else rest;
    const action = if (slash) |i| rest[i + 1 ..] else "";
    const id = (try percentDecode(aa, raw_id)) orelse
        return jsonError(aa, .bad_request, "invalid_job_id", "bad percent-encoding in job id");
    if (value.hasNul(id)) {
        return jsonError(aa, .bad_request, "invalid_job_id", "job id must not contain NUL");
    }

    if (action.len == 0) {
        switch (method) {
            .POST => {
                var parsed = parseJsonBody(aa, body) orelse
                    return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
                defer parsed.deinit();
                const obj = jsonObject(&parsed) orelse
                    return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
                const script = fieldStr(obj, "script") orelse
                    return jsonError(aa, .bad_request, "invalid_argument", "missing 'script'");
                if (value.hasNul(script)) {
                    return jsonError(aa, .bad_request, "invalid_argument", "script must not contain NUL");
                }
                const timeout = fieldNum(obj, "timeout") orelse 60;
                const args = fieldStrList(aa, obj, "args") catch |err| switch (err) {
                    error.InvalidArgs => return jsonError(aa, .bad_request, "invalid_argument", "invalid 'args' (want array of strings)"),
                    error.OutOfMemory => return error.OutOfMemory,
                };
                const scriptz = try dupeZ(aa, script);
                const argsz = if (args) |a| try dupeArgsZ(aa, a) else &.{};
                return valuesJson(srv, aa, srv.svc.openJob(id, scriptz, argsz, timeout));
            },
            .DELETE => {
                var closed = srv.svc.closeJob(id);
                defer closed.deinit(srv.svc.allocator);
                if (closed == .err) return jsonFault(aa, &closed.err);
                const ok_body = try aa.dupe(u8, "{\"closed\":true}");
                return .{ .status = .ok, .content_type = "application/json", .body = ok_body };
            },
            else => return try methodNotAllowed(aa, "use POST to open, DELETE to close"),
        }
    }
    if (std.mem.eql(u8, action, "execute")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        var parsed = parseJsonBody(aa, body) orelse
            return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
        defer parsed.deinit();
        const obj = jsonObject(&parsed) orelse
            return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
        const script = fieldStr(obj, "script") orelse
            return jsonError(aa, .bad_request, "invalid_argument", "missing 'script'");
        if (value.hasNul(script)) {
            return jsonError(aa, .bad_request, "invalid_argument", "script must not contain NUL");
        }
        const args = fieldStrList(aa, obj, "args") catch |err| switch (err) {
            error.InvalidArgs => return jsonError(aa, .bad_request, "invalid_argument", "invalid 'args' (want array of strings)"),
            error.OutOfMemory => return error.OutOfMemory,
        };
        const scriptz = try dupeZ(aa, script);
        const argsz = if (args) |a| try dupeArgsZ(aa, a) else &.{};
        return valuesJson(srv, aa, srv.svc.execute(id, scriptz, argsz));
    }
    if (std.mem.eql(u8, action, "touch")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        var parsed = parseJsonBody(aa, body) orelse
            return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
        defer parsed.deinit();
        const obj = jsonObject(&parsed) orelse
            return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
        const timeout = fieldNum(obj, "timeout") orelse 60;
        var touched = srv.svc.touchJob(id, timeout);
        defer touched.deinit(srv.svc.allocator);
        if (touched == .err) return jsonFault(aa, &touched.err);
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.print("{{\"timeout\":{d}}}", .{touched.ok});
        return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
    }
    if (std.mem.eql(u8, action, "load")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        var parsed = parseJsonBody(aa, body) orelse
            return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
        defer parsed.deinit();
        const obj = jsonObject(&parsed) orelse
            return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
        const xml = fieldStr(obj, "xml") orelse
            return jsonError(aa, .bad_request, "invalid_argument", "missing 'xml'");
        if (value.hasNul(xml) or xml.len == 0) {
            return jsonError(aa, .bad_request, "invalid_argument", "xml must be non-empty and contain no NUL");
        }
        const xmlz = try dupeZ(aa, xml);
        var loaded = srv.svc.loadPlace(id, xmlz);
        defer loaded.deinit(srv.svc.allocator);
        if (loaded == .err) return jsonFault(aa, &loaded.err);
        const ok_body = try aa.dupe(u8, "{\"loaded\":true}");
        return .{ .status = .ok, .content_type = "application/json", .body = ok_body };
    }
    if (std.mem.eql(u8, action, "step")) {
        if (method != .POST) return try methodNotAllowed(aa, "use POST");
        var parsed = parseJsonBody(aa, body) orelse
            return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
        defer parsed.deinit();
        const obj = jsonObject(&parsed) orelse
            return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
        const dt = fieldNum(obj, "dt") orelse
            return jsonError(aa, .bad_request, "invalid_argument", "missing 'dt'");
        var parts: []abi.PartTransform = &.{};
        if (obj.get("parts")) |parts_val| {
            const arr = switch (parts_val) {
                .array => |a| a,
                else => return jsonError(aa, .bad_request, "invalid_argument", "'parts' must be an array"),
            };
            const list = try aa.alloc(abi.PartTransform, arr.items.len);
            for (arr.items, 0..) |item, i| {
                const entry = switch (item) {
                    .object => |o| o,
                    else => return jsonError(aa, .bad_request, "invalid_argument", "'parts' entries must be objects"),
                };
                const path = fieldStr(entry, "path") orelse
                    return jsonError(aa, .bad_request, "invalid_argument", "'parts' entry missing 'path'");
                if (value.hasNul(path) or path.len == 0) {
                    return jsonError(aa, .bad_request, "invalid_argument", "'path' must be non-empty without NUL");
                }
                const cf_val = entry.get("cf") orelse
                    return jsonError(aa, .bad_request, "invalid_argument", "'parts' entry missing 'cf'");
                const cf_arr = switch (cf_val) {
                    .array => |a| a,
                    else => return jsonError(aa, .bad_request, "invalid_argument", "'cf' must be an array of 12 numbers"),
                };
                if (cf_arr.items.len != 12) {
                    return jsonError(aa, .bad_request, "invalid_argument", "'cf' must be an array of 12 numbers");
                }
                var cf: [12]f64 = undefined;
                for (cf_arr.items, 0..) |num, j| {
                    cf[j] = switch (num) {
                        .integer => |v| @as(f64, @floatFromInt(v)),
                        .float => |v| v,
                        else => return jsonError(aa, .bad_request, "invalid_argument", "'cf' must be an array of 12 numbers"),
                    };
                }
                list[i] = .{ .path = path, .cf = cf };
            }
            parts = list;
        }
        var stepped = srv.svc.stepJob(id, dt, parts);
        defer stepped.deinit(srv.svc.allocator);
        if (stepped == .err) return jsonFault(aa, &stepped.err);
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.print("{{\"time\":{d}}}", .{stepped.ok});
        return .{ .status = .ok, .content_type = "application/json", .body = aw.writer.buffer[0..aw.writer.end] };
    }
    if (std.mem.eql(u8, action, "snapshot")) {
        if (method != .GET and method != .POST) return try methodNotAllowed(aa, "use GET");
        var snap = srv.svc.snapshotJob(id);
        defer snap.deinit(srv.svc.allocator);
        if (snap == .err) return jsonFault(aa, &snap.err);
        // Copy into the request arena: the Outcome's text is freed on return.
        const body_copy = try aa.dupe(u8, snap.ok);
        return .{ .status = .ok, .content_type = "application/json", .body = body_copy };
    }
    return notFound(aa);
}

fn jsonBatch(srv: *Server, aa: std.mem.Allocator, body: []u8) !Out {
    var parsed = parseJsonBody(aa, body) orelse
        return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
    defer parsed.deinit();
    const obj = jsonObject(&parsed) orelse
        return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
    const id = fieldStr(obj, "id") orelse
        return jsonError(aa, .bad_request, "invalid_argument", "missing 'id'");
    const script = fieldStr(obj, "script") orelse
        return jsonError(aa, .bad_request, "invalid_argument", "missing 'script'");
    if (value.hasNul(id) or value.hasNul(script)) {
        return jsonError(aa, .bad_request, "invalid_argument", "id/script must not contain NUL");
    }
    const timeout = fieldNum(obj, "timeout") orelse 60;
    const args = fieldStrList(aa, obj, "args") catch |err| switch (err) {
        error.InvalidArgs => return jsonError(aa, .bad_request, "invalid_argument", "invalid 'args' (want array of strings)"),
        error.OutOfMemory => return error.OutOfMemory,
    };
    const scriptz = try dupeZ(aa, script);
    const argsz = if (args) |a| try dupeArgsZ(aa, a) else &.{};
    return valuesJson(srv, aa, srv.svc.batchJob(id, scriptz, argsz, timeout));
}

fn jsonEval(srv: *Server, aa: std.mem.Allocator, body: []u8) !Out {
    var parsed = parseJsonBody(aa, body) orelse
        return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
    defer parsed.deinit();
    const obj = jsonObject(&parsed) orelse
        return jsonError(aa, .bad_request, "invalid_argument", "expected JSON object body");
    const script = fieldStr(obj, "script") orelse
        return jsonError(aa, .bad_request, "invalid_argument", "missing 'script'");
    if (value.hasNul(script)) {
        return jsonError(aa, .bad_request, "invalid_argument", "script must not contain NUL");
    }
    const lang_name = fieldStr(obj, "language") orelse "lua";
    const language = eval_mod.Language.fromName(lang_name) orelse
        return jsonError(aa, .bad_request, "invalid_argument", "unknown language (want lua or scheme)");
    const args = fieldStrList(aa, obj, "args") catch |err| switch (err) {
        error.InvalidArgs => return jsonError(aa, .bad_request, "invalid_argument", "invalid 'args' (want array of strings)"),
        error.OutOfMemory => return error.OutOfMemory,
    };
    const scriptz = try dupeZ(aa, script);
    const argsz = if (args) |a| try dupeArgsZ(aa, a) else &.{};
    return valuesJson(srv, aa, srv.svc.evalInline(language, scriptz, argsz));
}

// ---------------------------------------------------------------------------
// SOAP
// ---------------------------------------------------------------------------

fn soapFault(aa: std.mem.Allocator, status: std.http.Status, code: []const u8, message: []const u8, detail: []const u8) !Out {
    var aw = std.Io.Writer.Allocating.init(aa);
    const w = &aw.writer;
    try w.writeAll(
        \\<?xml version="1.0" encoding="utf-8"?>
        \\<soap:Envelope xmlns:soap="http://schemas.xmlsoap.org/soap/envelope/"><soap:Body><soap:Fault>
    );
    try w.writeAll("<faultcode>soap:");
    try w.writeAll(code);
    try w.writeAll("</faultcode><faultstring>");
    try value.escapeXml(w, message);
    try w.writeAll("</faultstring><detail><code>");
    try value.escapeXml(w, detail);
    try w.writeAll("</code></detail></soap:Fault></soap:Body></soap:Envelope>");
    return .{ .status = status, .content_type = "text/xml; charset=utf-8", .body = aw.writer.buffer[0..aw.writer.end] };
}

fn soapResponse(aa: std.mem.Allocator, method: []const u8, payload: []const u8) !Out {
    var aw = std.Io.Writer.Allocating.init(aa);
    const w = &aw.writer;
    try w.writeAll(
        \\<?xml version="1.0" encoding="utf-8"?>
        \\<soap:Envelope xmlns:soap="http://schemas.xmlsoap.org/soap/envelope/"><soap:Body>
    );
    try w.writeByte('<');
    try w.writeAll(method);
    try w.writeAll("Response xmlns=\"urn:Roblox\">");
    try w.writeAll(payload);
    try w.writeAll("</");
    try w.writeAll(method);
    try w.writeAll("Response></soap:Body></soap:Envelope>");
    return .{ .status = .ok, .content_type = "text/xml; charset=utf-8", .body = aw.writer.buffer[0..aw.writer.end] };
}

fn soapFaultFor(aa: std.mem.Allocator, f: *const service_mod.ServiceFault) !Out {
    const status = faultStatus(f.code);
    const code: []const u8 = if (@intFromEnum(status) >= 500) "Server" else "Client";
    return soapFault(aa, status, code, f.message, f.code.name());
}

fn valuesPayload(aa: std.mem.Allocator, vals: []abi.OwnedValue) ![]u8 {
    var aw = std.Io.Writer.Allocating.init(aa);
    for (vals) |*v| try value.writeXmlValue(&aw.writer, v);
    return aw.writer.buffer[0..aw.writer.end];
}

fn scalarPayload(aa: std.mem.Allocator, comptime fmt: []const u8, args: anytype) ![]u8 {
    var aw = std.Io.Writer.Allocating.init(aa);
    try aw.writer.print("<return>" ++ fmt ++ "</return>", args);
    return aw.writer.buffer[0..aw.writer.end];
}

fn soapRoute(srv: *Server, aa: std.mem.Allocator, body: []u8) !Out {
    var call = value.parseSoapBody(aa, body) catch {
        return soapFault(aa, .bad_request, "Client", "malformed SOAP envelope", "malformed");
    };
    // `call` owns an arena; no deinit needed (parent arena frees it).
    const m = call.method;

    // L8: entity decoding can produce embedded NULs (e.g. `&#0;`), which
    // the NUL-terminated C ABI would silently truncate. Reject them here.
    for (call.params) |p| {
        if (value.hasNul(p.name) or value.hasNul(p.text)) {
            return soapFault(aa, .bad_request, "Client", "parameter must not contain NUL", "invalid_argument");
        }
    }

    if (std.mem.eql(u8, m, "HelloWorld")) {
        return soapResponse(aa, m, try scalarPayload(aa, "{s}", .{srv.svc.helloWorld()}));
    }
    if (std.mem.eql(u8, m, "GetVersion")) {
        return soapResponse(aa, m, try scalarPayload(aa, "{s}", .{srv.svc.getVersion()}));
    }
    if (std.mem.eql(u8, m, "GetStatus")) {
        const st = srv.svc.getStatus();
        var aw = std.Io.Writer.Allocating.init(aa);
        try aw.writer.writeAll("<version>");
        try value.escapeXml(&aw.writer, st.version);
        try aw.writer.print("</version><environmentCount>{d}</environmentCount>", .{st.environment_count});
        return soapResponse(aa, m, aw.writer.buffer[0..aw.writer.end]);
    }
    if (std.mem.eql(u8, m, "Update")) {
        return soapResponse(aa, m, try scalarPayload(aa, "{s}", .{srv.svc.update()}));
    }
    if (std.mem.eql(u8, m, "GetAllJobs")) {
        var list = srv.svc.getAllJobs();
        defer list.deinit(srv.svc.allocator);
        if (list == .err) return soapFaultFor(aa, &list.err);
        var aw = std.Io.Writer.Allocating.init(aa);
        for (list.ok.jobs) |id| {
            try aw.writer.writeAll("<job>");
            try value.escapeXml(&aw.writer, id);
            try aw.writer.writeAll("</job>");
        }
        return soapResponse(aa, m, aw.writer.buffer[0..aw.writer.end]);
    }
    if (std.mem.eql(u8, m, "GetStandardOutMessages")) {
        const max = parseMaxParam(call.param("max"), 100);
        var logs = srv.svc.takeLogs(max);
        defer logs.deinit(srv.svc.allocator);
        if (logs == .err) return soapFaultFor(aa, &logs.err);
        var aw = std.Io.Writer.Allocating.init(aa);
        for (logs.ok) |*entry| {
            try aw.writer.print("<message level=\"{s}\" time=\"{d}\">", .{ entry.level.name(), entry.time });
            try value.escapeXml(&aw.writer, entry.text);
            try aw.writer.writeAll("</message>");
        }
        return soapResponse(aa, m, aw.writer.buffer[0..aw.writer.end]);
    }
    if (std.mem.eql(u8, m, "CloseAllJobs")) {
        var r = srv.svc.closeAll();
        defer r.deinit(srv.svc.allocator);
        return soapResponse(aa, m, try scalarPayload(aa, "{d}", .{r.ok}));
    }
    if (std.mem.eql(u8, m, "CloseTimedoutJobs")) {
        var r = srv.svc.closeTimedout();
        defer r.deinit(srv.svc.allocator);
        return soapResponse(aa, m, try scalarPayload(aa, "{d}", .{r.ok}));
    }
    if (std.mem.eql(u8, m, "OpenJob") or std.mem.eql(u8, m, "Execute") or std.mem.eql(u8, m, "BatchJob")) {
        const id = call.param("id") orelse
            return soapFault(aa, .bad_request, "Client", "missing parameter 'id'", "missing_parameter");
        const script = call.param("script") orelse
            return soapFault(aa, .bad_request, "Client", "missing parameter 'script'", "missing_parameter");
        const timeout = parseTimeoutParam(call.param("timeout"), 60) catch
            return soapFault(aa, .bad_request, "Client", "invalid 'timeout'", "invalid_argument");
        const scriptz = try dupeZ(aa, script);
        // M2: repeated `<arg>` siblings carry call arguments end to end.
        const raw_args = try call.allParams(aa, "arg");
        const argsz = try dupeArgsZ(aa, raw_args);
        var outcome = if (std.mem.eql(u8, m, "Execute"))
            srv.svc.execute(id, scriptz, argsz)
        else if (std.mem.eql(u8, m, "BatchJob"))
            srv.svc.batchJob(id, scriptz, argsz, timeout)
        else
            srv.svc.openJob(id, scriptz, argsz, timeout);
        defer outcome.deinit(srv.svc.allocator);
        if (outcome == .err) return soapFaultFor(aa, &outcome.err);
        return soapResponse(aa, m, try valuesPayload(aa, outcome.ok));
    }
    if (std.mem.eql(u8, m, "TouchJob")) {
        const id = call.param("id") orelse
            return soapFault(aa, .bad_request, "Client", "missing parameter 'id'", "missing_parameter");
        const timeout = parseTimeoutParam(call.param("timeout"), 60) catch
            return soapFault(aa, .bad_request, "Client", "invalid 'timeout'", "invalid_argument");
        var r = srv.svc.touchJob(id, timeout);
        defer r.deinit(srv.svc.allocator);
        if (r == .err) return soapFaultFor(aa, &r.err);
        return soapResponse(aa, m, try scalarPayload(aa, "{d}", .{r.ok}));
    }
    if (std.mem.eql(u8, m, "CloseJob")) {
        const id = call.param("id") orelse
            return soapFault(aa, .bad_request, "Client", "missing parameter 'id'", "missing_parameter");
        var r = srv.svc.closeJob(id);
        defer r.deinit(srv.svc.allocator);
        if (r == .err) return soapFaultFor(aa, &r.err);
        return soapResponse(aa, m, try scalarPayload(aa, "OK", .{}));
    }
    if (std.mem.eql(u8, m, "GetTimeout")) {
        const id = call.param("id") orelse
            return soapFault(aa, .bad_request, "Client", "missing parameter 'id'", "missing_parameter");
        var r = srv.svc.getTimeout(id);
        defer r.deinit(srv.svc.allocator);
        if (r == .err) return soapFaultFor(aa, &r.err);
        return soapResponse(aa, m, try scalarPayload(aa, "{d}", .{r.ok}));
    }
    if (std.mem.eql(u8, m, "CloseOrphanedJobs")) {
        var actives = std.ArrayListUnmanaged([]const u8).empty;
        const raw = try call.allParams(aa, "active");
        for (raw) |entry| {
            // Accept one comma-separated value as well as repeated elements.
            if (std.mem.indexOfScalar(u8, entry, ',') != null and raw.len == 1) {
                var parts = std.mem.splitSequence(u8, entry, ",");
                while (parts.next()) |p| {
                    const t = std.mem.trim(u8, p, " \t");
                    if (t.len > 0) try actives.append(aa, t);
                }
            } else if (entry.len > 0) {
                try actives.append(aa, entry);
            }
        }
        var r = srv.svc.closeOrphaned(actives.items);
        defer r.deinit(srv.svc.allocator);
        if (r == .err) return soapFaultFor(aa, &r.err);
        return soapResponse(aa, m, try scalarPayload(aa, "{d}", .{r.ok}));
    }
    return soapFault(aa, .bad_request, "Client", "unknown method", "unknown_method");
}

fn parseMaxParam(text: ?[]const u8, default: usize) usize {
    const t = text orelse return default;
    const n = std.fmt.parseInt(usize, std.mem.trim(u8, t, " \t"), 10) catch return default;
    return @min(n, 100_000);
}

fn parseTimeoutParam(text: ?[]const u8, default: f64) !f64 {
    const t = text orelse return default;
    const v = std.fmt.parseFloat(f64, std.mem.trim(u8, t, " \t")) catch return error.Invalid;
    if (!std.math.isFinite(v) or v < 0) return error.Invalid;
    return v;
}

// ---------------------------------------------------------------------------
// tests (in-process routing, no sockets)
// ---------------------------------------------------------------------------

const testing = std.testing;

const Fixture = struct {
    box: *abi.Bridge,
    svc: *Service,
    srv: Server,
    flag: std.atomic.Value(bool),
    arena: std.heap.ArenaAllocator,

    fn deinit(f: *Fixture) void {
        f.arena.deinit();
        f.svc.deinit();
        testing.allocator.destroy(f.svc);
    }
};

fn testServer() !Fixture {
    const box = try testing.allocator.create(abi.Bridge);
    errdefer testing.allocator.destroy(box);
    box.* = try abi.Bridge.initMock();
    const svc = try testing.allocator.create(Service);
    errdefer testing.allocator.destroy(svc);
    svc.* = try Service.init(testing.allocator, testing.io, box, "9.9.9-test");
    return .{
        .box = box,
        .svc = svc,
        .srv = Server{
            .svc = svc,
            .io = testing.io,
            .gpa = testing.allocator,
            .shutdown = undefined,
        },
        .flag = std.atomic.Value(bool).init(false),
        .arena = std.heap.ArenaAllocator.init(testing.allocator),
    };
}

fn callRoute(
    srv: *Server,
    aa: std.mem.Allocator,
    method: std.http.Method,
    target: []const u8,
    body: []const u8,
) !Out {
    const owned_body = try aa.dupe(u8, body);
    return route(srv, aa, method, target, owned_body);
}

test "connection slots are capped" {
    var active = std.atomic.Value(u32).init(0);
    try testing.expect(tryAcquireSlot(&active, 2));
    try testing.expect(tryAcquireSlot(&active, 2));
    try testing.expect(!tryAcquireSlot(&active, 2));
    try testing.expectEqual(@as(u32, 2), active.load(.acquire));
    _ = active.fetchSub(1, .monotonic);
    try testing.expect(tryAcquireSlot(&active, 2));
}

test "info and 404/405" {
    var t = try testServer();
    defer t.deinit();
    t.srv.shutdown = &t.flag;
    const aa = t.arena.allocator();

    const info = try callRoute(&t.srv, aa, .GET, "/", "");
    try testing.expectEqual(std.http.Status.ok, info.status);
    try testing.expect(std.mem.indexOf(u8, info.body, "polyform-server") != null);

    const nf = try callRoute(&t.srv, aa, .GET, "/nope", "");
    try testing.expectEqual(std.http.Status.not_found, nf.status);

    const mna = try callRoute(&t.srv, aa, .DELETE, "/api/status", "");
    try testing.expectEqual(std.http.Status.method_not_allowed, mna.status);
}

test "studio load/step/snapshot routes" {
    var t = try testServer();
    defer t.deinit();
    t.srv.shutdown = &t.flag;
    const aa = t.arena.allocator();

    const before = try callRoute(&t.srv, aa, .POST, "/api/jobs/studio/step", "{\"dt\":0.5}");
    try testing.expectEqual(std.http.Status.not_found, before.status);

    const opened = try callRoute(&t.srv, aa, .POST, "/api/jobs/studio", "{\"script\":\"\",\"timeout\":60}");
    try testing.expectEqual(std.http.Status.ok, opened.status);

    const loaded = try callRoute(&t.srv, aa, .POST, "/api/jobs/studio/load", "{\"xml\":\"<roblox/>\"}");
    try testing.expectEqual(std.http.Status.ok, loaded.status);
    try testing.expect(std.mem.indexOf(u8, loaded.body, "\"loaded\":true") != null);

    const stepped = try callRoute(&t.srv, aa, .POST, "/api/jobs/studio/step", "{\"dt\":1}");
    try testing.expectEqual(std.http.Status.ok, stepped.status);
    try testing.expect(std.mem.indexOf(u8, stepped.body, "\"time\":1") != null);

    const snap = try callRoute(&t.srv, aa, .GET, "/api/jobs/studio/snapshot", "");
    try testing.expectEqual(std.http.Status.ok, snap.status);
    try testing.expect(std.mem.indexOf(u8, snap.body, "\"path\":\"Workspace#0/Part#0\"") != null);
    try testing.expect(std.mem.indexOf(u8, snap.body, "-4.9") != null);

    const bad = try callRoute(&t.srv, aa, .POST, "/api/jobs/studio/step", "{}");
    try testing.expectEqual(std.http.Status.bad_request, bad.status);
}

test "json facade round trip" {
    var t = try testServer();
    defer t.deinit();
    t.srv.shutdown = &t.flag;
    const aa = t.arena.allocator();

    const st = try callRoute(&t.srv, aa, .GET, "/api/status", "");
    try testing.expect(std.mem.indexOf(u8, st.body, "9.9.9-test") != null);

    const open_body = try aa.dupe(u8, "{\"script\":\"return 1 + 2\",\"timeout\":60}");
    const opened = try callRoute(&t.srv, aa, .POST, "/api/jobs/demo", open_body);
    try testing.expectEqual(std.http.Status.ok, opened.status);
    try testing.expect(std.mem.indexOf(u8, opened.body, "\"text\":\"3\"") != null);

    const exe_body = try aa.dupe(u8, "{\"script\":\"return 6 * 7\"}");
    const exe = try callRoute(&t.srv, aa, .POST, "/api/jobs/demo/execute", exe_body);
    try testing.expect(std.mem.indexOf(u8, exe.body, "\"text\":\"42\"") != null);

    const jobs = try callRoute(&t.srv, aa, .GET, "/api/jobs", "");
    try testing.expect(std.mem.indexOf(u8, jobs.body, "\"demo\"") != null);

    const touch_body = try aa.dupe(u8, "{\"timeout\":30}");
    const touched = try callRoute(&t.srv, aa, .POST, "/api/jobs/demo/touch", touch_body);
    try testing.expectEqual(std.http.Status.ok, touched.status);
    // L10: touch returns the remaining seconds directly (single lookup).
    try testing.expect(std.mem.indexOf(u8, touched.body, "\"timeout\"") != null);

    // M2: args ride along end to end through the JSON facade.
    const args_body = try aa.dupe(u8, "{\"script\":\"return ...\",\"args\":[\"7\",\"\\\"hi\\\"\"]}");
    const with_args = try callRoute(&t.srv, aa, .POST, "/api/eval", args_body);
    try testing.expectEqual(std.http.Status.ok, with_args.status);
    try testing.expect(std.mem.indexOf(u8, with_args.body, "\"text\":\"7\"") != null);
    try testing.expect(std.mem.indexOf(u8, with_args.body, "\"text\":\"hi\"") != null);

    // L8: embedded NUL bytes are rejected, never silently truncated.
    const nul_body = try aa.dupe(u8, "{\"script\":\"return 1\"}");
    nul_body[11] = 0;
    const nul = try callRoute(&t.srv, aa, .POST, "/api/jobs/nuljob", nul_body);
    try testing.expectEqual(std.http.Status.bad_request, nul.status);

    const print_body = try aa.dupe(u8, "{\"script\":\"print(1)\"}");
    _ = try callRoute(&t.srv, aa, .POST, "/api/jobs/p", print_body);
    const logs = try callRoute(&t.srv, aa, .GET, "/api/logs?max=5", "");
    try testing.expect(std.mem.indexOf(u8, logs.body, "\"messages\"") != null);

    const del = try callRoute(&t.srv, aa, .DELETE, "/api/jobs/demo", "");
    try testing.expectEqual(std.http.Status.ok, del.status);

    const scheme_body = try aa.dupe(u8, "{\"language\":\"scheme\",\"script\":\"(+ 1 2)\"}");
    const scheme = try callRoute(&t.srv, aa, .POST, "/api/eval", scheme_body);
    try testing.expectEqual(std.http.Status.not_implemented, scheme.status);
}

test "soap: hello, open, execute, fault" {
    var t = try testServer();
    defer t.deinit();
    t.srv.shutdown = &t.flag;
    const aa = t.arena.allocator();

    const hello = try callRoute(&t.srv, aa, .POST, "/", "<soap:Envelope xmlns:soap=\"http://schemas.xmlsoap.org/soap/envelope/\"><soap:Body><HelloWorld xmlns=\"urn:Roblox\"/></soap:Body></soap:Envelope>");
    try testing.expectEqual(std.http.Status.ok, hello.status);
    try testing.expect(std.mem.indexOf(u8, hello.body, "Hello World") != null);

    const open = try callRoute(&t.srv, aa, .POST, "/WebService", "<soap:Envelope xmlns:soap=\"http://schemas.xmlsoap.org/soap/envelope/\"><soap:Body><OpenJob xmlns=\"urn:Roblox\"><id>s1</id><script>return 1 + 2</script><timeout>60</timeout></OpenJob></soap:Body></soap:Envelope>");
    try testing.expect(std.mem.indexOf(u8, open.body, "<value type=\"number\">3</value>") != null);

    const bad = try callRoute(&t.srv, aa, .POST, "/", "<soap:Envelope xmlns:soap=\"http://schemas.xmlsoap.org/soap/envelope/\"><soap:Body><Nope xmlns=\"urn:Roblox\"/></soap:Body></soap:Envelope>");
    try testing.expectEqual(std.http.Status.bad_request, bad.status);
    try testing.expect(std.mem.indexOf(u8, bad.body, "Fault") != null);

    const missing = try callRoute(&t.srv, aa, .POST, "/", "<soap:Envelope xmlns:soap=\"http://schemas.xmlsoap.org/soap/envelope/\"><soap:Body><Execute xmlns=\"urn:Roblox\"><id>ghost</id><script>return 1</script></Execute></soap:Body></soap:Envelope>");
    try testing.expectEqual(std.http.Status.not_found, missing.status);

    // M2: repeated <arg> siblings thread call arguments through SOAP.
    const with_args = try callRoute(&t.srv, aa, .POST, "/", "<soap:Envelope xmlns:soap=\"http://schemas.xmlsoap.org/soap/envelope/\"><soap:Body><Execute xmlns=\"urn:Roblox\"><id>s1</id><script>return ...</script><arg>9</arg><arg>\"nine\"</arg></Execute></soap:Body></soap:Envelope>");
    try testing.expectEqual(std.http.Status.ok, with_args.status);
    try testing.expect(std.mem.indexOf(u8, with_args.body, "<value type=\"number\">9</value>") != null);
    try testing.expect(std.mem.indexOf(u8, with_args.body, "<value type=\"string\">nine</value>") != null);
}

test "legacy C++ WebService routes remain available" {
    var t = try testServer();
    defer t.deinit();
    t.srv.shutdown = &t.flag;
    const aa = t.arena.allocator();

    const ver = try callRoute(&t.srv, aa, .GET, "/version", "");
    try testing.expectEqual(std.http.Status.ok, ver.status);
    try testing.expect(std.mem.indexOf(u8, ver.body, "9.9.9-test") != null);

    const status = try callRoute(&t.srv, aa, .GET, "/status", "");
    try testing.expect(std.mem.indexOf(u8, status.body, "\"environmentCount\"") != null);

    const opened = try callRoute(&t.srv, aa, .PUT, "/jobs/legacy", "{\"script\":\"return 1 + 2\",\"timeout\":60}");
    try testing.expectEqual(std.http.Status.ok, opened.status);
    try testing.expect(std.mem.indexOf(u8, opened.body, "\"result\":[3]") != null);

    const timeout = try callRoute(&t.srv, aa, .GET, "/jobs/legacy/timeout", "");
    try testing.expect(std.mem.indexOf(u8, timeout.body, "\"timeout\"") != null);

    const touched = try callRoute(&t.srv, aa, .POST, "/jobs/legacy/touch", "{\"timeout\":30}");
    try testing.expectEqual(std.http.Status.ok, touched.status);

    const executed = try callRoute(&t.srv, aa, .POST, "/jobs/legacy/execute", "{\"script\":\"return 6 * 7\",\"arguments\":[3]}");
    try testing.expect(std.mem.indexOf(u8, executed.body, "\"result\":[42]") != null);

    const jobs = try callRoute(&t.srv, aa, .GET, "/jobs", "");
    try testing.expect(std.mem.indexOf(u8, jobs.body, "\"legacy\"") != null);

    const orphans = try callRoute(&t.srv, aa, .POST, "/jobs/close-orphaned", "{\"activeJobs\":[\"legacy\"]}");
    try testing.expect(std.mem.indexOf(u8, orphans.body, "\"closed\":0") != null);

    const timedout = try callRoute(&t.srv, aa, .POST, "/jobs/close-timedout", "");
    try testing.expectEqual(std.http.Status.ok, timedout.status);

    const messages = try callRoute(&t.srv, aa, .GET, "/messages?maxCount=10", "");
    try testing.expect(std.mem.indexOf(u8, messages.body, "\"messages\"") != null);

    const closed = try callRoute(&t.srv, aa, .DELETE, "/jobs/legacy", "");
    try testing.expectEqual(std.http.Status.ok, closed.status);
}
