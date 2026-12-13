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

STRONG MODE (ronda astra2): RAM byte a byte en el MISMO cuadro. Requiere un build
con debug tools lanzado con
    PSX_WTRACE=1 PSX_DEBUG_FMV_QUIET=0 PSX_DEBUG_ALWAYS_QUIET=0 (+ PSX_OPT_F6B / PSX_F6B_* de cada corrida)
y la RAM de 2 MiB. El juego graba, en el hilo de emulacion, la imagen completa del
primer cuadro y las paginas de 4 KiB que cambian en cada cuadro siguiente
(`frame_fingerprint ram_token=N` -> f6b_N.ram en el directorio de trabajo del juego).
`--ram-dir DIR` (el directorio de trabajo del juego) activa este modo; el .ram se
mueve a `<out>.ram`. `compare` exige entonces >= 600 cuadros CONSECUTIVOS en ambos
lados, sin cuadros mudos (qc == 0), ciclos y hashes iguales por cuadro y la RAM
igual byte a byte en cada cuadro; falta de cuadros, huecos o un .ram truncado dan
fallo (codigo 2), una diferencia da codigo 1.

  python -I ab_f6b.py capture --out a.json --port 4370 --slot 5 --frames 600 --ram-dir <cwd del juego>
  python -I ab_f6b.py capture --out b.json --port 4370 --slot 5 --frames 600 --ram-dir <cwd del juego>
  python -I ab_f6b.py compare a.json b.json [--min-frames 600]

`capture` options:
  --out FILE     JSON result to write (required)
  --ram-dir DIR  strong mode: game working directory (see above)
  --margin N     strong mode: start recording N frames in the future (default 90)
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
import struct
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
    if args.ram_dir:
        return capture_strong(args)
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


RAM_BYTES = 2 * 1024 * 1024
RAM_PAGE = 4096
RAM_PAGES = RAM_BYTES // RAM_PAGE
RAM_BITMAP = RAM_PAGES // 8


def capture_strong(args):
    import os
    import random
    import shutil
    if not 600 <= args.frames <= 4096:
        sys.exit("--frames debe estar entre 600 y 4096 con --ram-dir")
    f0 = frame(args.port)
    start = f0 + args.margin
    end = start + args.frames - 1
    token = random.randint(1, 2000000000)
    r = call(args.port, {"cmd": "frame_fingerprint", "id": 1, "ram_token": token,
                         "count": args.frames, "frame_lo": start, "frame_hi": end})
    if not r.get("ok"):
        sys.exit("el juego rechazo la grabacion de RAM: %s" % r)
    name = r["ram_file"]
    print("grabando RAM de los cuadros %d..%d en %s" % (start, end, name))
    t0 = time.time()
    while True:
        fr = frame(args.port)
        if fr >= end + 2:
            break
        if time.time() - t0 > args.wait:
            sys.exit("no se alcanzo el cuadro %d (en %d)" % (end + 2, fr))
        time.sleep(0.25)
    r = call(args.port, {"cmd": "frame_fingerprint", "id": 1, "require_ram": 1,
                         "count": args.frames, "frame_lo": start, "frame_hi": end})
    if not r.get("ok"):
        sys.exit("captura de RAM incompleta: %s" % r)
    entries = r.get("entries", [])
    frames = [int(e["frame"]) for e in entries]
    if frames != list(range(start, end + 1)):
        sys.exit("cuadros faltantes o con huecos: %d de %d" % (len(frames), args.frames))
    bad = [e["frame"] for e in entries if int(e.get("qc", 0)) != 0]
    if bad:
        sys.exit("cuadros mudos (quiet) en %s...; lanzar con PSX_DEBUG_FMV_QUIET=0" % bad[:5])
    src = os.path.join(args.ram_dir, name)
    if not os.path.isfile(src):
        sys.exit("no existe %s (--ram-dir debe ser el directorio de trabajo del juego)" % src)
    dst = args.out + ".ram"
    shutil.move(src, dst)
    n = 0
    for fr, cyc, _ in iter_ram(dst):          # valida estructura y consecutividad
        if fr != frames[n] or cyc != int(entries[n]["cyc"]):
            sys.exit("el .ram no coincide con las huellas en el cuadro %d" % fr)
        n += 1
    if n != args.frames:
        sys.exit(".ram con %d cuadros, se esperaban %d" % (n, args.frames))
    # f6b_st: totales de saltos de la sesion (t0 al abrir la captura, t1 al cerrarla);
    # [laps, skip_n, skip_laps, pred_ok, pred_bad, pred_abort, only_ch1, palabras ch1]
    out = {"port": args.port, "slot": args.slot, "frame_start": start, "frame_end": end,
           "frames_captured": n, "rows": entries,
           "f6b_st": r.get("f6b_st"),
           "f6b_vs": r.get("f6b_vs"),
           "ram_file": os.path.basename(dst), "ram_format": "f6b_ram_v1"}
    with open(args.out, "w", encoding="utf-8") as fh:
        json.dump(out, fh, indent=1)
    print("capturados %d cuadros consecutivos con RAM (%d..%d) -> %s (+ %s)"
          % (n, start, end, args.out, os.path.basename(dst)))


def iter_ram(path):
    """Yield (frame, cycle, state) per recorded frame; `state` is one shared
    2 MiB bytearray updated in place. Raises ValueError if truncated/non-consecutive."""
    state = bytearray(RAM_BYTES)
    prev = None
    with open(path, "rb") as fh:
        while True:
            h = fh.read(12)
            if not h:
                return
            if len(h) != 12:
                raise ValueError("cabecera truncada")
            fr, cyc = struct.unpack("<IQ", h)
            bm = fh.read(RAM_BITMAP)
            if len(bm) != RAM_BITMAP:
                raise ValueError("bitmap truncado")
            if prev is None:
                if bm != b"\xff" * RAM_BITMAP:
                    raise ValueError("el primer cuadro no trae la imagen completa")
            elif fr != prev + 1:
                raise ValueError("hueco: cuadro %d tras %d" % (fr, prev))
            for p in range(RAM_PAGES):
                if bm[p >> 3] & (1 << (p & 7)):
                    pg = fh.read(RAM_PAGE)
                    if len(pg) != RAM_PAGE:
                        raise ValueError("pagina truncada")
                    state[p * RAM_PAGE:(p + 1) * RAM_PAGE] = pg
            prev = fr
            yield fr, cyc, state


def compare_strong(args, A, B):
    import os
    base = os.path.dirname(os.path.abspath(args.a)), os.path.dirname(os.path.abspath(args.b))
    sides = []
    for tag, J, d in (("A", A, base[0]), ("B", B, base[1])):
        rows = J.get("rows", [])
        frs = [int(e["frame"]) for e in rows]
        if len(rows) < args.min_frames:
            print("%s: solo %d cuadros (minimo %d)" % (tag, len(rows), args.min_frames))
            return 2
        if frs != list(range(frs[0], frs[0] + len(frs))):
            print("%s: cuadros no consecutivos (hay huecos)" % tag)
            return 2
        if any(int(e.get("qc", 0)) != 0 for e in rows):
            print("%s: hay cuadros mudos (qc != 0); relanzar con PSX_DEBUG_FMV_QUIET=0" % tag)
            return 2
        rp = os.path.join(d, J.get("ram_file", ""))
        if not J.get("ram_file") or not os.path.isfile(rp):
            print("%s: falta el archivo de RAM (%s)" % (tag, rp))
            return 2
        sides.append((rows, rp))
    if len(sides[0][0]) != len(sides[1][0]):
        print("distinto numero de cuadros: %d vs %d" % (len(sides[0][0]), len(sides[1][0])))
        return 2
    ga, gb = iter_ram(sides[0][1]), iter_ram(sides[1][1])
    n = 0
    try:
        for i, (ra, rb) in enumerate(zip(sides[0][0], sides[1][0])):
            fa, ca, sa = next(ga)
            fb, cb, sb = next(gb)
            if fa != int(ra["frame"]) or fb != int(rb["frame"]) or ca != int(ra["cyc"]) or cb != int(rb["cyc"]):
                print("el .ram no coincide con sus huellas en el cuadro #%d" % i)
                return 2
            d = _diff_fields(ra, rb)
            if d:
                print("DIFIEREN las huellas en el cuadro #%d (A=%d, B=%d):" % (i, fa, fb))
                for line in d:
                    print("   " + line)
                return 1
            if sa != sb:
                off = next(k for k in range(0, RAM_BYTES, RAM_PAGE) if sa[k:k + RAM_PAGE] != sb[k:k + RAM_PAGE])
                j = next(k for k in range(off, off + RAM_PAGE) if sa[k] != sb[k])
                print("RAM DISTINTA en el cuadro #%d (A=%d, B=%d), primera diferencia en 0x%08X: %02x vs %02x"
                      % (i, fa, fb, 0x80000000 + j, sa[j], sb[j]))
                return 1
            n += 1
    except (ValueError, StopIteration) as e:
        print("archivo de RAM invalido o truncado: %s" % e)
        return 2
    print("IDENTICO: %d cuadros consecutivos, ciclos, huellas y RAM byte a byte" % n)
    return 0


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
    if A.get("ram_file") or B.get("ram_file"):
        if not (A.get("ram_file") and B.get("ram_file")):
            print("solo un lado trae RAM por cuadro: no comparable")
            return 2
        return compare_strong(args, A, B)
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
    c.add_argument("--ram-dir", default=None)
    c.add_argument("--margin", type=int, default=90)
    c.set_defaults(func=capture)
    k = sub.add_parser("compare")
    k.add_argument("a")
    k.add_argument("b")
    k.add_argument("--min-frames", type=int, default=600)
    k.set_defaults(func=compare)
    args = ap.parse_args(argv)
    if getattr(args, "frames", 1) < 1 or getattr(args, "frames", 1) > 32768:
        ap.error("--frames debe estar entre 1 y 32768")
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
