//! Zig side of the `polyform_webservice` C ABI.
//!
//! Declares the `extern fn` entry points, the `Bridge` (which resolves them
//! either from the in-process mock engine or from a shared library loaded
//! with `std.DynLib`), and the `Engine`/`Environment` wrappers with `deinit`.
//!
//! Memory rule: everything the engine hands out is copied into Zig-owned
//! memory and then released with the matching `pfws_free_*` call.

const std = @import("std");

pub const ABI_VERSION: u32 = 1;

pub const Status = enum(c_int) {
    ok = 0,
    invalid_arg = 1,
    not_found = 2,
    eval = 3,
    unsupported_lang = 4,
    internal = 5,
};

pub const ValueType = enum(c_int) {
    nil = 0,
    boolean = 1,
    number = 2,
    string = 3,
    table = 4,
};

pub const Value = extern struct {
    vtype: ValueType,
    text: ?[*:0]const u8,
    items: ?[*]const Value,
    count: usize,
};

pub const StringList = extern struct {
    items: ?[*]const [*:0]const u8,
    count: usize,
};

pub const Language = enum(c_int) {
    lua = 0,
    scheme = 1,
};

pub const EvalRequest = extern struct {
    language: Language,
    source: [*:0]const u8,
    chunk_name: [*:0]const u8,
    args: StringList,
};

pub const LogLevel = enum(c_int) {
    output = 0,
    info = 1,
    warning = 2,
    @"error" = 3,

    pub fn name(self: LogLevel) []const u8 {
        return switch (self) {
            .output => "output",
            .info => "info",
            .warning => "warning",
            .@"error" => "error",
        };
    }

    pub fn fromName(s: []const u8) ?LogLevel {
        if (std.ascii.eqlIgnoreCase(s, "output")) return .output;
        if (std.ascii.eqlIgnoreCase(s, "info")) return .info;
        if (std.ascii.eqlIgnoreCase(s, "warning")) return .warning;
        if (std.ascii.eqlIgnoreCase(s, "error")) return .@"error";
        return null;
    }
};

pub const LogMessage = extern struct {
    level: LogLevel,
    time: f64,
    text: [*:0]const u8,
};

pub const LogSinkFn = ?*const fn (level: LogLevel, text: [*:0]const u8, user_data: ?*anyopaque) callconv(.c) void;

pub const Options = extern struct {
    abi_version: u32,
    reserved: u32 = 0,
    user_data: ?*anyopaque = null,
    log_sink: LogSinkFn = null,
};

pub const OpaqueEngine = opaque {};
pub const OpaqueEnv = opaque {};

pub extern fn pfws_abi_version() u32;
pub extern fn pfws_engine_create(opts: *const Options, out: *?*OpaqueEngine, out_error: *? [*:0]const u8) Status;
pub extern fn pfws_engine_destroy(engine: *OpaqueEngine) void;
pub extern fn pfws_env_create(engine: *OpaqueEngine, out: *?*OpaqueEnv, out_error: *? [*:0]const u8) Status;
pub extern fn pfws_env_destroy(env: *OpaqueEnv) void;
pub extern fn pfws_env_eval(env: *OpaqueEnv, req: *const EvalRequest, out_values: *?[*]Value, out_count: *usize, out_error: *? [*:0]const u8) Status;
pub extern fn pfws_engine_take_logs(engine: *OpaqueEngine, max: usize, out: *?[*]LogMessage, out_count: *usize) Status;
pub extern fn pfws_free_string(s: [*:0]const u8) void;
pub extern fn pfws_free_values(values: ?[*]Value, count: usize) void;
pub extern fn pfws_free_logs(msgs: ?[*]LogMessage, count: usize) void;
pub extern fn pfws_env_load_place(env: *OpaqueEnv, xml: [*:0]const u8, len: usize, out_error: *? [*:0]const u8) Status;
pub extern fn pfws_env_step(env: *OpaqueEnv, dt: f64, out_time: *f64, out_error: *? [*:0]const u8) Status;
pub extern fn pfws_env_snapshot(env: *OpaqueEnv, out_json: *? [*:0]u8, out_error: *? [*:0]const u8) Status;
pub extern fn pfws_env_set_part(env: *OpaqueEnv, path: [*:0]const u8, cf12: *const [12]f64, out_error: *? [*:0]const u8) Status;

/// Tiny spin lock for places that have no `std.Io` available (notably the
/// C ABI engine implementation, which runs on unknown threads).
pub const SpinLock = struct {
    flag: std.atomic.Value(u8) = std.atomic.Value(u8).init(0),

    pub fn lock(self: *SpinLock) void {
        while (self.flag.cmpxchgStrong(0, 1, .acquire, .monotonic) != null) {
            std.atomic.spinLoopHint();
        }
    }

    pub fn unlock(self: *SpinLock) void {
        self.flag.store(0, .release);
    }
};

/// Zig-owned copy of an engine value (table children recurse).
pub const OwnedValue = struct {
    vtype: ValueType,
    text: ?[]u8,
    items: []OwnedValue,

    pub fn deinit(self: *OwnedValue, allocator: std.mem.Allocator) void {
        if (self.text) |t| allocator.free(t);
        for (self.items) |*item| item.deinit(allocator);
        allocator.free(self.items);
        self.* = undefined;
    }

    pub fn deinitSlice(values: []OwnedValue, allocator: std.mem.Allocator) void {
        for (values) |*v| v.deinit(allocator);
        allocator.free(values);
    }

    const max_depth: u32 = 32;

    pub fn copyFromC(allocator: std.mem.Allocator, cval: *const Value, depth: u32) std.mem.Allocator.Error!OwnedValue {
        var out = OwnedValue{ .vtype = cval.vtype, .text = null, .items = &.{} };
        if (cval.text) |t| {
            out.text = try allocator.dupe(u8, std.mem.span(t));
        }
        if (cval.vtype == .table and depth < max_depth) {
            if (cval.items) |items| {
                const slice = items[0..cval.count];
                out.items = try allocator.alloc(OwnedValue, slice.len);
                for (slice, 0..) |*item, i| {
                    out.items[i] = try copyFromC(allocator, item, depth + 1);
                }
            }
        }
        return out;
    }
};

pub const OwnedLog = struct {
    level: LogLevel,
    time: f64,
    text: []u8,

    pub fn deinitSlice(logs: []OwnedLog, allocator: std.mem.Allocator) void {
        for (logs) |l| allocator.free(l.text);
        allocator.free(logs);
    }
};

/// An engine-side failure with its message copied into Zig memory.
pub const EngineFault = struct {
    status: Status,
    message: []u8,
};

/// Result of an evaluation: values on success, status + message on failure.
/// Always call `deinit` when done.
pub const EvalOutcome = union(enum) {
    ok: []OwnedValue,
    err: EngineFault,

    pub fn deinit(self: *EvalOutcome, allocator: std.mem.Allocator) void {
        switch (self.*) {
            .ok => |vals| OwnedValue.deinitSlice(vals, allocator),
            .err => |*f| allocator.free(f.message),
        }
        self.* = undefined;
    }
};

pub const BridgeError = error{
    BadAbiVersion,
    MissingSymbol,
    LibraryLoadFailed,
    InvalidArg,
    NotFound,
    UnsupportedLanguage,
    EvalFailed,
    Internal,
    Unsupported,
    OutOfMemory,
};

/// Studio remote-play outcome (load/step/snapshot): message copied on error.
pub const PlaceOutcome = union(enum) {
    ok: void,
    err: EngineFault,
    pub fn deinit(self: *PlaceOutcome, allocator: std.mem.Allocator) void {
        if (self.* == .err) allocator.free(self.err.message);
        self.* = undefined;
    }
};

/// One client-authoritative part transform for pfws_env_set_part:
/// full name path ("Name#ordinal/...", see the C header) plus
/// translation xyz then rotation rows m00..m22.
pub const PartTransform = struct {
    path: []const u8,
    cf: [12]f64,
};

pub const StepOutcome = union(enum) {
    ok: f64,
    err: EngineFault,
    pub fn deinit(self: *StepOutcome, allocator: std.mem.Allocator) void {
        if (self.* == .err) allocator.free(self.err.message);
        self.* = undefined;
    }
};

pub const SnapshotOutcome = union(enum) {
    ok: []u8,
    err: EngineFault,
    pub fn deinit(self: *SnapshotOutcome, allocator: std.mem.Allocator) void {
        switch (self.*) {
            .ok => |text| allocator.free(text),
            .err => |*f| allocator.free(f.message),
        }
        self.* = undefined;
    }
};

pub fn statusToError(s: Status) BridgeError {
    return switch (s) {
        .ok => unreachable,
        .invalid_arg => error.InvalidArg,
        .not_found => error.NotFound,
        .eval => error.EvalFailed,
        .unsupported_lang => error.UnsupportedLanguage,
        .internal => error.Internal,
    };
}

pub const AbiVersionFn = *const fn () callconv(.c) u32;
pub const EngineCreateFn = *const fn (*const Options, *?*OpaqueEngine, *? [*:0]const u8) callconv(.c) Status;
pub const EngineDestroyFn = *const fn (*OpaqueEngine) callconv(.c) void;
pub const EnvCreateFn = *const fn (*OpaqueEngine, *?*OpaqueEnv, *? [*:0]const u8) callconv(.c) Status;
pub const EnvDestroyFn = *const fn (*OpaqueEnv) callconv(.c) void;
pub const EnvEvalFn = *const fn (*OpaqueEnv, *const EvalRequest, *?[*]Value, *usize, *? [*:0]const u8) callconv(.c) Status;
pub const TakeLogsFn = *const fn (*OpaqueEngine, usize, *?[*]LogMessage, *usize) callconv(.c) Status;
pub const FreeStringFn = *const fn ([*:0]const u8) callconv(.c) void;
pub const FreeValuesFn = *const fn (?[*]Value, usize) callconv(.c) void;
pub const FreeLogsFn = *const fn (?[*]LogMessage, usize) callconv(.c) void;
pub const EnvLoadPlaceFn = *const fn (*OpaqueEnv, [*:0]const u8, usize, *? [*:0]const u8) callconv(.c) Status;
pub const EnvStepFn = *const fn (*OpaqueEnv, f64, *f64, *? [*:0]const u8) callconv(.c) Status;
pub const EnvSnapshotFn = *const fn (*OpaqueEnv, *? [*:0]u8, *? [*:0]const u8) callconv(.c) Status;
pub const EnvSetPartFn = *const fn (*OpaqueEnv, [*:0]const u8, *const [12]f64, *? [*:0]const u8) callconv(.c) Status;

pub const VTable = struct {
    abi_version: AbiVersionFn,
    engine_create: EngineCreateFn,
    engine_destroy: EngineDestroyFn,
    env_create: EnvCreateFn,
    env_destroy: EnvDestroyFn,
    env_eval: EnvEvalFn,
    take_logs: TakeLogsFn,
    free_string: FreeStringFn,
    free_values: FreeValuesFn,
    free_logs: FreeLogsFn,
    /// Optional Studio remote-play entry points; null when the loaded
    /// engine predates them.
    env_load_place: ?EnvLoadPlaceFn = null,
    env_step: ?EnvStepFn = null,
    env_snapshot: ?EnvSnapshotFn = null,
    env_set_part: ?EnvSetPartFn = null,
};

/// Resolves the engine ABI either from symbols linked into this process
/// (integrated mode) or from a shared library loaded at runtime
/// (dedicated mode).  Owns the engine instance.
pub const Bridge = struct {
    vt: VTable,
    lib: ?std.DynLib,
    engine: *OpaqueEngine,
    backend_name: []const u8,

    /// Integrated mode: use the engine linked into this process.
    pub fn initMock() BridgeError!Bridge {
        return initMockWithUserData(null);
    }

    /// Integrated mode, with engine-defined initialization data (OpenRBX
    /// uses this to hand the engine its content folder).
    pub fn initMockWithUserData(user_data: ?*anyopaque) BridgeError!Bridge {
        // Resolved lazily to avoid a circular import (mock.zig imports this
        // module for the ABI types).
        const mock = @import("engine/mock.zig");
        const vt = VTable{
            .abi_version = mock.pfws_abi_version,
            .engine_create = mock.pfws_engine_create,
            .engine_destroy = mock.pfws_engine_destroy,
            .env_create = mock.pfws_env_create,
            .env_destroy = mock.pfws_env_destroy,
            .env_eval = mock.pfws_env_eval,
            .take_logs = mock.pfws_engine_take_logs,
            .free_string = mock.pfws_free_string,
            .free_values = mock.pfws_free_values,
            .free_logs = mock.pfws_free_logs,
            .env_load_place = mock.pfws_env_load_place,
            .env_step = mock.pfws_env_step,
            .env_snapshot = mock.pfws_env_snapshot,
            .env_set_part = mock.pfws_env_set_part,
        };
        return initWithVTable(vt, null, "mock", user_data);
    }

    /// Dedicated mode: load the engine from `path` at runtime.
    pub fn initDynamic(path: []const u8) BridgeError!Bridge {
        return initDynamicWithUserData(path, null);
    }

    /// Dedicated mode with engine-defined initialization data.
    pub fn initDynamicWithUserData(path: []const u8, user_data: ?*anyopaque) BridgeError!Bridge {
        var lib = std.DynLib.open(path) catch return error.LibraryLoadFailed;
        errdefer lib.close();
        const vt = VTable{
            .abi_version = lib.lookup(AbiVersionFn, "pfws_abi_version") orelse return error.MissingSymbol,
            .engine_create = lib.lookup(EngineCreateFn, "pfws_engine_create") orelse return error.MissingSymbol,
            .engine_destroy = lib.lookup(EngineDestroyFn, "pfws_engine_destroy") orelse return error.MissingSymbol,
            .env_create = lib.lookup(EnvCreateFn, "pfws_env_create") orelse return error.MissingSymbol,
            .env_destroy = lib.lookup(EnvDestroyFn, "pfws_env_destroy") orelse return error.MissingSymbol,
            .env_eval = lib.lookup(EnvEvalFn, "pfws_env_eval") orelse return error.MissingSymbol,
            .take_logs = lib.lookup(TakeLogsFn, "pfws_engine_take_logs") orelse return error.MissingSymbol,
            .free_string = lib.lookup(FreeStringFn, "pfws_free_string") orelse return error.MissingSymbol,
            .free_values = lib.lookup(FreeValuesFn, "pfws_free_values") orelse return error.MissingSymbol,
            .free_logs = lib.lookup(FreeLogsFn, "pfws_free_logs") orelse return error.MissingSymbol,
            .env_load_place = lib.lookup(EnvLoadPlaceFn, "pfws_env_load_place"),
            .env_step = lib.lookup(EnvStepFn, "pfws_env_step"),
            .env_snapshot = lib.lookup(EnvSnapshotFn, "pfws_env_snapshot"),
            .env_set_part = lib.lookup(EnvSetPartFn, "pfws_env_set_part"),
        };
        return initWithVTable(vt, lib, "external", user_data);
    }

    fn initWithVTable(vt: VTable, lib: ?std.DynLib, backend_name: []const u8, user_data: ?*anyopaque) BridgeError!Bridge {
        if (vt.abi_version() != ABI_VERSION) return error.BadAbiVersion;
        const opts = Options{ .abi_version = ABI_VERSION, .user_data = user_data };
        var engine: ?*OpaqueEngine = null;
        var out_error: ?[*:0]const u8 = null;
        const st = vt.engine_create(&opts, &engine, &out_error);
        if (out_error) |e| {
            std.log.err("engine_create failed: {s}", .{std.mem.span(e)});
            vt.free_string(e);
        }
        if (st != .ok) return statusToError(st);
        return .{
            .vt = vt,
            .lib = lib,
            .engine = engine.?,
            .backend_name = backend_name,
        };
    }

    pub fn deinit(self: *Bridge) void {
        self.vt.engine_destroy(self.engine);
        if (self.lib) |*lib| lib.close();
        self.* = undefined;
    }

    pub fn createEnv(self: *const Bridge) BridgeError!Environment {
        var handle: ?*OpaqueEnv = null;
        var out_error: ?[*:0]const u8 = null;
        const st = self.vt.env_create(self.engine, &handle, &out_error);
        if (out_error) |e| {
            std.log.err("env_create failed: {s}", .{std.mem.span(e)});
            self.vt.free_string(e);
        }
        if (st != .ok) return statusToError(st);
        return .{ .bridge = self, .handle = handle.? };
    }

    pub fn takeLogs(self: *const Bridge, max: usize, allocator: std.mem.Allocator) (BridgeError || std.mem.Allocator.Error)![]OwnedLog {
        var msgs: ?[*]LogMessage = null;
        var count: usize = 0;
        const st = self.vt.take_logs(self.engine, max, &msgs, &count);
        if (st != .ok) return statusToError(st);
        defer self.vt.free_logs(msgs, count);
        if (count == 0) return try allocator.alloc(OwnedLog, 0);
        const out = try allocator.alloc(OwnedLog, count);
        for (msgs.?[0..count], 0..) |*m, i| {
            out[i] = .{
                .level = m.level,
                .time = m.time,
                .text = try allocator.dupe(u8, std.mem.span(m.text)),
            };
        }
        return out;
    }
};

pub const EvalArgs = struct {
    language: Language = .lua,
    source: [:0]const u8,
    chunk_name: [:0]const u8 = "chunk",
    args: []const [:0]const u8 = &.{},
};

/// A live engine environment. Call `deinit` when done.
pub const Environment = struct {
    bridge: *const Bridge,
    handle: *OpaqueEnv,

    pub fn deinit(self: Environment) void {
        self.bridge.vt.env_destroy(self.handle);
    }

    pub fn eval(self: Environment, req: EvalArgs, allocator: std.mem.Allocator) std.mem.Allocator.Error!EvalOutcome {
        const arg_items = try allocator.alloc([*:0]const u8, req.args.len);
        defer allocator.free(arg_items);
        for (req.args, 0..) |a, i| arg_items[i] = a;
        const c_req = EvalRequest{
            .language = req.language,
            .source = req.source,
            .chunk_name = req.chunk_name,
            .args = .{
                .items = if (arg_items.len > 0) arg_items.ptr else null,
                .count = arg_items.len,
            },
        };
        var out_values: ?[*]Value = null;
        var out_count: usize = 0;
        var out_error: ?[*:0]const u8 = null;
        const st = self.bridge.vt.env_eval(self.handle, &c_req, &out_values, &out_count, &out_error);
        if (st != .ok) {
            const message = if (out_error) |e| blk: {
                const copy = try allocator.dupe(u8, std.mem.span(e));
                self.bridge.vt.free_string(e);
                break :blk copy;
            } else try allocator.dupe(u8, "engine reported an error without a message");
            return EvalOutcome{ .err = .{ .status = st, .message = message } };
        }
        if (out_error) |e| self.bridge.vt.free_string(e);
        defer self.bridge.vt.free_values(out_values, out_count);
        if (out_count == 0) {
            return EvalOutcome{ .ok = try allocator.alloc(OwnedValue, 0) };
        }
        const cvals = out_values.?[0..out_count];
        const owned = try allocator.alloc(OwnedValue, cvals.len);
        for (cvals, 0..) |*cval, i| {
            owned[i] = try OwnedValue.copyFromC(allocator, cval, 0);
        }
        return EvalOutcome{ .ok = owned };
    }

    fn takeError(self: Environment, allocator: std.mem.Allocator, out_error: ?[*:0]const u8) std.mem.Allocator.Error![]u8 {
        if (out_error) |e| {
            const copy = try allocator.dupe(u8, std.mem.span(e));
            self.bridge.vt.free_string(e);
            return copy;
        }
        return try allocator.dupe(u8, "engine reported an error without a message");
    }

    /// Studio remote play: load a serialized place (Roblox XML) and switch
    /// this environment to manual stepping. `xml` must be NUL-terminated
    /// for the ABI (its length is also passed).
    pub fn loadPlace(self: Environment, xml: [:0]const u8, allocator: std.mem.Allocator) std.mem.Allocator.Error!PlaceOutcome {
        const fn_ptr = self.bridge.vt.env_load_place orelse
            return .{ .err = .{ .status = .unsupported_lang, .message = try allocator.dupe(u8, "engine does not export pfws_env_load_place") } };
        var out_error: ?[*:0]const u8 = null;
        const st = fn_ptr(self.handle, xml.ptr, xml.len, &out_error);
        if (st != .ok) {
            return .{ .err = .{ .status = st, .message = try self.takeError(allocator, out_error) } };
        }
        if (out_error) |e| self.bridge.vt.free_string(e);
        return .{ .ok = {} };
    }

    /// Advance physics + scripts by `dt` seconds; returns simulated time.
    pub fn step(self: Environment, dt: f64, allocator: std.mem.Allocator) std.mem.Allocator.Error!StepOutcome {
        const fn_ptr = self.bridge.vt.env_step orelse
            return .{ .err = .{ .status = .unsupported_lang, .message = try allocator.dupe(u8, "engine does not export pfws_env_step") } };
        var out_error: ?[*:0]const u8 = null;
        var time: f64 = 0;
        const st = fn_ptr(self.handle, dt, &time, &out_error);
        if (st != .ok) {
            return .{ .err = .{ .status = st, .message = try self.takeError(allocator, out_error) } };
        }
        if (out_error) |e| self.bridge.vt.free_string(e);
        return .{ .ok = time };
    }

    /// JSON snapshot of every PartInstance in the loaded place (see the
    /// C header for the format). Caller owns the returned text.
    pub fn snapshot(self: Environment, allocator: std.mem.Allocator) std.mem.Allocator.Error!SnapshotOutcome {
        const fn_ptr = self.bridge.vt.env_snapshot orelse
            return .{ .err = .{ .status = .unsupported_lang, .message = try allocator.dupe(u8, "engine does not export pfws_env_snapshot") } };
        var out_error: ?[*:0]const u8 = null;
        var out_json: ?[*:0]u8 = null;
        const st = fn_ptr(self.handle, &out_json, &out_error);
        if (st != .ok) {
            return .{ .err = .{ .status = st, .message = try self.takeError(allocator, out_error) } };
        }
        if (out_error) |e| self.bridge.vt.free_string(e);
        defer if (out_json) |j| self.bridge.vt.free_string(j);
        const text = if (out_json) |j| std.mem.span(j) else "";
        return .{ .ok = try allocator.dupe(u8, text) };
    }

    /// Drive one part to an absolute CFrame (client-authoritative
    /// character streaming). Not-found = stale guid, safe to ignore.
    pub fn setPart(self: Environment, part: PartTransform, allocator: std.mem.Allocator) std.mem.Allocator.Error!PlaceOutcome {
        const fn_ptr = self.bridge.vt.env_set_part orelse
            return .{ .err = .{ .status = .unsupported_lang, .message = try allocator.dupe(u8, "engine does not export pfws_env_set_part") } };
        const path_z = try allocator.alloc(u8, part.path.len + 1);
        defer allocator.free(path_z);
        @memcpy(path_z[0..part.path.len], part.path);
        path_z[part.path.len] = 0;
        var out_error: ?[*:0]const u8 = null;
        const st = fn_ptr(self.handle, path_z[0..part.path.len :0], &part.cf, &out_error);
        if (st != .ok) {
            return .{ .err = .{ .status = st, .message = try self.takeError(allocator, out_error) } };
        }
        if (out_error) |e| self.bridge.vt.free_string(e);
        return .{ .ok = {} };
    }
};

test "abi version constant matches header" {
    try std.testing.expectEqual(@as(u32, 1), ABI_VERSION);
}

// M5: layout parity with include/polyform_webservice.h on 64-bit targets
// (all pointers/size_t are 8 bytes). @compileError (not assert) is used so
// parity is enforced in every build mode, including ReleaseFast. If any of
// these fire, the Zig mirror types have drifted from the C ABI and
// cross-language calls will corrupt memory.
comptime {
    if (@sizeOf(Value) != 32) @compileError("abi drift: Value size");
    if (@offsetOf(Value, "vtype") != 0) @compileError("abi drift: Value.vtype");
    if (@offsetOf(Value, "text") != 8) @compileError("abi drift: Value.text");
    if (@offsetOf(Value, "items") != 16) @compileError("abi drift: Value.items");
    if (@offsetOf(Value, "count") != 24) @compileError("abi drift: Value.count");

    if (@sizeOf(StringList) != 16) @compileError("abi drift: StringList size");
    if (@offsetOf(StringList, "items") != 0) @compileError("abi drift: StringList.items");
    if (@offsetOf(StringList, "count") != 8) @compileError("abi drift: StringList.count");

    if (@sizeOf(EvalRequest) != 40) @compileError("abi drift: EvalRequest size");
    if (@offsetOf(EvalRequest, "language") != 0) @compileError("abi drift: EvalRequest.language");
    if (@offsetOf(EvalRequest, "source") != 8) @compileError("abi drift: EvalRequest.source");
    if (@offsetOf(EvalRequest, "chunk_name") != 16) @compileError("abi drift: EvalRequest.chunk_name");
    if (@offsetOf(EvalRequest, "args") != 24) @compileError("abi drift: EvalRequest.args");

    if (@sizeOf(LogMessage) != 24) @compileError("abi drift: LogMessage size");
    if (@offsetOf(LogMessage, "level") != 0) @compileError("abi drift: LogMessage.level");
    if (@offsetOf(LogMessage, "time") != 8) @compileError("abi drift: LogMessage.time");
    if (@offsetOf(LogMessage, "text") != 16) @compileError("abi drift: LogMessage.text");

    if (@sizeOf(Options) != 24) @compileError("abi drift: Options size");
    if (@offsetOf(Options, "abi_version") != 0) @compileError("abi drift: Options.abi_version");
    if (@offsetOf(Options, "reserved") != 4) @compileError("abi drift: Options.reserved");
    if (@offsetOf(Options, "user_data") != 8) @compileError("abi drift: Options.user_data");
    if (@offsetOf(Options, "log_sink") != 16) @compileError("abi drift: Options.log_sink");
}
