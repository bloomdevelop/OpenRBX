//! Pluggable evaluator registry.
//!
//! `lua` delegates to the engine ABI. `scheme` is a custom-interpreter hook:
//! the wire format (language tag + source + args) is ready, but no
//! interpreter is plugged in yet, so it returns a clear
//! `PFWS_ERR_UNSUPPORTED_LANG`-style failure instead of pretending.

const std = @import("std");
const abi = @import("../abi.zig");

pub const Language = enum {
    lua,
    scheme,

    pub fn fromName(s: []const u8) ?Language {
        if (std.ascii.eqlIgnoreCase(s, "lua")) return .lua;
        if (std.ascii.eqlIgnoreCase(s, "scheme")) return .scheme;
        return null;
    }

    pub fn abiLanguage(self: Language) abi.Language {
        return switch (self) {
            .lua => .lua,
            .scheme => .scheme,
        };
    }
};

pub const scheme_placeholder =
    "scheme evaluator not implemented: plug a custom interpreter into eval.zig " ++
    "(see README) — the language tag and wire format are ready";

/// Evaluate `source` without a job (used by POST /api/eval and the SOAP
/// `Execute`-style paths that need a language switch). A scratch engine
/// environment is created and destroyed around the call.
pub fn evaluate(
    bridge: *const abi.Bridge,
    language: Language,
    source: [:0]const u8,
    args: []const [:0]const u8,
    allocator: std.mem.Allocator,
) std.mem.Allocator.Error!abi.EvalOutcome {
    switch (language) {
        .lua => {
            var env = bridge.createEnv() catch return abi.EvalOutcome{
                .err = .{
                    .status = .internal,
                    .message = try allocator.dupe(u8, "failed to create evaluation environment"),
                },
            };
            defer env.deinit();
            return env.eval(.{ .language = .lua, .source = source, .args = args }, allocator);
        },
        .scheme => {
            return abi.EvalOutcome{
                .err = .{
                    .status = .unsupported_lang,
                    .message = try allocator.dupe(u8, scheme_placeholder),
                },
            };
        },
    }
}

const testing = std.testing;

test "scheme hook reports unsupported with a clear message" {
    var bridge = try abi.Bridge.initMock();
    defer bridge.deinit();
    var r = try evaluate(&bridge, .scheme, "(+ 1 2)", &.{}, testing.allocator);
    defer r.deinit(testing.allocator);
    try testing.expect(r == .err);
    try testing.expectEqual(abi.Status.unsupported_lang, r.err.status);
    try testing.expect(std.mem.indexOf(u8, r.err.message, "scheme") != null);
}

test "lua passthrough evaluates" {
    var bridge = try abi.Bridge.initMock();
    defer bridge.deinit();
    var r = try evaluate(&bridge, .lua, "return 1 + 2", &.{}, testing.allocator);
    defer r.deinit(testing.allocator);
    try testing.expect(r == .ok);
    try testing.expectEqualStrings("3", r.ok[0].text.?);
}

test "language names parse case-insensitively" {
    try testing.expectEqual(Language.lua, Language.fromName("Lua").?);
    try testing.expectEqual(Language.scheme, Language.fromName("SCHEME").?);
    try testing.expect(Language.fromName("python") == null);
}
