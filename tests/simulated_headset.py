"""Drives the pretend headset in simulated_openxr_runtime.cpp.

Start a Win32 game that has the mod, then point, click and take pictures:

  python tests/simulated_headset.py launch C:/path/to/TmForever.exe
  python tests/simulated_headset.py aim 0.5 0.4          # right hand at 50%, 40% of the UI screen
  python tests/simulated_headset.py click 0.5 0.4 [left]
  python tests/simulated_headset.py away                 # point both hands off the screen
  python tests/simulated_headset.py press menu           # a, b, x, y, menu
  python tests/simulated_headset.py trigger right 1      # hold (1) or release (0)
  python tests/simulated_headset.py shot out.png         # what the left eye sees
  python tests/simulated_headset.py state

Commands can be chained with "+": click 0.5 0.4 + wait 1 + shot out.png
The game window must have keyboard focus, as with real controllers.
"""
import ctypes
import json
import math
import mmap
import os
import pathlib
import struct
import subprocess
import sys
import tempfile
import time
import zlib

VIEW = 1024
BUTTONS = {"a": 0, "b": 1, "x": 2, "y": 3, "menu": 4}
HANDS = {"left": 0, "right": 1}
HAND_POSITIONS = [(-0.2, -0.35, -0.3), (0.2, -0.35, -0.3)]
SCREEN_DISTANCE, SCREEN_WIDTH = 2.0, 1.6
ASPECT = float(os.environ.get("SIM_UI_ASPECT", "0.75"))  # height / width of the game window


class Shared(ctypes.Structure):  # the same layout as Shared in the runtime
    _fields_ = [
        ("frames", ctypes.c_uint32), ("layers", ctypes.c_uint32),
        ("captureRequested", ctypes.c_uint32), ("captureDone", ctypes.c_uint32),
        ("head", ctypes.c_float * 7), ("hands", (ctypes.c_float * 7) * 2),
        ("triggers", ctypes.c_float * 2), ("grips", ctypes.c_float * 2),
        ("sticks", (ctypes.c_float * 2) * 2), ("buttons", ctypes.c_uint32),
        ("handsTracked", ctypes.c_uint32), ("capturePath", ctypes.c_uint16 * 260),
    ]


def aim(shared, hand, x, y):
    """Points a hand at 0..1 screen coordinates; the head stays at the origin."""
    position = HAND_POSITIONS[hand]
    target = ((x - 0.5) * SCREEN_WIDTH, (0.5 - y) * SCREEN_WIDTH * ASPECT, -SCREEN_DISTANCE)
    dx, dy, dz = (t - p for t, p in zip(target, position))
    yaw, pitch = math.atan2(-dx, -dz), math.atan2(dy, math.hypot(dx, dz))
    cy, sy, cp, sp = math.cos(yaw / 2), math.sin(yaw / 2), math.cos(pitch / 2), math.sin(pitch / 2)
    shared.hands[hand][:] = [*position, cy * sp, sy * cp, -sy * sp, cy * cp]


def away(shared, hand):
    shared.hands[hand][:] = [*HAND_POSITIONS[hand], -math.sqrt(0.5), 0, 0, math.sqrt(0.5)]  # at the floor


def shot(shared, path):
    raw = pathlib.Path(tempfile.gettempdir()) / "simulated-headset.bgra"
    raw.unlink(missing_ok=True)
    text = (str(raw) + "\0").encode("utf-16le")
    ctypes.memmove(shared.capturePath, text, len(text))
    shared.captureRequested += 1
    deadline = time.time() + 20
    while shared.captureDone != shared.captureRequested:
        if time.time() > deadline:
            sys.exit("no picture: is the game drawing?")
        time.sleep(0.05)
    data = raw.read_bytes()
    raw.unlink()
    rgb = bytearray(VIEW * VIEW * 3)
    rgb[0::3], rgb[1::3], rgb[2::3] = data[2::4], data[1::4], data[0::4]
    rows = b"".join(b"\0" + rgb[y * VIEW * 3:(y + 1) * VIEW * 3] for y in range(VIEW))
    chunk = lambda kind, body: struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    pathlib.Path(path).write_bytes(
        b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", VIEW, VIEW, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(rows, 3)) + chunk(b"IEND", b""))


def launch(game):
    runtime = pathlib.Path(__file__).resolve().parent.parent / "build" / "simulated_openxr_runtime.dll"
    manifest = runtime.with_suffix(".json")
    manifest.write_text(json.dumps(
        {"file_format_version": "1.0.0", "runtime": {"name": "Simulated", "library_path": str(runtime)}}))
    game = pathlib.Path(game).resolve()
    process = subprocess.Popen([str(game)], cwd=game.parent, env={**os.environ, "XR_RUNTIME_JSON": str(manifest)})
    print("started process", process.pid)


def main():
    commands, current = [], []
    for word in sys.argv[1:]:
        if word == "+":
            commands.append(current)
            current = []
        else:
            current.append(word)
    commands.append(current)
    if commands[0][:1] == ["launch"]:
        return launch(commands[0][1])
    mapping = mmap.mmap(-1, ctypes.sizeof(Shared), "Local\\TMFOXR-simulated-headset")
    shared = Shared.from_buffer(mapping)
    if not shared.frames:
        sys.exit("the simulated headset is not running")
    for name, *args in commands:
        if name in ("aim", "click"):
            hand = HANDS[args[2] if len(args) > 2 else "right"]
            if not shared.handsTracked:
                away(shared, 0), away(shared, 1)
                shared.handsTracked = 1
            aim(shared, hand, float(args[0]), float(args[1]))
            time.sleep(0.3)
            if name == "click":
                shared.triggers[hand] = 1.0
                time.sleep(0.1)
                shared.triggers[hand] = 0.0
                time.sleep(0.2)
        elif name == "away":
            away(shared, 0), away(shared, 1)
            shared.handsTracked = 1
            time.sleep(0.2)
        elif name == "press":
            shared.buttons |= 1 << BUTTONS[args[0]]
            time.sleep(0.12)
            shared.buttons &= ~(1 << BUTTONS[args[0]])
            time.sleep(0.2)
        elif name == "trigger":
            shared.triggers[HANDS[args[0]]] = float(args[1])
            time.sleep(0.1)
        elif name == "wait":
            time.sleep(float(args[0]))
        elif name == "shot":
            shot(shared, args[0])
        elif name == "state":
            point = (ctypes.c_long * 2)()
            ctypes.windll.user32.GetCursorPos(point)
            print(f"frames={shared.frames} layers={shared.layers} cursor={tuple(point)}")
        else:
            sys.exit(f"unknown command {name}")


main()
