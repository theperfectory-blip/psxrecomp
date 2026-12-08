#!/usr/bin/env python3
"""ab_f6b.py -- A/B determinism check for the F6b runtime optimizations (x86e).

Compares two runs of the SAME debug-tools build (PSX_DEBUG_TOOLS=ON, e.g.
build-diag2) that differ only in the PSX_OPT_F6B environment variable:

  run A: set PSX_OPT_F6B=1   (F6b #1 selective MMIO sync + #5 CRC page index)
  run B: set PSX_OPT_F6B=0   (pre-F6b behavior: full MMIO catch-up + linear CRC scan)

Both runs start from the same savestate (or from boot), receive no input, and
run N guest frames. The tool captures, per guest frame, the runtime's own
`frame_fingerprint` (frame_fingerprint.h): cumulative ordered/unordered hashes
over guest RAM writes, scratchpad writes and device-register writes, plus the
absolute guest cycle count at the frame snapshot. Two runs whose optimization is
guest-invisible produce identical rows; the first differing frame is the first
divergence, and a differing `cyc` alone already means event timing moved.

Usage (both runs must already be running the game on their debug port):

  python -I ab_f6b.py capture --out a.json --port 4370 --slot 5 --frames 600
  python -I ab_f6b.py capture --out b.json --port 4370 --slot 5 --frames 600
  python -I ab_f6b.py compare a.json b.json

`capture` options:
  --out FILE     JSON result to write (required)
  --port N       debug server port (default 4370)
  --slot N       load this savestate slot first (arms fingerprint reset on load)
  --frames N     guest frames to run after the start point (default 600, <=32768)
  --wait SEC     max wall seconds to reach the frame target (default 600)
  --ram          also dump main RAM and store its CRC32 (stronger, slower)

`compare` exit status: 0 identical, 1 divergent, 2 unusable input.

Notes:
  * The runtime needs debug tools for `frame_fingerprint`/`read_ram`; the x86
    release/perfil builds (PSX_DEBUG_TOOLS=OFF) do not expose the debug server,
    so use the x64 debug build for this proof and the perfil build for perf.
  * Start each run with the environment variable set, e.g. in PowerShell:
        $env:PSX_OPT_F6B=1; .\\WE2002_Recompiled.exe ...
  * No input: do not touch the pad. A recorded input runs identically through
    both binaries, but this tool does not replay input; use PSX_RB_SELFCHECK or
    a deterministic no-input scene.
"""

import argparse
import json
import socket
import sys
import time
import zlib

FP_FIELDS = ("cyc", "wr", "pc", "wc", "ws", "mmio", "mc", "sp", "sc", "qc")
FP_KEYS = {
    "cyc": "cyc", "wr": "wr", "pc": "pc", "wc": "wc", "ws": "ws",
    "mmio": "mmio", "mc": "mc", "sp": "sp", "sc": "sc", "qc": "qc",
}


def call(port, cmd, timeout=120):
    s = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    try:
        s.sendall((json.dumps(cmd) + "\n").encode())
        buf = b""
        while not buf.endswith(b"\n"):
            d = s.recv(1 << 20)
            if not d:
                break
            buf += d
    finally:
        s.close()
    return json.loads(buf)


def frame(port):
    r = call(port, {"cmd": "frame", "id": 1}, timeout=20)
    if "frame" not in r:
        sys.exit("el juego no responde (cerrado?): %s" % r)
    return int(r["frame"])


def capture(args):
    try:
        frame(args.port)
    except OSError as e:
        sys.exit("no hay debug server en el puerto %d: %s" % (args.port, e))
    if args.slot is not None:
        call(args.port, {"cmd": "frame_fingerprint", "reset_on_load": 1, "id": 1})
        gen0 = call(args.port, {"cmd": "savestate_status", "id": 1}).get("generation", 0)
        r = call(args.port, {"cmd": "savestate", "op": "load", "slot": args.slot, "id": 1})
        print("carga slot %d: %s" % (args.slot, r))
        t0 = time.time()
        while True:
            st = call(args.port, {"cmd": "savestate_status", "id": 1})
            if st.get("generation", 0) > gen0 and not st.get("pending"):
                break
            if time.time() - t0 > 60:
                sys.exit("la carga del savestate no termino")
            time.sleep(0.2)
        if not st.get("last_ok"):
            sys.exit("carga fallida: %s" % st)
    f0 = frame(args.port)
    target = f0 + args.frames
    t0 = time.time()
    last = f0
    while True:
        fr = frame(args.port)
        if fr >= target:
            break
        if time.time() - t0 > args.wait:
            sys.exit("no se alcanzaron %d fotogramas (en %d, faltan %d)"
                     % (target, fr, target - fr))
        if fr == last:
            pass
        last = fr
        time.sleep(0.25)
    r = call(args.port, {"cmd": "frame_fingerprint", "id": 1,
                         "count": args.frames + 16,
                         "frame_lo": f0 + 1, "frame_hi": target})
    entries = r.get("entries", [])
    if not entries:
        sys.exit("frame_fingerprint sin entradas (build sin debug tools?): %s" % r)
    out = {
        "port": args.port,
        "slot": args.slot,
        "frame_start": f0,
        "frame_end": target,
        "frames_captured": len(entries),
        "rows": entries,
    }
    if args.ram:
        t0 = time.time()
        ram = call(args.port, {"cmd": "read_ram", "addr": "0x80000000",
                              "len": 0x200000, "id": 1}, timeout=180)
        data = bytes.fromhex(ram["hex"])
        out["ram_bytes"] = len(data)
        out["ram_crc32"] = "%08x" % (zlib.crc32(data) & 0xFFFFFFFF)
        print("RAM: %d bytes crc32=%s (%.1fs)" % (len(data), out["ram_crc32"], time.time() - t0))
    with open(args.out, "w", encoding="utf-8") as fh:
        json.dump(out, fh, indent=1)
    print("capturado %d fotogramas (%d..%d) -> %s"
          % (len(entries), f0 + 1, target, args.out))


def _rows_by_frame(rows):
    out = {}
    for e in rows:
        out[int(e["frame"])] = e
    return out


def _diff_fields(a, b):
    bad = []
    for f in FP_FIELDS:
        ka, kb = FP_KEYS[f], FP_KEYS[f]
        if a.get(ka) != b.get(kb):
            bad.append("%s %s!=%s" % (f, a.get(ka), b.get(kb)))
    return bad


def compare(args):
    try:
        A = json.load(open(args.a, encoding="utf-8"))
        B = json.load(open(args.b, encoding="utf-8"))
    except (OSError, ValueError) as e:
        print("no puedo leer los JSON: %s" % e)
        return 2
    ra, rb = _rows_by_frame(A.get("rows", [])), _rows_by_frame(B.get("rows", []))
    frames = sorted(set(ra) & set(rb))
    if not frames:
        print("sin fotogramas comunes: %d vs %d" % (len(ra), len(rb)))
        return 2
    first = None
    for fr in frames:
        d = _diff_fields(ra[fr], rb[fr])
        if d:
            first = (fr, d)
            break
    ram_a, ram_b = A.get("ram_crc32"), B.get("ram_crc32")
    if first:
        fr, d = first
        print("DIFIERE en el fotograma %d:" % fr)
        for line in d:
            print("   " + line)
        print("fotogramas comunes comparados: %d (de %d..%d)"
              % (len(frames), frames[0], frames[-1]))
        return 1
    print("IDENTICO en %d fotogramas comunes (%d..%d)"
          % (len(frames), frames[0], frames[-1]))
    if ram_a and ram_b:
        print("RAM final: %s vs %s -> %s"
              % (ram_a, ram_b, "igual" if ram_a == ram_b else "DISTINTA"))
        if ram_a != ram_b:
            return 1
    elif ram_a or ram_b:
        print("AVISO: solo un lado trae CRC de RAM; no se compara")
    print("mismas columnas por cuadro: cyc wr pc wc ws mmio mc sp sc qc")
    return 0


def main(argv):
    ap = argparse.ArgumentParser(description="A/B de determinismo para PSX_OPT_F6B")
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("capture")
    c.add_argument("--out", required=True)
    c.add_argument("--port", type=int, default=4370)
    c.add_argument("--slot", type=int, default=None)
    c.add_argument("--frames", type=int, default=600)
    c.add_argument("--wait", type=int, default=600)
    c.add_argument("--ram", action="store_true")
    c.set_defaults(func=capture)
    k = sub.add_parser("compare")
    k.add_argument("a")
    k.add_argument("b")
    k.set_defaults(func=compare)
    args = ap.parse_args(argv)
    if getattr(args, "frames", 1) < 1 or getattr(args, "frames", 1) > 32768:
        ap.error("--frames debe estar entre 1 y 32768")
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
