//! Built-in mock engine: a reference implementation of the C ABI in
//! `include/polyform_webservice.h`, written in Zig with `export fn`.
//!
//! This lets the service build, run and test with no C++ engine present.
//! Evaluation is deterministic and intentionally small:
//!
//!   - `return <number>`            (Lua 5.1 double semantics, normalised)
//!   - `return "<string>"` / `'...'` (with \\ \" \' \n \t \r escapes)
//!   - `return true` / `false` / `nil`
//!   - `return <a> <op> <b>`        single binary `+ - * /` on numbers
//!   - `return <v1>, <v2>, ...`     multiple values (comma separated)
//!   - `return { ... }`             flat tables of the above (nesting <= 16)
//!   - `print(...)`                 joins args with TAB, feeds the log buffer
//!   - empty script / bare `return` evaluates to zero values
//!   - anything else -> PFWS_ERR_EVAL with a useful message
//!
//! Log timestamps come from a deterministic logical clock (1ms per logged
//! line), so tests are repeatable.  A real engine would use wall time.

const std = @import("std");
const abi = @import("../abi.zig");

const page = std.heap.page_allocator;

const ENGINE_MAGIC: u32 = 0x50465753; // "PFWS"
const ENV_MAGIC: u32 = 0x50464e56; // "PFNV"
const MAX_SCRIPT_LEN: usize = 1 << 20;
const MAX_VALUES: usize = 64;
const MAX_TABLE_ITEMS: usize = 1024;
const MAX_TABLE_DEPTH: u32 = 16;
/// Maximum outer paren layers stripped iteratively (C2: a 200 KB nested
/// `((((...))))` script must fail fast, not recurse into a stack overflow).
const MAX_PAREN_DEPTH: usize = 512;
/// Hard cap on buffered log messages (matches the original's ~1000-line
/// stdout buffer); oldest entries are dropped first.
const MAX_LOG_MESSAGES: usize = 1000;

const EngineState = struct {
    magic: u32,
    id: u64,
};

const EnvState = struct {
    magic: u32,
    id: u64,
    engine_id: u64,
    place_xml: ?[:0]u8 = null,
    loaded: bool = false,
    sim_time: f64 = 0,
};

const LogEntry = struct {
    level: abi.LogLevel,
    time: f64,
    text: [:0]u8,
};

var lock: abi.SpinLock = .{};
var logs: std.ArrayListUnmanaged(LogEntry) = .empty;
var log_seq: std.atomic.Value(u64) = std.atomic.Value(u64).init(0);
var id_seq: std.atomic.Value(u64) = std.atomic.Value(u64).init(1);
var stat_allocs: std.atomic.Value(u64) = std.atomic.Value(u64).init(0);
var stat_frees: std.atomic.Value(u64) = std.atomic.Value(u64).init(0);

/// Allocation counters for tests: every engine allocation must be paired
/// with a free (via the `pfws_free_*` family or engine destroy).
pub const Stats = struct {
    allocated: u64,
    freed: u64,
};

pub fn stats() Stats {
    return .{
        .allocated = stat_allocs.load(.acquire),
        .freed = stat_frees.load(.acquire),
    };
}

fn trackAlloc() void {
    _ = stat_allocs.fetchAdd(1, .monotonic);
}

fn trackFree() void {
    _ = stat_frees.fetchAdd(1, .monotonic);
}

fn dupStringZ(text: []const u8) std.mem.Allocator.Error![*:0]u8 {
    const buf = try page.alloc(u8, text.len + 1);
    @memcpy(buf[0..text.len], text);
    buf[text.len] = 0;
    trackAlloc();
    const slice: [:0]u8 = buf[0..text.len :0];
    return slice;
}

fn freeTrackedString(s: [*:0]const u8) void {
    const len = std.mem.span(s).len;
    const mut: [*:0]u8 = @constCast(s);
    page.free(mut[0 .. len + 1]);
    trackFree();
}

fn allocValues(n: usize) std.mem.Allocator.Error![]abi.Value {
    const out = try page.alloc(abi.Value, n);
    trackAlloc();
    return out;
}

fn freeValuesTracked(values: []abi.Value) void {
    page.free(values);
    trackFree();
}

// ---------------------------------------------------------------------------
// script parsing
// ---------------------------------------------------------------------------

const ParseError = error{ EvalFailed, OutOfMemory };

const Parser = struct {
    depth: u32 = 0,

    fn fail(self: *Parser) ParseError {
        _ = self;
        return error.EvalFailed;
    }
};

fn isSpace(c: u8) bool {
    return c == ' ' or c == '\t' or c == '\r' or c == '\n' or c == '\x0b' or c == '\x0c';
}

fn trim(s: []const u8) []const u8 {
    return std.mem.trim(u8, s, " \t\r\n\x0b\x0c");
}

/// Split on `delimiter` at nesting depth 0, respecting quotes, escapes and
/// `()[]{}` nesting. Returns slices into `s`.
fn splitTopLevel(alloc: std.mem.Allocator, s: []const u8, delimiter: u8) std.mem.Allocator.Error![][]const u8 {
    var parts: std.ArrayListUnmanaged([]const u8) = .empty;
    var depth: usize = 0;
    var quote: u8 = 0;
    var start: usize = 0;
    var i: usize = 0;
    while (i < s.len) : (i += 1) {
        const c = s[i];
        if (quote != 0) {
            if (c == '\\') {
                i += 1; // skip escaped char
                continue;
            }
            if (c == quote) quote = 0;
            continue;
        }
        switch (c) {
            '\'', '"' => quote = c,
            '(', '[', '{' => depth += 1,
            ')', ']', '}' => depth -|= 1,
            else => {
                if (c == delimiter and depth == 0) {
                    try parts.append(alloc, s[start..i]);
                    start = i + 1;
                }
            },
        }
    }
    try parts.append(alloc, s[start..]);
    return parts.toOwnedSlice(alloc);
}

/// Format a double the way Lua 5.1 `print` would: integral values print
/// without a decimal point.
fn formatNumber(alloc: std.mem.Allocator, v: f64) std.mem.Allocator.Error![]u8 {
    if (std.math.isNan(v)) return alloc.dupe(u8, "nan");
    if (std.math.isInf(v)) {
        if (v < 0) return alloc.dupe(u8, "-inf");
        return alloc.dupe(u8, "inf");
    }
    if (v == @trunc(v) and v >= -9007199254740992.0 and v <= 9007199254740992.0) {
        return std.fmt.allocPrint(alloc, "{d}", .{@as(i64, @intFromFloat(v))});
    }
    return std.fmt.allocPrint(alloc, "{d}", .{v});
}

fn parseStringLiteral(s: []const u8) ?struct { inner: []const u8, quote: u8 } {
    if (s.len < 2) return null;
    const q = s[0];
    if (q != '"' and q != '\'') return null;
    if (s[s.len - 1] != q) return null;
    // Verify the closing quote is not escaped.
    var backslashes: usize = 0;
    var i = s.len - 2;
    while (true) : (i -= 1) {
        if (s[i] != '\\') break;
        backslashes += 1;
        if (i == 0) break;
    }
    if (backslashes % 2 == 1) return null;
    return .{ .inner = s[1 .. s.len - 1], .quote = q };
}

fn unescape(alloc: std.mem.Allocator, inner: []const u8) std.mem.Allocator.Error![]u8 {
    var out: std.ArrayListUnmanaged(u8) = .empty;
    var i: usize = 0;
    while (i < inner.len) : (i += 1) {
        const c = inner[i];
        if (c != '\\') {
            try out.append(alloc, c);
            continue;
        }
        i += 1;
        if (i >= inner.len) break;
        switch (inner[i]) {
            'n' => try out.append(alloc, '\n'),
            't' => try out.append(alloc, '\t'),
            'r' => try out.append(alloc, '\r'),
            '\\' => try out.append(alloc, '\\'),
            '"' => try out.append(alloc, '"'),
            '\'' => try out.append(alloc, '\''),
            '0' => try out.append(alloc, 0),
            else => |e| try out.append(alloc, e), // keep unknown escapes literally
        }
    }
    return out.toOwnedSlice(alloc);
}

/// Parse one scalar-or-table expression into an engine-owned C value.
fn parseValue(parser: *Parser, expr: []const u8) ParseError!abi.Value {
    const t = try stripOuterParens(expr);
    if (t.len == 0) return parser.fail();

    if (std.mem.eql(u8, t, "nil")) {
        return abi.Value{ .vtype = .nil, .text = null, .items = null, .count = 0 };
    }
    if (std.mem.eql(u8, t, "true") or std.mem.eql(u8, t, "false")) {
        const z = dupStringZ(t) catch return error.OutOfMemory;
        return abi.Value{ .vtype = .boolean, .text = z, .items = null, .count = 0 };
    }
    if (parseStringLiteral(t)) |lit| {
        const raw = unescape(page, lit.inner) catch return error.OutOfMemory;
        defer page.free(raw);
        const z = dupStringZ(raw) catch return error.OutOfMemory;
        return abi.Value{ .vtype = .string, .text = z, .items = null, .count = 0 };
    }
    if (t[0] == '{') {
        return parseTable(parser, t);
    }
    if (findOperator(t)) |op| {
        const left = trim(t[0..op.pos]);
        const right = trim(t[op.pos + 1 ..]);
        const a = std.fmt.parseFloat(f64, left) catch return parser.fail();
        const b = std.fmt.parseFloat(f64, right) catch return parser.fail();
        const r = switch (op.op) {
            '+' => a + b,
            '-' => a - b,
            '*' => a * b,
            '/' => a / b,
            else => unreachable,
        };
        const text = formatNumber(page, r) catch return error.OutOfMemory;
        defer page.free(text);
        const z = dupStringZ(text) catch return error.OutOfMemory;
        return abi.Value{ .vtype = .number, .text = z, .items = null, .count = 0 };
    }
    // Bare number literal (normalised like Lua would print it).
    if (std.fmt.parseFloat(f64, t)) |v| {
        const text = formatNumber(page, v) catch return error.OutOfMemory;
        defer page.free(text);
        const z = dupStringZ(text) catch return error.OutOfMemory;
        return abi.Value{ .vtype = .number, .text = z, .items = null, .count = 0 };
    } else |_| {}
    return parser.fail();
}

// Engine-owned allocations (dupStringZ, allocValues, engine/env structs,
// take_logs arrays) are tracked so tests can assert allocation balance.
// Everything else uses plain untracked page allocations.

/// Parse one call argument. Arguments arrive as text; when the text is not
/// a Lua literal (e.g. a bare word), keep it as a plain string instead of
/// failing — real engines receive call arguments as strings.
fn parseArgValue(parser: *Parser, text: []const u8) ParseError!abi.Value {
    return parseValue(parser, text) catch |err| {
        if (err != error.EvalFailed) return err;
        const z = dupStringZ(text) catch return error.OutOfMemory;
        return abi.Value{ .vtype = .string, .text = z, .items = null, .count = 0 };
    };
}

const Operator = struct { op: u8, pos: usize };

/// Strip balanced outer parentheses iteratively (no recursion).
/// Returns EvalFailed when nesting exceeds MAX_PAREN_DEPTH.
fn stripOuterParens(s: []const u8) ParseError![]const u8 {
    var t = trim(s);
    var stripped: usize = 0;
    while (t.len >= 2 and t[0] == '(' and t[t.len - 1] == ')') {
        if (!parenWrapsAll(t)) break;
        t = trim(t[1 .. t.len - 1]);
        stripped += 1;
        if (stripped > MAX_PAREN_DEPTH) return error.EvalFailed;
    }
    return t;
}

/// True when the first '(' matches the final ')' (quote-aware, one pass).
fn parenWrapsAll(t: []const u8) bool {
    var depth: usize = 0;
    var quote: u8 = 0;
    var i: usize = 0;
    while (i < t.len) : (i += 1) {
        const c = t[i];
        if (quote != 0) {
            if (c == '\\') i += 1;
            if (c == quote) quote = 0;
            continue;
        }
        switch (c) {
            '\'', '"' => quote = c,
            '(' => depth += 1,
            ')' => {
                if (depth == 0) return false;
                depth -= 1;
                if (depth == 0 and i != t.len - 1) return false;
            },
            else => {},
        }
    }
    return depth == 0;
}

/// Find the first top-level arithmetic operator, skipping a leading sign and
/// exponent signs (`1e-3`).
fn findOperator(s: []const u8) ?Operator {
    var quote: u8 = 0;
    var depth: usize = 0;
    var i: usize = 0;
    while (i < s.len) : (i += 1) {
        const c = s[i];
        if (quote != 0) {
            if (c == '\\') i += 1;
            if (c == quote) quote = 0;
            continue;
        }
        switch (c) {
            '\'', '"' => quote = c,
            '(', '[', '{' => depth += 1,
            ')', ']', '}' => depth -|= 1,
            '+', '*', '/' => {
                if (depth == 0 and i != 0) return .{ .op = c, .pos = i };
            },
            '-' => {
                if (depth == 0 and i != 0 and s[i - 1] != 'e' and s[i - 1] != 'E') {
                    // A '-' right after another operator is a sign, not an op.
                    const prev = s[i - 1];
                    if (prev != '+' and prev != '-' and prev != '*' and prev != '/' and prev != '(') {
                        return .{ .op = c, .pos = i };
                    }
                }
            },
            else => {},
        }
    }
    return null;
}

fn parseTable(parser: *Parser, t: []const u8) ParseError!abi.Value {
    if (parser.depth >= MAX_TABLE_DEPTH) return parser.fail();
    if (t[t.len - 1] != '}') return parser.fail();
    const inner = trim(t[1 .. t.len - 1]);
    if (inner.len == 0) {
        return abi.Value{ .vtype = .table, .text = null, .items = null, .count = 0 };
    }
    if (hasTopLevelChar(inner, '=')) return parser.fail();
    const parts = splitTopLevel(page, inner, ',') catch return error.OutOfMemory;
    defer page.free(parts);
    if (parts.len > MAX_TABLE_ITEMS) return parser.fail();
    const items = allocValues(parts.len) catch return error.OutOfMemory;
    parser.depth += 1;
    var done: usize = 0;
    errdefer {
        freeValueItems(items[0..done]);
        freeValuesTracked(items);
        parser.depth -= 1;
    }
    for (parts) |part| {
        items[done] = try parseValue(parser, part);
        done += 1;
    }
    parser.depth -= 1;
    return abi.Value{ .vtype = .table, .text = null, .items = items.ptr, .count = items.len };
}

fn hasTopLevelChar(s: []const u8, want: u8) bool {
    var quote: u8 = 0;
    var depth: usize = 0;
    var i: usize = 0;
    while (i < s.len) : (i += 1) {
        const c = s[i];
        if (quote != 0) {
            if (c == '\\') i += 1;
            if (c == quote) quote = 0;
            continue;
        }
        switch (c) {
            '\'', '"' => quote = c,
            '(', '[', '{' => depth += 1,
            ')', ']', '}' => depth -|= 1,
            else => {
                if (c == want and depth == 0) return true;
            },
        }
    }
    return false;
}

fn freeValueItems(items: []abi.Value) void {
    for (items) |*v| {
        if (v.text) |t| freeTrackedString(t);
        if (v.vtype == .table and v.count > 0) {
            // The C ABI types children as const (the engine never mutates
            // them); freeing needs mutable access.
            const slice = @constCast(v.items.?[0..v.count]);
            freeValueItems(slice);
            freeValuesTracked(slice);
        }
    }
}

fn freeOneValue(v: *const abi.Value) void {
    if (v.text) |t| freeTrackedString(t);
    if (v.vtype == .table and v.count > 0) {
        const slice = @constCast(v.items.?[0..v.count]);
        freeValueItems(slice);
        freeValuesTracked(slice);
    }
}

/// Display text for print(): strings print bare, tables as "table".
fn printDisplay(v: *const abi.Value) []const u8 {
    return switch (v.vtype) {
        .nil => "nil",
        .table => "table",
        else => std.mem.span(v.text.?),
    };
}

fn pushLog(level: abi.LogLevel, text: []const u8) std.mem.Allocator.Error!void {
    const owned = try dupStringZ(text);
    const seq = log_seq.fetchAdd(1, .monotonic);
    const entry = LogEntry{
        .level = level,
        .time = @as(f64, @floatFromInt(seq)) * 0.001,
        .text = std.mem.span(owned),
    };
    lock.lock();
    defer lock.unlock();
    if (logs.items.len >= MAX_LOG_MESSAGES) {
        const dropped = logs.orderedRemove(0);
        freeTrackedString(dropped.text);
    }
    try logs.append(page, entry);
}

/// Evaluate one script. Returns engine-owned values; appends to the log for
/// print(). On EvalFailed the caller formats the stored detail itself.
/// `arg_items`/`arg_count` carry the ABI `args` (Lua vararg `...` source).
fn doEval(
    source: []const u8,
    chunk: []const u8,
    arg_items: ?[*]const [*:0]const u8,
    arg_count: usize,
) ParseError![]abi.Value {
    _ = chunk;
    var parser = Parser{};
    const t = trim(source);
    if (t.len == 0) {
        const out = allocValues(0) catch return error.OutOfMemory;
        return out;
    }
    if (t.len > MAX_SCRIPT_LEN) return parser.fail();

    // print(...) / print
    if (std.mem.eql(u8, t, "print")) {
        pushLog(.output, "") catch return error.OutOfMemory;
        const out = allocValues(0) catch return error.OutOfMemory;
        return out;
    }
    if (t.len > 5 and std.mem.startsWith(u8, t, "print") and (t[5] == '(' or isSpace(t[5]))) {
        var rest = trim(t[5..]);
        if (rest.len < 2 or rest[0] != '(' or rest[rest.len - 1] != ')') {
            return parser.fail();
        }
        rest = trim(rest[1 .. rest.len - 1]);
        var joined: std.ArrayListUnmanaged(u8) = .empty;
        defer page.free(joined.items);
        if (rest.len > 0) {
            const parts = splitTopLevel(page, rest, ',') catch return error.OutOfMemory;
            defer page.free(parts);
            var first = true;
            for (parts) |part| {
                if (std.mem.eql(u8, trim(part), "...")) {
                    // Splice every call argument, Lua `print(...)` style.
                    if (arg_items) |arr| {
                        for (arr[0..arg_count]) |z| {
                            const v = parseArgValue(&parser, std.mem.span(z)) catch return error.EvalFailed;
                            defer freeOneValue(&v);
                            if (!first) try joined.appendSlice(page, "\t");
                            first = false;
                            try joined.appendSlice(page, printDisplay(&v));
                        }
                    }
                    continue;
                }
                const v = parseValue(&parser, part) catch return error.EvalFailed;
                defer freeOneValue(&v);
                if (!first) try joined.appendSlice(page, "\t");
                first = false;
                try joined.appendSlice(page, printDisplay(&v));
            }
        }
        pushLog(.output, joined.items) catch return error.OutOfMemory;
        const out = allocValues(0) catch return error.OutOfMemory;
        return out;
    }

    // return ...
    if (std.mem.eql(u8, t, "return")) {
        const out = allocValues(0) catch return error.OutOfMemory;
        return out;
    }
    if (t.len > 6 and std.mem.startsWith(u8, t, "return") and isSpace(t[6])) {
        const rest = trim(t[6..]);
        if (rest.len == 0) {
            const out = allocValues(0) catch return error.OutOfMemory;
            return out;
        }
        if (std.mem.eql(u8, rest, "...")) {
            // Echo every call argument as its own value.
            const n = if (arg_items != null) @min(arg_count, MAX_VALUES) else 0;
            const out = allocValues(n) catch return error.OutOfMemory;
            var done: usize = 0;
            errdefer {
                freeValueItems(out[0..done]);
                freeValuesTracked(out);
            }
            if (arg_items) |arr| {
                for (arr[0..n]) |z| {
                    out[done] = parseArgValue(&parser, std.mem.span(z)) catch return error.EvalFailed;
                    done += 1;
                }
            }
            return out;
        }
        const parts = splitTopLevel(page, rest, ',') catch return error.OutOfMemory;
        defer page.free(parts);
        if (parts.len == 0 or parts.len > MAX_VALUES) return parser.fail();
        const out = allocValues(parts.len) catch return error.OutOfMemory;
        var done: usize = 0;
        errdefer {
            freeValueItems(out[0..done]);
            freeValuesTracked(out);
        }
        for (parts) |part| {
            out[done] = try parseValue(&parser, part);
            done += 1;
        }
        return out;
    }

    return parser.fail();
}

// ---------------------------------------------------------------------------
// C ABI
// ---------------------------------------------------------------------------

pub export fn pfws_abi_version() u32 {
    return abi.ABI_VERSION;
}

pub export fn pfws_engine_create(opts: *const abi.Options, out: *?*abi.OpaqueEngine, out_error: *? [*:0]const u8) abi.Status {
    out.* = null;
    if (@intFromPtr(opts) == 0 or @intFromPtr(out) == 0 or @intFromPtr(out_error) == 0) {
        return .invalid_arg;
    }
    if (opts.abi_version != abi.ABI_VERSION) {
        const msg = std.fmt.allocPrint(page, "unsupported abi_version {d} (want {d})", .{ opts.abi_version, abi.ABI_VERSION }) catch {
            out_error.* = null;
            return .invalid_arg;
        };
        const z = dupStringZ(msg) catch {
            page.free(msg);
            out_error.* = null;
            return .invalid_arg;
        };
        page.free(msg);
        out_error.* = z;
        return .invalid_arg;
    }
    const engine = page.create(EngineState) catch {
        out_error.* = null;
        return .internal;
    };
    trackAlloc();
    engine.* = .{ .magic = ENGINE_MAGIC, .id = id_seq.fetchAdd(1, .monotonic) };
    out.* = @ptrCast(engine);
    out_error.* = null;
    return .ok;
}

pub export fn pfws_engine_destroy(engine: *abi.OpaqueEngine) void {
    if (@intFromPtr(engine) == 0) return;
    const state: *EngineState = @ptrCast(@alignCast(engine));
    // Drain any buffered logs so destroy is leak-free.
    lock.lock();
    const drained = logs.toOwnedSlice(page) catch &.{};
    lock.unlock();
    for (drained) |entry| freeTrackedString(entry.text);
    if (drained.len > 0) {
        // Backing array is untracked internal memory; only entry texts count.
        page.free(drained);
    }
    page.destroy(state);
    trackFree();
}

pub export fn pfws_env_create(engine: *abi.OpaqueEngine, out: *?*abi.OpaqueEnv, out_error: *? [*:0]const u8) abi.Status {
    out.* = null;
    if (@intFromPtr(engine) == 0 or @intFromPtr(out) == 0 or @intFromPtr(out_error) == 0) {
        return .invalid_arg;
    }
    const estate: *EngineState = @ptrCast(@alignCast(engine));
    if (estate.magic != ENGINE_MAGIC) {
        out_error.* = dupStringZ("invalid engine handle") catch null;
        return .invalid_arg;
    }
    const env = page.create(EnvState) catch {
        out_error.* = null;
        return .internal;
    };
    trackAlloc();
    env.* = .{ .magic = ENV_MAGIC, .id = id_seq.fetchAdd(1, .monotonic), .engine_id = estate.id };
    out.* = @ptrCast(env);
    out_error.* = null;
    return .ok;
}

pub export fn pfws_env_destroy(env: *abi.OpaqueEnv) void {
    if (@intFromPtr(env) == 0) return;
    const state: *EnvState = @ptrCast(@alignCast(env));
    if (state.place_xml) |old| {
        page.free(old[0 .. old.len + 1]);
        trackFree();
    }
    page.destroy(state);
    trackFree();
}


pub export fn pfws_env_load_place(env: *abi.OpaqueEnv, xml: [*:0]const u8, len: usize, out_error: *? [*:0]const u8) abi.Status {
    if (@intFromPtr(env) == 0 or @intFromPtr(xml) == 0 or @intFromPtr(out_error) == 0) return .invalid_arg;
    const state: *EnvState = @ptrCast(@alignCast(env));
    if (state.magic != ENV_MAGIC) {
        out_error.* = dupStringZ("invalid environment handle") catch null;
        return .invalid_arg;
    }
    if (len == 0) {
        out_error.* = dupStringZ("missing place xml") catch null;
        return .invalid_arg;
    }
    if (state.place_xml) |old| {
        page.free(old[0 .. old.len + 1]);
        trackFree();
    }
    const copy = dupStringZ(xml[0..len]) catch {
        out_error.* = null;
        return .internal;
    };
    state.place_xml = copy[0..len :0];
    state.loaded = true;
    state.sim_time = 0;
    out_error.* = null;
    return .ok;
}

pub export fn pfws_env_step(env: *abi.OpaqueEnv, dt: f64, out_time: *f64, out_error: *? [*:0]const u8) abi.Status {
    if (@intFromPtr(env) == 0 or @intFromPtr(out_time) == 0 or @intFromPtr(out_error) == 0) return .invalid_arg;
    const state: *EnvState = @ptrCast(@alignCast(env));
    if (state.magic != ENV_MAGIC) {
        out_error.* = dupStringZ("invalid environment handle") catch null;
        return .invalid_arg;
    }
    if (!state.loaded) {
        out_error.* = dupStringZ("environment has no loaded place (call pfws_env_load_place first)") catch null;
        return .not_found;
    }
    if (!(dt >= 0) or dt > 1) {
        out_error.* = dupStringZ("dt out of range [0, 1]") catch null;
        return .invalid_arg;
    }
    state.sim_time += dt;
    out_time.* = state.sim_time;
    out_error.* = null;
    return .ok;
}

pub export fn pfws_env_snapshot(env: *abi.OpaqueEnv, out_json: *? [*:0]u8, out_error: *? [*:0]const u8) abi.Status {
    if (@intFromPtr(env) == 0 or @intFromPtr(out_json) == 0 or @intFromPtr(out_error) == 0) return .invalid_arg;
    out_json.* = null;
    const state: *EnvState = @ptrCast(@alignCast(env));
    if (state.magic != ENV_MAGIC) {
        out_error.* = dupStringZ("invalid environment handle") catch null;
        return .invalid_arg;
    }
    if (!state.loaded) {
        out_error.* = dupStringZ("environment has no loaded place (call pfws_env_load_place first)") catch null;
        return .not_found;
    }
    const y = -4.9 * state.sim_time * state.sim_time;
    const text = std.fmt.allocPrint(page, "{{\"time\":{d},\"parts\":[{{\"path\":\"Workspace#0/Part#0\",\"parentPath\":\"Workspace#0\",\"name\":\"Part\",\"class\":\"Part\",\"cf\":[{d},0,0,1,0,0,0,1,0,0,0,1],\"size\":[4,1.2,2],\"anchored\":false,\"color\":[1,0,0]}}]}}", .{ state.sim_time, y }) catch {
        out_error.* = null;
        return .internal;
    };
    defer page.free(text);
    out_json.* = dupStringZ(text) catch {
        out_error.* = null;
        return .internal;
    };
    out_error.* = null;
    return .ok;
}
pub export fn pfws_env_set_part(env: *abi.OpaqueEnv, path: [*:0]const u8, cf12: *const [12]f64, out_error: *? [*:0]const u8) abi.Status {
    if (@intFromPtr(env) == 0 or @intFromPtr(path) == 0 or @intFromPtr(cf12) == 0 or @intFromPtr(out_error) == 0) return .invalid_arg;
    const state: *EnvState = @ptrCast(@alignCast(env));
    if (state.magic != ENV_MAGIC) {
        out_error.* = dupStringZ("invalid environment handle") catch null;
        return .invalid_arg;
    }
    if (!state.loaded) {
        out_error.* = dupStringZ("environment has no loaded place (call pfws_env_load_place first)") catch null;
        return .not_found;
    }
    _ = std.mem.span(path);
    out_error.* = null;
    return .ok;
}

pub export fn pfws_env_eval(
    env: *abi.OpaqueEnv,
    req: *const abi.EvalRequest,
    out_values: *?[*]abi.Value,
    out_count: *usize,
    out_error: *? [*:0]const u8,
) abi.Status {
    out_values.* = null;
    out_count.* = 0;
    if (@intFromPtr(env) == 0 or @intFromPtr(req) == 0 or
        @intFromPtr(out_values) == 0 or @intFromPtr(out_count) == 0 or @intFromPtr(out_error) == 0)
    {
        return .invalid_arg;
    }
    const state: *EnvState = @ptrCast(@alignCast(env));
    if (state.magic != ENV_MAGIC) {
        out_error.* = dupStringZ("invalid environment handle") catch null;
        return .invalid_arg;
    }
    if (req.language != .lua) {
        const name: []const u8 = if (req.language == .scheme) "scheme" else "unknown";
        const msg = std.fmt.allocPrint(page, "language '{s}' is not supported by this engine", .{name}) catch {
            out_error.* = null;
            return .unsupported_lang;
        };
        const z = dupStringZ(msg) catch {
            page.free(msg);
            out_error.* = null;
            return .unsupported_lang;
        };
        page.free(msg);
        out_error.* = z;
        return .unsupported_lang;
    }
    const source = std.mem.span(req.source);
    const chunk = std.mem.span(req.chunk_name);
    const values = doEval(source, chunk, req.args.items, req.args.count) catch |err| {
        out_error.* = makeEvalError(source, chunk) catch null;
        return if (err == error.OutOfMemory) abi.Status.internal else abi.Status.eval;
    };
    out_values.* = if (values.len > 0) values.ptr else null;
    // Transfer ownership of the array itself to the caller: it was allocated
    // with allocValues (tracked). The caller frees it with pfws_free_values.
    // (Zero-length arrays still own an allocation; keep the pointer so free
    // stays balanced.)
    if (values.len == 0) {
        freeValuesTracked(values);
        out_values.* = null;
    }
    out_count.* = values.len;
    out_error.* = null;
    return .ok;
}

/// Short human description of why evaluation failed (no allocation).
fn describeEvalFailure(source: []const u8) []const u8 {
    const t = trim(source);
    if (t.len == 0) return "empty script";
    if (std.mem.startsWith(u8, t, "return")) return "unsupported return expression";
    if (std.mem.startsWith(u8, t, "print")) return "unsupported print arguments";
    return "only 'return ...' and 'print(...)' scripts are supported";
}

/// Build an engine-owned error message: "<chunk>: <detail> in '<snippet>'".
fn makeEvalError(source: []const u8, chunk: []const u8) std.mem.Allocator.Error![*:0]const u8 {
    const t = trim(source);
    const snip = if (t.len > 64) t[0..64] else t;
    const cname: []const u8 = if (chunk.len > 0) chunk else "chunk";
    const msg = try std.fmt.allocPrint(page, "{s}: {s} in '{s}'", .{ cname, describeEvalFailure(source), snip });
    defer page.free(msg);
    return dupStringZ(msg);
}

pub export fn pfws_engine_take_logs(
    engine: *abi.OpaqueEngine,
    max: usize,
    out: *?[*]abi.LogMessage,
    out_count: *usize,
) abi.Status {
    if (@intFromPtr(engine) == 0 or @intFromPtr(out) == 0 or @intFromPtr(out_count) == 0) {
        return .invalid_arg;
    }
    out.* = null;
    out_count.* = 0;
    const estate: *EngineState = @ptrCast(@alignCast(engine));
    if (estate.magic != ENGINE_MAGIC) return .invalid_arg;
    lock.lock();
    const n = @min(max, logs.items.len);
    var result: []abi.LogMessage = &.{};
    if (n > 0) {
        result = page.alloc(abi.LogMessage, n) catch {
            lock.unlock();
            return .internal;
        };
        trackAlloc();
        for (logs.items[0..n], 0..) |entry, i| {
            result[i] = .{ .level = entry.level, .time = entry.time, .text = entry.text };
        }
        std.mem.copyForwards(LogEntry, logs.items[0..], logs.items[n..]);
        logs.items.len -= n;
    }
    lock.unlock();
    if (n > 0) {
        out.* = result.ptr;
        out_count.* = n;
    }
    return .ok;
}

pub export fn pfws_free_string(s: [*:0]const u8) void {
    if (@intFromPtr(s) == 0) return;
    freeTrackedString(s);
}

pub export fn pfws_free_values(values: ?[*]abi.Value, count: usize) void {
    const ptr = values orelse return;
    if (count == 0) {
        // Zero-length arrays were not retained by the caller (see
        // pfws_env_eval); nothing to free.
        return;
    }
    const slice = ptr[0..count];
    freeValueItems(slice);
    freeValuesTracked(slice);
}

pub export fn pfws_free_logs(msgs: ?[*]abi.LogMessage, count: usize) void {
    const ptr = msgs orelse return;
    if (count == 0) return;
    const slice = ptr[0..count];
    for (slice) |*m| {
        freeTrackedString(m.text);
    }
    page.free(slice);
    trackFree();
}

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

const testing = std.testing;

fn testBridge() !abi.Bridge {
    return try abi.Bridge.initMock();
}

fn evalOnce(bridge: *const abi.Bridge, source: [:0]const u8) !abi.EvalOutcome {
    var env = try bridge.createEnv();
    defer env.deinit();
    return try env.eval(.{ .source = source }, testing.allocator);
}

fn evalArgs(bridge: *const abi.Bridge, source: [:0]const u8, args: []const [:0]const u8) !abi.EvalOutcome {
    var env = try bridge.createEnv();
    defer env.deinit();
    return try env.eval(.{ .source = source, .args = args }, testing.allocator);
}

test "mock: parens nesting is iterative, not recursive" {
    var br = try testBridge();
    defer br.deinit();
    try drainLogs(&br);

    var r = try evalOnce(&br, "return ((1 + 2))");
    defer r.deinit(testing.allocator);
    try testing.expect(r == .ok);
    try testing.expectEqualStrings("3", r.ok[0].text.?);

    var bad = try evalOnce(&br, "return ((1 + 2)");
    defer bad.deinit(testing.allocator);
    try testing.expect(bad == .err);

    // C2: 100k nested parens must fail fast with an eval error, not crash.
    var script: std.ArrayListUnmanaged(u8) = .empty;
    defer script.deinit(testing.allocator);
    try script.appendNTimes(testing.allocator, '(', 100_000);
    try script.appendSlice(testing.allocator, "42");
    try script.appendNTimes(testing.allocator, ')', 100_000);
    try script.append(testing.allocator, 0);
    const src: [:0]const u8 = script.items[0 .. script.items.len - 1 :0];
    var deep = try evalOnce(&br, src);
    defer deep.deinit(testing.allocator);
    try testing.expect(deep == .err);
    try testing.expectEqual(abi.Status.eval, deep.err.status);
}

test "mock: vararg echo carries args end to end" {
    var br = try testBridge();
    defer br.deinit();
    try drainLogs(&br);

    const args: []const [:0]const u8 = &.{ "1", "\"two\"", "true", "bare-word" };
    var r = try evalArgs(&br, "return ...", args);
    defer r.deinit(testing.allocator);
    try testing.expect(r == .ok);
    try testing.expectEqual(@as(usize, 4), r.ok.len);
    try testing.expectEqualStrings("1", r.ok[0].text.?);
    try testing.expectEqualStrings("two", r.ok[1].text.?);
    try testing.expectEqualStrings("true", r.ok[2].text.?);
    // Bare words are not Lua literals; they arrive as plain strings.
    try testing.expectEqual(abi.ValueType.string, r.ok[3].vtype);
    try testing.expectEqualStrings("bare-word", r.ok[3].text.?);

    var p = try evalArgs(&br, "print(\"got:\", ...)", args);
    defer p.deinit(testing.allocator);
    try testing.expect(p == .ok);

    const got = try br.takeLogs(10, testing.allocator);
    defer abi.OwnedLog.deinitSlice(got, testing.allocator);
    try testing.expectEqual(@as(usize, 1), got.len);
    try testing.expectEqualStrings("got:\t1\ttwo\ttrue\tbare-word", got[0].text);
}

test "mock: log buffer capped at 1000, oldest dropped" {
    var br = try testBridge();
    defer br.deinit();
    try drainLogs(&br);

    var i: usize = 0;
    while (i < 1005) : (i += 1) {
        var buf: [32]u8 = undefined;
        const printed = try std.fmt.bufPrint(&buf, "print(\"m{d}\")", .{i});
        buf[printed.len] = 0;
        const src: [:0]const u8 = buf[0..printed.len :0];
        var r = try evalOnce(&br, src);
        defer r.deinit(testing.allocator);
        try testing.expect(r == .ok);
    }

    const got = try br.takeLogs(2000, testing.allocator);
    defer abi.OwnedLog.deinitSlice(got, testing.allocator);
    try testing.expectEqual(@as(usize, 1000), got.len);
    // Oldest five were dropped; the first survivor is m5.
    try testing.expectEqualStrings("m5", got[0].text);
    try testing.expectEqualStrings("m1004", got[999].text);

    const empty = try br.takeLogs(2000, testing.allocator);
    defer abi.OwnedLog.deinitSlice(empty, testing.allocator);
    try testing.expectEqual(@as(usize, 0), empty.len);
}

fn drainLogs(bridge: *const abi.Bridge) !void {
    const logs_out = try bridge.takeLogs(1 << 20, testing.allocator);
    abi.OwnedLog.deinitSlice(logs_out, testing.allocator);
}

test "mock: version negotiation" {
    const b = try testBridge();
    var br = b;
    defer br.deinit();
    try testing.expectEqualStrings("mock", br.backend_name);

    // Wrong ABI version is rejected honestly.
    var engine: ?*abi.OpaqueEngine = null;
    var out_error: ?[*:0]const u8 = null;
    var bad = abi.Options{ .abi_version = 0xdead };
    const st = abi.pfws_engine_create(&bad, &engine, &out_error);
    try testing.expectEqual(abi.Status.invalid_arg, st);
    try testing.expect(engine == null);
    try testing.expect(out_error != null);
    abi.pfws_free_string(out_error.?);
}

test "mock: return number / string / bool / nil" {
    var br = try testBridge();
    defer br.deinit();
    try drainLogs(&br);

    var r = try evalOnce(&br, "return 42");
    defer r.deinit(testing.allocator);
    try testing.expect(r == .ok);
    try testing.expectEqual(@as(usize, 1), r.ok.len);
    try testing.expectEqual(abi.ValueType.number, r.ok[0].vtype);
    try testing.expectEqualStrings("42", r.ok[0].text.?);

    var r2 = try evalOnce(&br, "return \"hi\"");
    defer r2.deinit(testing.allocator);
    try testing.expectEqualStrings("hi", r2.ok[0].text.?);
    try testing.expectEqual(abi.ValueType.string, r2.ok[0].vtype);

    var r3 = try evalOnce(&br, "return true");
    defer r3.deinit(testing.allocator);
    try testing.expectEqual(abi.ValueType.boolean, r3.ok[0].vtype);

    var r4 = try evalOnce(&br, "return nil");
    defer r4.deinit(testing.allocator);
    try testing.expectEqual(abi.ValueType.nil, r4.ok[0].vtype);
    try testing.expect(r4.ok[0].text == null);
}

test "mock: arithmetic" {
    var br = try testBridge();
    defer br.deinit();
    try drainLogs(&br);

    var r = try evalOnce(&br, "return 1 + 2");
    defer r.deinit(testing.allocator);
    try testing.expectEqualStrings("3", r.ok[0].text.?);

    var r2 = try evalOnce(&br, "return 7 * 6");
    defer r2.deinit(testing.allocator);
    try testing.expectEqualStrings("42", r2.ok[0].text.?);

    var r3 = try evalOnce(&br, "return 1 / 2");
    defer r3.deinit(testing.allocator);
    try testing.expectEqualStrings("0.5", r3.ok[0].text.?);

    var r4 = try evalOnce(&br, "return 10 - 4");
    defer r4.deinit(testing.allocator);
    try testing.expectEqualStrings("6", r4.ok[0].text.?);
}

test "mock: print feeds logs" {
    var br = try testBridge();
    defer br.deinit();
    try drainLogs(&br);

    var r = try evalOnce(&br, "print(\"hello\", 1 + 2)");
    defer r.deinit(testing.allocator);
    try testing.expect(r == .ok);
    try testing.expectEqual(@as(usize, 0), r.ok.len);

    const got = try br.takeLogs(10, testing.allocator);
    defer abi.OwnedLog.deinitSlice(got, testing.allocator);
    try testing.expectEqual(@as(usize, 1), got.len);
    try testing.expectEqualStrings("hello\t3", got[0].text);
    try testing.expectEqual(abi.LogLevel.output, got[0].level);

    // Drained: second take is empty.
    const got2 = try br.takeLogs(10, testing.allocator);
    defer abi.OwnedLog.deinitSlice(got2, testing.allocator);
    try testing.expectEqual(@as(usize, 0), got2.len);
}

test "mock: tables and tuples" {
    var br = try testBridge();
    defer br.deinit();
    try drainLogs(&br);

    var r = try evalOnce(&br, "return {1, \"two\", true}");
    defer r.deinit(testing.allocator);
    try testing.expectEqual(abi.ValueType.table, r.ok[0].vtype);
    try testing.expectEqual(@as(usize, 3), r.ok[0].items.len);
    try testing.expectEqualStrings("1", r.ok[0].items[0].text.?);
    try testing.expectEqualStrings("two", r.ok[0].items[1].text.?);

    var r2 = try evalOnce(&br, "return 1, \"a\"");
    defer r2.deinit(testing.allocator);
    try testing.expectEqual(@as(usize, 2), r2.ok.len);
}

test "mock: unknown scripts fail with useful message" {
    var br = try testBridge();
    defer br.deinit();
    try drainLogs(&br);

    var r = try evalOnce(&br, "os.execute(\"rm -rf /\")");
    defer r.deinit(testing.allocator);
    try testing.expect(r == .err);
    try testing.expectEqual(abi.Status.eval, r.err.status);
    try testing.expect(r.err.message.len > 10);
    try testing.expect(std.mem.indexOf(u8, r.err.message, "return") != null);
}

test "mock: scheme rejected with message" {
    var br = try testBridge();
    defer br.deinit();
    var env = try br.createEnv();
    defer env.deinit();
    var r = try env.eval(.{ .language = .scheme, .source = "(+ 1 2)" }, testing.allocator);
    defer r.deinit(testing.allocator);
    try testing.expect(r == .err);
    try testing.expectEqual(abi.Status.unsupported_lang, r.err.status);
}

test "mock: allocations stay balanced" {
    const before = stats();
    {
        var br = try testBridge();
        defer br.deinit();
        try drainLogs(&br);
        var r = try evalOnce(&br, "return {1, 2, 3}");
        defer r.deinit(testing.allocator);
        var r2 = try evalOnce(&br, "print(\"x\")");
        defer r2.deinit(testing.allocator);
        try drainLogs(&br);
        var r3 = try evalOnce(&br, "bogus script here");
        defer r3.deinit(testing.allocator);
    }
    const after = stats();
    try testing.expectEqual(after.allocated - before.allocated, after.freed - before.freed);
}
