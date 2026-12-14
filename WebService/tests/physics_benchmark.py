#!/usr/bin/env python3
"""Physics throughput benchmark for the Box3D engine adapter.

Runs representative scenes through the engine C ABI (pfws_env_*) and reports
per-frame wall time while the physics is actually moving. A 60 FPS budget is
16.6 ms per frame; the renderer needs part of it, so watch p95 rather than
the mean.

Usage (from the repository root, after building pfws_engine):
    python3 WebService/tests/physics_benchmark.py [libpfws_engine.so]
    python3 WebService/tests/physics_benchmark.py --place "/path/to/place.rbxl"

The engine uses every logical CPU by default. BOX3D_WORKERS=N caps workers per
world (0 or unset = all cores, max 32) for comparison or shared hosts.
"""

import argparse
import ctypes
import json
import math
import statistics
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_LIBRARY = ROOT / "build" / "libpfws_engine.so"
FRAME_MS = 1000.0 / 60.0


class Options(ctypes.Structure):
    _fields_ = [
        ("abi_version", ctypes.c_uint32),
        ("reserved", ctypes.c_uint32),
        ("user_data", ctypes.c_void_p),
        ("log_sink", ctypes.c_void_p),
    ]


class Value(ctypes.Structure):
    pass


Value._fields_ = [
    ("type", ctypes.c_int),
    ("text", ctypes.c_char_p),
    ("items", ctypes.POINTER(Value)),
    ("count", ctypes.c_size_t),
]


class EvalRequest(ctypes.Structure):
    _fields_ = [
        ("language", ctypes.c_int),
        ("source", ctypes.c_char_p),
        ("chunk_name", ctypes.c_char_p),
        ("arg_items", ctypes.POINTER(ctypes.c_char_p)),
        ("arg_count", ctypes.c_size_t),
    ]


def load_library(path):
    lib = ctypes.CDLL(str(path))
    lib.pfws_engine_create.argtypes = [
        ctypes.POINTER(Options),
        ctypes.POINTER(ctypes.c_void_p),
        ctypes.POINTER(ctypes.c_char_p),
    ]
    lib.pfws_env_create.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_char_p)]
    lib.pfws_env_load_place.argtypes = [
        ctypes.c_void_p,
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_char_p),
    ]
    lib.pfws_env_step.argtypes = [
        ctypes.c_void_p,
        ctypes.c_double,
        ctypes.POINTER(ctypes.c_double),
        ctypes.POINTER(ctypes.c_char_p),
    ]
    lib.pfws_env_snapshot.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.POINTER(ctypes.c_char_p),
    ]
    lib.pfws_env_eval.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(EvalRequest),
        ctypes.POINTER(ctypes.POINTER(Value)),
        ctypes.POINTER(ctypes.c_size_t),
        ctypes.POINTER(ctypes.c_char_p),
    ]
    lib.pfws_free_string.argtypes = [ctypes.c_char_p]
    lib.pfws_free_values.argtypes = [ctypes.POINTER(Value), ctypes.c_size_t]
    lib.pfws_env_destroy.argtypes = [ctypes.c_void_p]
    lib.pfws_engine_destroy.argtypes = [ctypes.c_void_p]
    return lib


class Environment:
    def __init__(self, lib):
        self.lib = lib
        self.error = ctypes.c_char_p()
        options = Options(1, 0, None, None)
        self.engine = ctypes.c_void_p()
        self._check(lib.pfws_engine_create(ctypes.byref(options), ctypes.byref(self.engine), ctypes.byref(self.error)))
        self.env = ctypes.c_void_p()
        self._check(lib.pfws_env_create(self.engine, ctypes.byref(self.env), ctypes.byref(self.error)))
        place = b'<roblox version="4"></roblox>'
        self._check(lib.pfws_env_load_place(self.env, place, len(place), ctypes.byref(self.error)))

    def load_place(self, path):
        data = Path(path).read_bytes()
        self._check(self.lib.pfws_env_load_place(self.env, data, len(data), ctypes.byref(self.error)))

    def close(self):
        self.lib.pfws_env_destroy(self.env)
        self.lib.pfws_engine_destroy(self.engine)

    def _check(self, status, detail=""):
        if status != 0:
            message = self.error.value.decode() if self.error.value else "error %d" % status
            raise RuntimeError(message + (" " + detail if detail else ""))

    def eval(self, source):
        request = EvalRequest(0, source.encode(), b"benchmark", None, 0)
        values = ctypes.POINTER(Value)()
        count = ctypes.c_size_t()
        self._check(
            self.lib.pfws_env_eval(
                self.env, ctypes.byref(request), ctypes.byref(values), ctypes.byref(count), ctypes.byref(self.error)
            )
        )
        result = [values[i].text.decode() if values[i].text else None for i in range(count.value)]
        if count.value:
            self.lib.pfws_free_values(values, count.value)
        return result

    def step(self):
        simulated = ctypes.c_double()
        self._check(self.lib.pfws_env_step(self.env, 1.0 / 60.0, ctypes.byref(simulated), ctypes.byref(self.error)))
        return simulated.value

    def snapshot(self):
        document = ctypes.c_char_p()
        self._check(self.lib.pfws_env_snapshot(self.env, ctypes.byref(document), ctypes.byref(self.error)))
        parsed = json.loads(document.value.decode())
        self.lib.pfws_free_string(document)
        return parsed


BASE = (
    'local base = Instance.new("Part"); base.Name = "Base"; '
    "base.Size = Vector3.new(1024, 4, 1024); base.Position = Vector3.new(0, -2, 0); "
    "base.Anchored = true; base.Parent = workspace\n"
)

SCENES = {
    "rest4000": BASE
    + """for i = 0, 3999 do
    local b = Instance.new("Part"); b.Name = "B"..i; b.Size = Vector3.new(4, 4, 4)
    b.Position = Vector3.new((i % 20 - 9.5) * 4.02, 2 + (math.floor(i / 20) % 10) * 4.005, (math.floor(i / 200) - 9.5) * 4.02)
    b.Parent = workspace
end""",
    "drop1500": BASE
    + """for i = 0, 1499 do
    local b = Instance.new("Part"); b.Name = "B"..i; b.Size = Vector3.new(4, 4, 4)
    b.Position = Vector3.new((i % 15 - 7) * 5, 20 + (math.floor(i / 15) % 10) * 5, (math.floor(i / 150) - 4.5) * 5)
    b.Parent = workspace
end""",
    "weld2500fall": """local m = Instance.new("Model"); m.Name = "Rig"; m.Parent = workspace
local parts = {}
for i = 0, 2499 do
    local b = Instance.new("Part"); b.Name = "B"..i; b.Size = Vector3.new(4, 1, 4)
    b.Position = Vector3.new((i % 50 - 24.5) * 4, 10000 + (math.floor(i / 50) % 10), (math.floor(i / 250) - 4.5) * 4)
    b.Parent = m; parts[#parts + 1] = b
    if #parts > 1 then
        local w = Instance.new("Weld"); w.Part0 = parts[#parts - 1]; w.Part1 = b; w.Parent = parts[#parts - 1]
    end
end""",
    "towers2000": BASE
    + """for r = 0, 199 do
    local prev = nil
    for i = 0, 9 do
        local b = Instance.new("Part"); b.Name = "R"..r.."_"..i; b.Size = Vector3.new(4, 1, 4)
        b.Position = Vector3.new((r % 20 - 10) * 12, 30 + (r - i) * 3, (math.floor(r / 20) - 5) * 12)
        b.Parent = workspace
        if prev then
            local w = Instance.new("Weld"); w.Part0 = prev; w.Part1 = b; w.Parent = prev
        end
        prev = b
    end
end""",
    "mixed1000": BASE
    + """local m = Instance.new("Model"); m.Name = "Rig"; m.Parent = workspace
local parts = {}
for i = 0, 499 do
    local b = Instance.new("Part"); b.Name = "W"..i; b.Size = Vector3.new(4, 1, 4)
    b.Position = Vector3.new((i % 25 - 12) * 4, 50 + (math.floor(i / 25) % 10), (math.floor(i / 250) - 0.5) * 4)
    b.Parent = m; parts[#parts + 1] = b
    if #parts > 1 then
        local w = Instance.new("Weld"); w.Part0 = parts[#parts - 1]; w.Part1 = b; w.Parent = parts[#parts - 1]
    end
end
for i = 0, 499 do
    local b = Instance.new("Part"); b.Name = "F"..i; b.Size = Vector3.new(4, 4, 4)
    b.Position = Vector3.new((i % 10 - 4.5) * 6 + 30, 60 + (math.floor(i / 10) % 10) * 6, (math.floor(i / 100) - 2) * 6)
    b.Parent = workspace
end""",
}


def measure(lib, name, scene, settle, frames):
    env = Environment(lib)
    try:
        env.eval(scene)
        for _ in range(settle):
            env.step()
        samples = []
        for _ in range(frames):
            start = time.perf_counter()
            env.step()
            samples.append((time.perf_counter() - start) * 1000.0)
        document = env.snapshot()
    finally:
        env.close()

    samples.sort()
    p50 = samples[len(samples) // 2]
    p95 = samples[int(len(samples) * 0.95)]
    state = document["physics"]
    nan = sum(
        1 for part in document["parts"] for coordinate in part["cf"][:3] if not math.isfinite(coordinate)
    )
    print(
        "%-12s p50 %6.2f  p95 %6.2f  max %6.2f  mean %6.2f ms | parts %4d awakeC %3d sleepC %3d "
        "awakeP %4d sleepP %4d staticP %4d workers %d contacts %5d NaN %d"
        % (
            name,
            p50,
            p95,
            samples[-1],
            statistics.mean(samples),
            len(document["parts"]),
            state["awakeCompounds"],
            state["sleepingCompounds"],
            state["awakeParts"],
            state["sleepingParts"],
            state["staticParts"],
            state["workerCount"],
            state["contactCount"],
            nan,
        )
    )
    return p95


def measure_place(lib, path, settle, frames):
    env = Environment(lib)
    try:
        env.load_place(path)
        for _ in range(settle):
            env.step()
        samples = []
        for _ in range(frames):
            start = time.perf_counter()
            env.step()
            samples.append((time.perf_counter() - start) * 1000.0)
        document = env.snapshot()
    finally:
        env.close()

    samples.sort()
    p50 = samples[len(samples) // 2]
    p95 = samples[int(len(samples) * 0.95)]
    state = document["physics"]
    nan = sum(
        1 for part in document["parts"] for coordinate in part["cf"][:3] if not math.isfinite(coordinate)
    )
    print(
        "%-12s p50 %6.2f  p95 %6.2f  max %6.2f  mean %6.2f ms | parts %4d joints %5d compounds %4d "
        "awakeC %3d sleepC %3d awakeP %4d sleepP %4d staticP %4d workers %d contacts %5d NaN %d"
        % (
            Path(path).stem[:12],
            p50,
            p95,
            samples[-1],
            statistics.mean(samples),
            len(document["parts"]),
            state["rbxJoints"],
            state["compounds"],
            state["awakeCompounds"],
            state["sleepingCompounds"],
            state["awakeParts"],
            state["sleepingParts"],
            state["staticParts"],
            state["workerCount"],
            state["contactCount"],
            nan,
        )
    )
    return p95


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", nargs="?", default=str(DEFAULT_LIBRARY))
    parser.add_argument("--place", help="benchmark a .rbxl place instead of the synthetic scenes")
    parser.add_argument("--settle", type=int, default=1, help="frames simulated before sampling (default 1)")
    parser.add_argument("--frames", type=int, default=600, help="measured frames (default 600)")
    args = parser.parse_args()

    library = Path(args.library)
    if not library.exists():
        raise SystemExit("missing %s (build the pfws_engine target first)" % library)
    lib = load_library(library)
    print("per-frame physics cost at 60 FPS (budget %.2f ms)" % FRAME_MS)
    if args.place:
        p95 = measure_place(lib, args.place, args.settle, args.frames)
        if p95 > FRAME_MS:
            print("  note: p95 exceeds one 60 FPS frame; renderer budget not included")
        return

    print("settle then measure")
    # settle: frames simulated before sampling, frames: measured frames.
    for name, settle, frames in (
        ("rest4000", 180, 120),
        ("drop1500", 1, 120),
        ("weld2500fall", 1, 120),
        ("towers2000", 1, 180),
        ("mixed1000", 1, 180),
    ):
        p95 = measure(lib, name, SCENES[name], settle, frames)
        if p95 > FRAME_MS:
            print("  note: p95 exceeds one 60 FPS frame; renderer budget not included")


if __name__ == "__main__":
    main()
