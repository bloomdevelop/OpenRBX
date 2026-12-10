//! Public library API for polyform-server.
//!
//! Importing this module also links the built-in mock engine into the
//! process, so the `integrated` backend works with no extra setup.

const std = @import("std");

pub const abi = @import("abi.zig");
pub const mock = @import("engine/mock.zig");
pub const value = @import("webservice/value.zig");
pub const jobs = @import("webservice/jobs.zig");
pub const eval = @import("webservice/eval.zig");
pub const service = @import("webservice/service.zig");
pub const http = @import("webservice/http.zig");

pub const Bridge = abi.Bridge;
pub const Service = service.Service;
pub const JobRegistry = jobs.JobRegistry;
pub const OwnedValue = abi.OwnedValue;
pub const OwnedLog = abi.OwnedLog;
pub const ServiceFault = service.ServiceFault;

test {
    // Reference every module so `zig build test` runs all unit tests,
    // including the ones in files with no public re-exports above.
    std.testing.refAllDecls(@This());
    std.testing.refAllDecls(@import("engine/mock.zig"));
    std.testing.refAllDecls(@import("webservice/value.zig"));
    std.testing.refAllDecls(@import("webservice/jobs.zig"));
    std.testing.refAllDecls(@import("webservice/eval.zig"));
    std.testing.refAllDecls(@import("webservice/service.zig"));
    std.testing.refAllDecls(@import("webservice/http.zig"));
}
