//! polyform-server: SOAP 1.1 + JSON WebService with a pluggable engine ABI.
//!
//! Modes:
//!   integrated (default) — engine ABI resolved in-process (built-in mock).
//!                          `--engine <path>` optionally loads a shared
//!                          library at startup instead of the mock.
//!   dedicated              — load the engine shared library from
//!                          `--engine <path>` at runtime via `std.DynLib`.
//! Both modes share the same Service/job logic; only symbol resolution
//! differs.

const std = @import("std");
const builtin = @import("builtin");
const polyform_server = @import("polyform_server");
const build_options = @import("build_options");

const Bridge = polyform_server.Bridge;
const Service = polyform_server.Service;
const HttpServer = polyform_server.http.Server;

pub const SERVICE_VERSION = build_options.service_version;
/// Base name of the companion engine library (CMake passes pfws_engine).
pub const ENGINE_NAME = build_options.engine_name;
/// Preserve the port used by the C++ WebService it replaces.
pub const DEFAULT_PORT: u16 = 64989;

pub const Mode = enum {
    integrated,
    dedicated,
};

pub const Config = struct {
    mode: Mode = .integrated,
    engine_path: ?[]const u8 = null,
    host: []const u8 = "127.0.0.1",
    port: u16 = DEFAULT_PORT,
    /// Forwarded to the engine via pfws_options.user_data as a NUL-terminated
    /// content folder (the OpenRBX engine uses it as its asset folder).
    content_folder: ?[:0]const u8 = null,
    help: bool = false,
    version: bool = false,
};

pub const ParseError = error{
    UnknownArgument,
    MissingValue,
    BadMode,
    BadPort,
};

pub fn parseArgs(args: []const [:0]const u8) ParseError!Config {
    var cfg = Config{};
    var i: usize = 1;
    while (i < args.len) : (i += 1) {
        const arg: []const u8 = args[i];
        if (std.mem.eql(u8, arg, "--help") or std.mem.eql(u8, arg, "-h")) {
            cfg.help = true;
        } else if (std.mem.eql(u8, arg, "--version") or std.mem.eql(u8, arg, "-V")) {
            cfg.version = true;
        } else if (std.mem.eql(u8, arg, "--mode")) {
            i += 1;
            if (i >= args.len) return error.MissingValue;
            const v: []const u8 = args[i];
            if (std.mem.eql(u8, v, "integrated")) {
                cfg.mode = .integrated;
            } else if (std.mem.eql(u8, v, "dedicated")) {
                cfg.mode = .dedicated;
            } else {
                return error.BadMode;
            }
        } else if (std.mem.eql(u8, arg, "--engine")) {
            i += 1;
            if (i >= args.len) return error.MissingValue;
            cfg.engine_path = args[i];
        } else if (std.mem.eql(u8, arg, "--host")) {
            i += 1;
            if (i >= args.len) return error.MissingValue;
            cfg.host = args[i];
        } else if (std.mem.eql(u8, arg, "--port")) {
            i += 1;
            if (i >= args.len) return error.MissingValue;
            cfg.port = std.fmt.parseInt(u16, args[i], 10) catch return error.BadPort;
        } else if (std.mem.eql(u8, arg, "--content")) {
            i += 1;
            if (i >= args.len) return error.MissingValue;
            cfg.content_folder = args[i];
        } else {
            return error.UnknownArgument;
        }
    }
    return cfg;
}

const usage_text =
    \\usage: polyform_server [options]
    \\
    \\WebService port: SOAP 1.1 + JSON facade with a pluggable engine ABI.
    \\
    \\options:
    \\  --mode integrated|dedicated   symbol resolution (default integrated)
    \\  --engine <path|builtin>       engine shared library (auto-detected next to exe)
    \\  --host <addr>                 bind address (default 127.0.0.1)
    \\  --port <n>                    bind port (default 64989)
    \\  --content <folder>            engine asset/content folder
    \\  --help, -h                    print this help
    \\  --version, -V                 print version
    \\
    \\When --engine is omitted, a companion engine library next to this
    \\executable is loaded automatically; the built-in mock is the fallback.
    \\
    \\examples:
    \\  WebService --port 64989 --content ./content
    \\  polyform_server --mode dedicated --engine ./libpfws_mock_engine.so
    \\
;

fn printStdout(io: std.Io, text: []const u8) void {
    var buf: [4096]u8 = undefined;
    var w: std.Io.File.Writer = .init(.stdout(), io, &buf);
    w.interface.writeAll(text) catch {};
    w.interface.flush() catch {};
}

const have_signals = switch (builtin.os.tag) {
    .linux, .macos, .freebsd, .netbsd, .openbsd, .dragonfly => true,
    else => false,
};

var shutdown_slot: ?*std.atomic.Value(bool) = null;

fn onSignal(_: std.posix.SIG) callconv(.c) void {
    if (shutdown_slot) |flag| {
        // First signal: ask the accept loop to shut down gracefully.
        // Second signal: the loop is stuck somewhere; exit immediately.
        if (flag.swap(true, .seq_cst)) std.process.exit(143);
    }
}

fn installSignalHandlers(shutdown: *std.atomic.Value(bool)) void {
    if (!have_signals) return;
    shutdown_slot = shutdown;
    const act = std.posix.Sigaction{
        .handler = .{ .handler = onSignal },
        .mask = std.posix.sigemptyset(),
        .flags = 0, // no SA_RESTART: blocking syscalls fail with EINTR
    };
    std.posix.sigaction(.INT, &act, null);
    std.posix.sigaction(.TERM, &act, null);
}

/// Look for the engine library sitting next to the executable (where CMake
/// installs it). Returns null when absent, so the built-in mock can be used.
pub fn defaultEnginePath(arena: std.mem.Allocator, io: std.Io, argv0: []const u8) ?[:0]const u8 {
    // Relative paths are resolved against the current directory by both
    // access() and DynLib.open(), so no absolute-path API is needed here.
    const dir = std.fs.path.dirname(argv0) orelse ".";
    const ext: []const u8 = switch (builtin.os.tag) {
        .windows => ".dll",
        .macos => ".dylib",
        else => ".so",
    };
    const prefix: []const u8 = if (builtin.os.tag == .windows) "" else "lib";
    const name = std.fmt.allocPrint(arena, "{s}{s}{s}", .{ prefix, ENGINE_NAME, ext }) catch return null;
    const joined = std.fs.path.join(arena, &.{ dir, name }) catch return null;
    std.Io.Dir.cwd().access(io, joined, .{}) catch return null;
    const z = arena.alloc(u8, joined.len + 1) catch return null;
    @memcpy(z[0..joined.len], joined);
    z[joined.len] = 0;
    return z[0..joined.len :0];
}

pub fn main(init: std.process.Init) !void {
    const gpa = init.gpa;
    const io = init.io;
    const arena = init.arena.allocator();

    const args = try init.minimal.args.toSlice(arena);
    const cfg = parseArgs(args) catch |err| {
        std.debug.print("error: {s}\n{s}", .{ @errorName(err), usage_text });
        std.process.exit(2);
    };
    if (cfg.help) {
        printStdout(io, usage_text);
        return;
    }
    if (cfg.version) {
        var buf: [128]u8 = undefined;
        const text = std.fmt.bufPrint(&buf, "polyform-server {s} (ABI {d})\n", .{ SERVICE_VERSION, polyform_server.abi.ABI_VERSION }) catch "polyform-server\n";
        printStdout(io, text);
        return;
    }

    // Drop-in behaviour: when no engine is named, load the companion engine
    // library installed next to WebService (built by CMake). Fall back to the
    // built-in mock when running the standalone zig build.
    var engine_path = cfg.engine_path;
    if (engine_path == null and cfg.mode == .integrated) {
        engine_path = defaultEnginePath(arena, io, args[0]);
    }
    const use_builtin = engine_path == null or std.mem.eql(u8, engine_path.?, "builtin");
    if (cfg.mode == .dedicated and use_builtin) {
        std.debug.print("error: dedicated mode requires --engine <path to .so>\n", .{});
        std.process.exit(2);
    }
    const user_data: ?*anyopaque = if (cfg.content_folder) |folder| @ptrCast(@constCast(folder.ptr)) else null;

    const bridge_box = gpa.create(Bridge) catch {
        std.debug.print("error: out of memory\n", .{});
        std.process.exit(1);
    };
    if (use_builtin) {
        bridge_box.* = Bridge.initMockWithUserData(user_data) catch {
            std.debug.print("error: failed to create built-in engine\n", .{});
            std.process.exit(1);
        };
    } else {
        bridge_box.* = Bridge.initDynamicWithUserData(engine_path.?, user_data) catch |err| {
            std.debug.print("error: failed to load engine '{s}': {s}\n", .{ engine_path.?, @errorName(err) });
            std.process.exit(1);
        };
    }
    errdefer {
        bridge_box.deinit();
        gpa.destroy(bridge_box);
    }

    var svc = Service.init(gpa, io, bridge_box, SERVICE_VERSION) catch {
        std.debug.print("error: out of memory\n", .{});
        std.process.exit(1);
    };
    defer svc.deinit();

    const addr = std.Io.net.IpAddress.resolve(io, cfg.host, cfg.port) catch |err| {
        std.debug.print("error: cannot resolve '{s}:{d}': {s}\n", .{ cfg.host, cfg.port, @errorName(err) });
        std.process.exit(1);
    };

    var shutdown = std.atomic.Value(bool).init(false);
    installSignalHandlers(&shutdown);

    var srv = HttpServer{
        .svc = &svc,
        .io = io,
        .gpa = gpa,
        .shutdown = &shutdown,
    };
    std.debug.print("polyform-server {s} listening on {s}:{d} ({s}, engine {s})\n", .{
        SERVICE_VERSION, cfg.host, cfg.port, @tagName(cfg.mode), svc.bridge.backend_name,
    });
    srv.run(addr) catch |err| {
        std.debug.print("error: server failed: {s}\n", .{@errorName(err)});
        std.process.exit(1);
    };
    std.debug.print("shutdown complete\n", .{});
}

test "parseArgs defaults" {
    const argv: []const [:0]const u8 = &.{"prog"};
    const cfg = try parseArgs(argv);
    try std.testing.expectEqual(DEFAULT_PORT, cfg.port);
    try std.testing.expectEqualStrings("127.0.0.1", cfg.host);
    try std.testing.expect(cfg.mode == .integrated);
    try std.testing.expect(!cfg.help and !cfg.version);
}

test "parseArgs flags" {
    const argv: []const [:0]const u8 = &.{ "prog", "--mode", "dedicated", "--engine", "./lib.so", "--host", "0.0.0.0", "--port", "1234", "--content", "./content" };
    const cfg = try parseArgs(argv);
    try std.testing.expect(cfg.mode == .dedicated);
    try std.testing.expectEqualStrings("./lib.so", cfg.engine_path.?);
    try std.testing.expectEqualStrings("0.0.0.0", cfg.host);
    try std.testing.expectEqual(@as(u16, 1234), cfg.port);
    try std.testing.expectEqualStrings("./content", cfg.content_folder.?);
}

test "parseArgs errors" {
    const bad_mode: []const [:0]const u8 = &.{ "prog", "--mode", "remote" };
    try std.testing.expectError(error.BadMode, parseArgs(bad_mode));
    const bad_port: []const [:0]const u8 = &.{ "prog", "--port", "abc" };
    try std.testing.expectError(error.BadPort, parseArgs(bad_port));
    const unknown: []const [:0]const u8 = &.{ "prog", "--frobnicate" };
    try std.testing.expectError(error.UnknownArgument, parseArgs(unknown));
    const missing: []const [:0]const u8 = &.{ "prog", "--port" };
    try std.testing.expectError(error.MissingValue, parseArgs(missing));
}
