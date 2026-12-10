const std = @import("std");

pub fn build(b: *std.Build) void {
    const target = b.standardTargetOptions(.{});
    const optimize = b.standardOptimizeOption(.{});

    // OpenRBX's CMake passes the dotted engine version and the engine
    // library name so the executable reports the same version as the old
    // C++ WebService and can find its companion .so/.dll at startup.
    const options = b.addOptions();
    options.addOption([]const u8, "service_version", b.option([]const u8, "service-version", "version reported by the service") orelse "1.0.0");
    options.addOption([]const u8, "engine_name", b.option([]const u8, "engine-name", "default engine library base name") orelse "pfws_engine");

    const mod = b.addModule("polyform_server", .{
        .root_source_file = b.path("src/root.zig"),
        .target = target,
    });

    const exe = b.addExecutable(.{
        .name = "polyform_server",
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/main.zig"),
            .target = target,
            .optimize = optimize,
            .imports = &.{
                .{ .name = "polyform_server", .module = mod },
            },
            // Link libc so that std.DynLib uses the system dlopen (with full
            // relocation support) for dedicated `--engine` loading. The
            // pure-Zig ELF loader used in no-libc binaries cannot relocate a
            // stateful engine .so.
            .link_libc = true,
        }),
    });
    exe.root_module.addOptions("build_options", options);
    b.installArtifact(exe);

    // Built-in mock engine as a shared library, so dedicated mode
    // (--mode dedicated --engine <path>) can be exercised and tested
    // without a C++ engine.
    const mock_lib = b.addLibrary(.{
        .linkage = .dynamic,
        .name = "pfws_mock_engine",
        .root_module = b.createModule(.{
            .root_source_file = b.path("src/engine_lib.zig"),
            .target = target,
            .optimize = optimize,
        }),
    });
    b.installArtifact(mock_lib);

    b.installFile("include/polyform_webservice.h", "include/polyform_webservice.h");

    const run_step = b.step("run", "Run the app");
    const run_cmd = b.addRunArtifact(exe);
    run_cmd.step.dependOn(b.getInstallStep());
    run_step.dependOn(&run_cmd.step);
    run_cmd.addPassthruArgs();

    const mod_tests = b.addTest(.{ .root_module = mod });
    const run_mod_tests = b.addRunArtifact(mod_tests);

    const exe_tests = b.addTest(.{ .root_module = exe.root_module });
    const run_exe_tests = b.addRunArtifact(exe_tests);

    const test_step = b.step("test", "Run tests");
    test_step.dependOn(&run_mod_tests.step);
    test_step.dependOn(&run_exe_tests.step);
}
