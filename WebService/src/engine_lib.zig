//! Shared-library root for the mock engine.
//!
//! `src/engine/mock.zig` cannot be a module root itself (its relative
//! `@import("../abi.zig")` would escape the module directory), so this
//! thin wrapper — rooted in `src/` — is the `.so` entry point. The
//! `export fn` symbols from `engine/mock.zig` are emitted into the
//! shared library.

const mock = @import("engine/mock.zig");

comptime {
    _ = mock;
}
