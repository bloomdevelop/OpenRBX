//! Value conversion and encoding: ABI <-> Zig, JSON, and SOAP XML.
//!
//! The C ABI carries scalars as text; this module renders them for the two
//! HTTP facades and parses incoming SOAP bodies.  Nothing here allocates
//! except where an `Allocator` is explicitly passed.

const std = @import("std");
const abi = @import("../abi.zig");

/// Write a JSON string with escaping.
pub fn writeJsonString(w: *std.Io.Writer, s: []const u8) std.Io.Writer.Error!void {
    try w.writeByte('"');
    for (s) |c| {
        switch (c) {
            '"' => try w.writeAll("\\\""),
            '\\' => try w.writeAll("\\\\"),
            '\n' => try w.writeAll("\\n"),
            '\r' => try w.writeAll("\\r"),
            '\t' => try w.writeAll("\\t"),
            0x08 => try w.writeAll("\\b"),
            0x0C => try w.writeAll("\\f"),
            else => {
                if (c < 0x20) {
                    try w.print("\\u00{x:0>2}", .{c});
                } else {
                    try w.writeByte(c);
                }
            },
        }
    }
    try w.writeByte('"');
}

/// `{"type":"number","text":"3"}` — tables nest via `"items":[...]`.
pub fn writeJsonValue(w: *std.Io.Writer, v: *const abi.OwnedValue) std.Io.Writer.Error!void {
    try w.writeAll("{\"type\":\"");
    try w.writeAll(@tagName(valueKind(v)));
    try w.writeAll("\"");
    switch (v.vtype) {
        .table => {
            try w.writeAll(",\"items\":[");
            for (v.items, 0..) |*item, i| {
                if (i > 0) try w.writeByte(',');
                try writeJsonValue(w, item);
            }
            try w.writeByte(']');
        },
        else => {
            try w.writeAll(",\"text\":");
            try writeJsonString(w, v.text orelse "");
        },
    }
    try w.writeByte('}');
}

fn valueKind(v: *const abi.OwnedValue) abi.ValueType {
    return v.vtype;
}

/// Native JSON rendering for the legacy OpenRBX routes: scalars become JSON
/// scalars (the /api/* facade above uses the typed `{"type","text"}` form).
/// ABI text is canonicalised here: numbers are parsed back to f64, booleans
/// to true/false, strings are JSON-escaped, tables become arrays.
pub fn writeNativeJsonValue(w: *std.Io.Writer, v: *const abi.OwnedValue) std.Io.Writer.Error!void {
    switch (v.vtype) {
        .nil => try w.writeAll("null"),
        .boolean => {
            const text = std.mem.trim(u8, v.text orelse "", " \t\r\n");
            const yes = std.ascii.eqlIgnoreCase(text, "true") or std.mem.eql(u8, text, "1");
            try w.writeAll(if (yes) "true" else "false");
        },
        .number => {
            const text = std.mem.trim(u8, v.text orelse "", " \t\r\n");
            const n = std.fmt.parseFloat(f64, text) catch {
                try writeJsonString(w, text);
                return;
            };
            if (std.math.isFinite(n)) {
                try w.print("{d}", .{n});
            } else {
                try writeJsonString(w, text);
            }
        },
        .string => try writeJsonString(w, v.text orelse ""),
        .table => {
            try w.writeByte('[');
            for (v.items, 0..) |*item, i| {
                if (i > 0) try w.writeByte(',');
                try writeNativeJsonValue(w, item);
            }
            try w.writeByte(']');
        },
    }
}

/// XML-escape text content.
pub fn escapeXml(w: *std.Io.Writer, s: []const u8) std.Io.Writer.Error!void {
    for (s) |c| {
        switch (c) {
            '&' => try w.writeAll("&amp;"),
            '<' => try w.writeAll("&lt;"),
            '>' => try w.writeAll("&gt;"),
            '"' => try w.writeAll("&quot;"),
            '\'' => try w.writeAll("&apos;"),
            else => try w.writeByte(c),
        }
    }
}

/// `<value type="number">3</value>` — tables nest `<item>` children.
pub fn writeXmlValue(w: *std.Io.Writer, v: *const abi.OwnedValue) std.Io.Writer.Error!void {
    try w.print("<value type=\"{s}\">", .{@tagName(v.vtype)});
    switch (v.vtype) {
        .table => {
            for (v.items) |*item| {
                try w.print("<item type=\"{s}\">", .{@tagName(item.vtype)});
                switch (item.vtype) {
                    .table => for (item.items) |*sub| try writeXmlValue(w, sub),
                    else => try escapeXml(w, item.text orelse ""),
                }
                try w.writeAll("</item>");
            }
        },
        else => try escapeXml(w, v.text orelse ""),
    }
    try w.writeAll("</value>");
}

/// True when `s` contains an embedded NUL byte. Such input must be
/// rejected at the HTTP boundary: the C ABI uses NUL-terminated strings,
/// so `std.mem.span` would silently truncate it.
pub fn hasNul(s: []const u8) bool {
    return std.mem.indexOfScalar(u8, s, 0) != null;
}

/// Job ids: `[A-Za-z0-9_.:-]{1,128}`.
pub fn isValidJobId(id: []const u8) bool {    if (id.len == 0 or id.len > 128) return false;
    for (id) |c| {
        const ok = (c >= 'A' and c <= 'Z') or (c >= 'a' and c <= 'z') or
            (c >= '0' and c <= '9') or c == '_' or c == '.' or c == ':' or c == '-';
        if (!ok) return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// minimal SOAP parsing
// ---------------------------------------------------------------------------

pub const SoapParam = struct {
    name: []const u8,
    text: []const u8,
};

pub const SoapCall = struct {
    method: []const u8,
    params: []SoapParam,
    arena: *std.heap.ArenaAllocator,

    pub fn deinit(self: *SoapCall) void {
        const child = self.arena.child_allocator;
        self.arena.deinit();
        child.destroy(self.arena);
    }

    pub fn param(self: *const SoapCall, name: []const u8) ?[]const u8 {
        for (self.params) |p| {
            if (std.mem.eql(u8, p.name, name)) return p.text;
        }
        return null;
    }

    /// All values of a repeated parameter (e.g. `<active>` children).
    pub fn allParams(self: *const SoapCall, alloc: std.mem.Allocator, name: []const u8) ![][]const u8 {
        var out: std.ArrayListUnmanaged([]const u8) = .empty;
        for (self.params) |p| {
            if (std.mem.eql(u8, p.name, name)) try out.append(alloc, p.text);
        }
        return out.toOwnedSlice(alloc);
    }
};

pub const SoapParseError = error{ MalformedSoap, OutOfMemory };

/// Parse a SOAP 1.1 envelope body into method + params.
///
/// Accepts `<soap:Envelope><soap:Body><Method xmlns="urn:Roblox">` with
/// arbitrary namespace prefixes; each child element of the method element
/// becomes one param (namespace prefixes stripped, entities unescaped).
/// Returns slices into a fresh arena owned by the call (call `deinit`).
pub fn parseSoapBody(alloc: std.mem.Allocator, body: []const u8) SoapParseError!SoapCall {
    const arena = alloc.create(std.heap.ArenaAllocator) catch return error.OutOfMemory;
    arena.* = std.heap.ArenaAllocator.init(alloc);
    errdefer {
        arena.deinit();
        alloc.destroy(arena);
    }
    const aa = arena.allocator();

    // Find <Body ...> ... </Body>.
    const body_open = findTagOpen(body, "Body") orelse return error.MalformedSoap;
    const body_close = findTagClose(body, "Body", body_open) orelse return error.MalformedSoap;
    const inner = body[body_open..body_close];

    // First element inside Body is the method.
    const m = skipWsAndComments(inner, 0);
    if (m >= inner.len or inner[m] != '<') return error.MalformedSoap;
    const method_tag = parseTagOpen(inner, m) orelse return error.MalformedSoap;
    const method_name = stripPrefix(method_tag.name);
    if (method_name.len == 0) return error.MalformedSoap;
    // Method element must not be self-closing with content; find its end.
    const method_close = findTagClose(inner, method_tag.name, method_tag.content_start) orelse {
        // Allow self-closing <Method/> (no params).
        if (!method_tag.self_closing) return error.MalformedSoap;
        return SoapCall{
            .method = try aa.dupe(u8, method_name),
            .params = &.{},
            .arena = arena,
        };
    };
    const params_text = inner[method_tag.content_start..method_close];

    var params: std.ArrayListUnmanaged(SoapParam) = .empty;
    var pos = skipWsAndComments(params_text, 0);
    while (pos < params_text.len) {
        if (params_text[pos] != '<') return error.MalformedSoap;
        // Skip comments inside params.
        if (std.mem.startsWith(u8, params_text[pos..], "<!--")) {
            pos = skipComment(params_text, pos);
            pos = skipWsAndComments(params_text, pos);
            continue;
        }
        const tag = parseTagOpen(params_text, pos) orelse return error.MalformedSoap;
        const pname = stripPrefix(tag.name);
        if (pname.len == 0) return error.MalformedSoap;
        const text: []const u8 = if (tag.self_closing) "" else blk: {
            const close = findTagClose(params_text, tag.name, tag.content_start) orelse return error.MalformedSoap;
            const raw = params_text[tag.content_start..close];
            // Nested elements inside a scalar param are not supported.
            if (std.mem.indexOfScalar(u8, raw, '<') != null) return error.MalformedSoap;
            break :blk try unescapeXml(aa, raw);
        };
        try params.append(aa, .{ .name = try aa.dupe(u8, pname), .text = text });
        pos = skipWsAndComments(params_text, if (tag.self_closing) tag.content_start else closeAfter(params_text, tag.name, tag.content_start));
    }

    return SoapCall{
        .method = try aa.dupe(u8, method_name),
        .params = try params.toOwnedSlice(aa),
        .arena = arena,
    };
}

fn closeAfter(s: []const u8, name: []const u8, from: usize) usize {
    const close = findTagClose(s, name, from) orelse return s.len;
    // findTagClose returns the start of the closing tag; skip past it.
    var i = close + 2; // past "</"
    while (i < s.len and s[i] != '>') : (i += 1) {}
    return @min(i + 1, s.len);
}

const TagOpen = struct {
    name: []const u8, // may include namespace prefix
    content_start: usize, // offset just past '>' (or of '/>' end)
    self_closing: bool,
};

fn parseTagOpen(s: []const u8, pos: usize) ?TagOpen {
    // s[pos] == '<'
    var i = pos + 1;
    if (i < s.len and (s[i] == '/' or s[i] == '!' or s[i] == '?')) return null;
    const name_start = i;
    while (i < s.len and !isTagEnd(s[i])) : (i += 1) {}
    if (i >= s.len) return null;
    const name = s[name_start..i];
    // Skip attributes, honouring quotes.
    var quote: u8 = 0;
    while (i < s.len) : (i += 1) {
        const c = s[i];
        if (quote != 0) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' or c == '\'') {
            quote = c;
            continue;
        }
        if (c == '>') {
            return .{ .name = name, .content_start = i + 1, .self_closing = false };
        }
        if (c == '/' and i + 1 < s.len and s[i + 1] == '>') {
            return .{ .name = name, .content_start = i + 2, .self_closing = true };
        }
    }
    return null;
}

fn isTagEnd(c: u8) bool {
    return c == ' ' or c == '\t' or c == '\r' or c == '\n' or c == '/' or c == '>';
}

/// Local name without namespace prefix.
fn stripPrefix(name: []const u8) []const u8 {
    if (std.mem.lastIndexOfScalar(u8, name, ':')) |i| return name[i + 1 ..];
    return name;
}

/// Offset of the `<` starting `<Body ...>` content (just past '>'), or null.
fn findTagOpen(s: []const u8, local: []const u8) ?usize {
    var i: usize = 0;
    while (i < s.len) {
        if (s[i] != '<') {
            i += 1;
            continue;
        }
        if (parseTagOpen(s, i)) |tag| {
            if (!tag.self_closing and std.mem.eql(u8, stripPrefix(tag.name), local)) {
                return tag.content_start;
            }
            i = tag.content_start;
        } else {
            i += 1;
        }
    }
    return null;
}

/// Offset of the `<` starting `</...Body>` at depth 0 relative to `from`.
fn findTagClose(s: []const u8, open_name: []const u8, from: usize) ?usize {
    const local = stripPrefix(open_name);
    var depth: usize = 1;
    var i = from;
    while (i < s.len) {
        if (s[i] != '<') {
            i += 1;
            continue;
        }
        if (std.mem.startsWith(u8, s[i..], "<!--")) {
            i = skipComment(s, i);
            continue;
        }
        if (i + 1 < s.len and s[i + 1] == '/') {
            // Closing tag.
            var j = i + 2;
            const ns = j;
            while (j < s.len and !isTagEnd(s[j])) : (j += 1) {}
            if (std.mem.eql(u8, stripPrefix(s[ns..j]), local)) {
                depth -= 1;
                if (depth == 0) return i;
            }
            i = j;
            continue;
        }
        if (parseTagOpen(s, i)) |tag| {
            if (!tag.self_closing and std.mem.eql(u8, stripPrefix(tag.name), local)) {
                depth += 1;
            }
            i = tag.content_start;
        } else {
            i += 1;
        }
    }
    return null;
}

fn skipComment(s: []const u8, pos: usize) usize {
    // s[pos..] starts with "<!--"
    if (std.mem.indexOf(u8, s[pos..], "-->")) |rel| return pos + rel + 3;
    return s.len;
}

fn skipWsAndComments(s: []const u8, start: usize) usize {
    var i = start;
    while (i < s.len) {
        if (s[i] == ' ' or s[i] == '\t' or s[i] == '\r' or s[i] == '\n') {
            i += 1;
        } else if (std.mem.startsWith(u8, s[i..], "<!--")) {
            i = skipComment(s, i);
        } else break;
    }
    return i;
}

fn unescapeXml(alloc: std.mem.Allocator, s: []const u8) SoapParseError![]u8 {
    if (std.mem.indexOfScalar(u8, s, '&') == null) {
        return alloc.dupe(u8, s) catch return error.OutOfMemory;
    }
    var out: std.ArrayListUnmanaged(u8) = .empty;
    var i: usize = 0;
    while (i < s.len) {
        if (s[i] != '&') {
            try out.append(alloc, s[i]);
            i += 1;
            continue;
        }
        const semi = std.mem.indexOfScalarPos(u8, s, i, ';') orelse return error.MalformedSoap;
        const entity = s[i + 1 .. semi];
        if (std.mem.eql(u8, entity, "amp")) {
            try out.append(alloc, '&');
        } else if (std.mem.eql(u8, entity, "lt")) {
            try out.append(alloc, '<');
        } else if (std.mem.eql(u8, entity, "gt")) {
            try out.append(alloc, '>');
        } else if (std.mem.eql(u8, entity, "quot")) {
            try out.append(alloc, '"');
        } else if (std.mem.eql(u8, entity, "apos")) {
            try out.append(alloc, '\'');
        } else if (std.mem.startsWith(u8, entity, "#")) {
            const num = entity[1..];
            const code: u21 = if (std.mem.startsWith(u8, num, "x") or std.mem.startsWith(u8, num, "X"))
                std.fmt.parseInt(u21, num[1..], 16) catch return error.MalformedSoap
            else
                std.fmt.parseInt(u21, num, 10) catch return error.MalformedSoap;
            var buf: [4]u8 = undefined;
            const len = std.unicode.utf8Encode(code, &buf) catch return error.MalformedSoap;
            try out.appendSlice(alloc, buf[0..len]);
        } else {
            return error.MalformedSoap;
        }
        i = semi + 1;
    }
    return out.toOwnedSlice(alloc) catch return error.OutOfMemory;
}

// ---------------------------------------------------------------------------
// tests
// ---------------------------------------------------------------------------

const testing = std.testing;

test "job id validation" {
    try testing.expect(isValidJobId("job-1.2:three_four"));
    try testing.expect(!isValidJobId(""));
    try testing.expect(!isValidJobId("has space"));
    try testing.expect(!isValidJobId("semi;colon"));
    var too_long: [129]u8 = @splat('a');
    try testing.expect(!isValidJobId(&too_long));
    var max_len: [128]u8 = @splat('a');
    try testing.expect(isValidJobId(&max_len));
}

test "nul detection" {
    try testing.expect(!hasNul("return 1"));
    try testing.expect(!hasNul(""));
    try testing.expect(hasNul("a\x00b"));
}

test "soap: hello world" {
    const body =
        \\<?xml version="1.0"?>
        \\<soap:Envelope xmlns:soap="http://schemas.xmlsoap.org/soap/envelope/">
        \\  <soap:Body><HelloWorld xmlns="urn:Roblox"/></soap:Body>
        \\</soap:Envelope>
    ;
    var call = try parseSoapBody(testing.allocator, body);
    defer call.deinit();
    try testing.expectEqualStrings("HelloWorld", call.method);
    try testing.expectEqual(@as(usize, 0), call.params.len);
}

test "soap: open job with params and entities" {
    const body =
        \\<soap:Envelope xmlns:soap="http://schemas.xmlsoap.org/soap/envelope/"><soap:Body>
        \\<OpenJob xmlns="urn:Roblox"><id>job1</id><script>return 1 &lt; 2</script><timeout>60</timeout></OpenJob>
        \\</soap:Body></soap:Envelope>
    ;
    var call = try parseSoapBody(testing.allocator, body);
    defer call.deinit();
    try testing.expectEqualStrings("OpenJob", call.method);
    try testing.expectEqualStrings("job1", call.param("id").?);
    try testing.expectEqualStrings("return 1 < 2", call.param("script").?);
    try testing.expectEqualStrings("60", call.param("timeout").?);
}

test "soap: repeated params and prefixed method" {
    const body =
        \\<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>
        \\<m:CloseOrphanedJobs xmlns:m="urn:Roblox"><active>a</active><active>b</active></m:CloseOrphanedJobs>
        \\</s:Body></s:Envelope>
    ;
    var call = try parseSoapBody(testing.allocator, body);
    defer call.deinit();
    try testing.expectEqualStrings("CloseOrphanedJobs", call.method);
    const actives = try call.allParams(testing.allocator, "active");
    defer testing.allocator.free(actives);
    try testing.expectEqual(@as(usize, 2), actives.len);
}

test "soap: malformed bodies rejected" {
    try testing.expectError(error.MalformedSoap, parseSoapBody(testing.allocator, "not xml"));
    try testing.expectError(error.MalformedSoap, parseSoapBody(testing.allocator, "<soap:Envelope/>"));
}
