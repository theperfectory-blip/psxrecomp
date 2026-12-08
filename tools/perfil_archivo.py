#!/usr/bin/env python3
"""Lee un perfil de sesion de la build PSX_PERF_FILE (tarea x86b).

El juego (build x86 con -DPSX_PERF_FILE=ON) deja junto al .exe:
  perfil/perfil_FECHA.bin  cabecera de 64 B + muestras de 8 B
                           { rva u32; rol u8; flags u8; segundo u16 }
  perfil/perfil_FECHA.tsv  una linea por segundo (FPS, juego %, etapas)

Esta herramienta mapea las direcciones a funciones con la tabla de simbolos
del propio .exe (llvm-nm), asi que no hace falta informacion de depuracion.

  python -I perfil_archivo.py --bin perfil/perfil_20261208_120000.bin \
      --exe WE2002_Recompiled.exe --tramos "intro=0:60,titulo=61:120,menu=121:180,partido=181:300"

Sin --tramos imprime un resumen por segundo y el top global. --etapas apunta
al .tsv si no esta al lado del .bin (se busca solo).
"""
import argparse
import bisect
import os
import shutil
import struct
import subprocess
import sys

HDR = struct.Struct("<8sIIQQQQIIII")   # 64 bytes, ver PerfHeader en host_sampler.c
SAMPLE = struct.Struct("<IBBH")        # 8 bytes
MAGIC = b"PSXPRF1\0"

ROLES = {0: "emulacion", 1: "render", 2: "present", 3: "audio"}
ROLE_ORDER = [0, 1, 2, 3]
STAGE_COLS = [
    ("emu_ms", "emulacion"),
    ("gpu_ms", "gpu(dibujo)"),
    ("present_ms", "presentacion"),
    ("espera_ms", "espera/vsync"),
    ("audio_ms", "audio"),
    ("otro_ms", "otro"),
    ("render_thr_ms", "hilo render"),
    ("present_thr_ms", "hilo present"),
]


def pe_image_base_and_size(exe):
    with open(exe, "rb") as f:
        head = f.read(4096)
    if head[:2] != b"MZ":
        return 0, None
    pe = int.from_bytes(head[0x3C:0x40], "little")
    magic = int.from_bytes(head[pe + 24:pe + 26], "little")
    if magic == 0x20B:   # PE32+
        base = int.from_bytes(head[pe + 24 + 24:pe + 24 + 32], "little")
    else:
        base = int.from_bytes(head[pe + 24 + 28:pe + 24 + 32], "little")
    size = int.from_bytes(head[pe + 24 + 56:pe + 24 + 60], "little")
    return base, size


def find_nm(explicit):
    if explicit:
        return explicit
    here = os.path.dirname(os.path.abspath(__file__))
    tc = os.path.normpath(os.path.join(here, "..", "..", "..", "..",
                                       "toolchain", "bin"))
    for cand in (
        os.path.join(tc, "llvm-nm.exe"),
        os.path.join(tc, "i686-w64-mingw32-nm.exe"),
    ):
        if os.path.isfile(cand):
            return cand
    for name in ("llvm-nm", "nm"):
        p = shutil.which(name)
        if p:
            return p
    sys.exit("no encuentro nm; pasa --nm <ruta>")


def load_symbols(nm, exe):
    out = subprocess.run([nm, "--defined-only", exe],
                         capture_output=True, text=True, errors="replace")
    if out.returncode != 0:
        sys.exit("nm fallo: %s" % (out.stderr.strip() or out.returncode))
    base, size = pe_image_base_and_size(exe)
    table = []
    for line in out.stdout.splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[1] in ("T", "t"):
            table.append((int(parts[0], 16) - base, parts[2]))
    table.sort()
    return table, size


def read_profile(path):
    with open(path, "rb") as f:
        raw = f.read()
    if len(raw) < HDR.size:
        sys.exit("el .bin es demasiado corto para tener cabecera")
    (magic, version, hdr_size, image_base, freq, start_unix, count,
     guest_milli, period_us, nthreads, _res) = HDR.unpack_from(raw, 0)
    if magic != MAGIC:
        sys.exit("no es un perfil PSXPRF1 (magic %r)" % magic)
    body = raw[hdr_size:]
    have = len(body) // SAMPLE.size
    if count and count <= have:
        n = count
    else:
        n = have   # sesion cortada: vale lo que hay en disco
    samples = [SAMPLE.unpack_from(body, i * SAMPLE.size) for i in range(n)]
    return {
        "version": version, "image_base": image_base, "freq": freq,
        "start_unix": start_unix, "count": n, "guest_hz": guest_milli / 1000.0,
        "period_us": period_us, "nthreads": nthreads, "samples": samples,
    }


def find_tsv(bin_path, explicit):
    if explicit:
        return explicit
    cand = os.path.splitext(bin_path)[0] + ".tsv"
    return cand if os.path.isfile(cand) else None


def read_tsv(path):
    rows = {}
    order = []
    cols = None
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if cols is None:
                cols = parts
                continue
            if len(parts) < 2:
                continue
            try:
                sec = int(parts[0])
            except ValueError:
                continue
            row = {}
            for name, val in zip(cols[1:], parts[1:]):
                try:
                    row[name] = float(val)
                except ValueError:
                    row[name] = 0.0
            rows[sec] = row
            order.append(sec)
    return cols or [], rows, order


def parse_tramos(text):
    tramos = []
    for piece in text.split(","):
        piece = piece.strip()
        if not piece:
            continue
        if "=" in piece:
            name, span = piece.split("=", 1)
        else:
            name, span = piece, piece
        if ":" not in span:
            sys.exit("tramo invalido %r (usa nombre=inicio:fin)" % piece)
        a, b = span.split(":", 1)
        tramos.append((name.strip(), int(a), int(b)))
    if not tramos:
        sys.exit("--tramos no tiene tramos")
    return tramos


def segment_label(name, a, b):
    return "%s [%d..%d s]" % (name, a, b)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--bin", required=True, help="perfil_FECHA.bin")
    ap.add_argument("--exe", required=True, help="WE2002_Recompiled.exe del paquete")
    ap.add_argument("--nm", help="llvm-nm (por defecto toolchain/bin/llvm-nm.exe)")
    ap.add_argument("--etapas", help="perfil_FECHA.tsv (por defecto al lado del .bin)")
    ap.add_argument("--tramos",
                    help='p.ej. "intro=0:60,titulo=61:120,menu=121:180,partido=181:300"')
    ap.add_argument("--desde", type=int, default=None)
    ap.add_argument("--hasta", type=int, default=None)
    ap.add_argument("--top", type=int, default=40)
    a = ap.parse_args()

    prof = read_profile(a.bin)
    samples = prof["samples"]
    if not samples:
        sys.exit("el .bin no tiene muestras")
    dur = max(s[3] for s in samples) + 1

    table, image_size = load_symbols(find_nm(a.nm), a.exe)
    keys = [t[0] for t in table]

    def name_for(rva):
        if image_size is not None and rva >= image_size:
            return "(fuera del .exe: sistema/espera)"
        i = bisect.bisect_right(keys, rva) - 1
        if i < 0:
            return "(sin simbolo)"
        return table[i][1]

    tsv_path = find_tsv(a.bin, a.etapas)
    cols, rows, order = read_tsv(tsv_path) if tsv_path else ([], {}, [])

    if a.tramos:
        tramos = parse_tramos(a.tramos)
    else:
        lo = a.desde if a.desde is not None else 0
        hi = a.hasta if a.hasta is not None else dur
        tramos = [("todo", lo, hi)]
        if tsv_path and order:
            # Sin tramos: linea de tiempo para elegir los cortes a mano.
            print("\n-- linea de tiempo (cada 5 s): segundo  fps  juego%  "
                  "emu_ms  present_ms  espera_ms")
            for s in order:
                if s % 5:
                    continue
                r = rows[s]
                print("   %6d  %5.1f  %6.1f  %7.1f  %10.1f  %9.1f" % (
                    s, r.get("fps", 0.0), r.get("juego_pct", 0.0),
                    r.get("emu_ms", 0.0), r.get("present_ms", 0.0),
                    r.get("espera_ms", 0.0)))

    print("perfil %s" % os.path.basename(a.bin))
    print("  muestras %d, duracion %d s, periodo %d us, hilos %d, "
          "frec. invitado %.2f Hz" % (prof["count"], dur, prof["period_us"],
                                      prof["nthreads"], prof["guest_hz"]))
    if tsv_path:
        print("  etapas %s (%d segundos)" % (os.path.basename(tsv_path), len(rows)))
    else:
        print("  etapas: no hay .tsv; solo se muestran funciones")

    for name, lo, hi in tramos:
        sel = [s for s in samples if lo <= s[3] <= hi]
        print()
        print("== %s: %d muestras" % (segment_label(name, lo, hi), len(sel)))
        if tsv_path:
            win = [rows[s] for s in order if lo <= s <= hi and s in rows]
            if win:
                avg = {}
                for key, _ in STAGE_COLS:
                    avg[key] = sum(r.get(key, 0.0) for r in win) / len(win)
                avg["fps"] = sum(r.get("fps", 0.0) for r in win) / len(win)
                avg["juego_pct"] = sum(r.get("juego_pct", 0.0) for r in win) / len(win)
                print("   %5.1f fps  juego %.1f %%  %5.2f cuadros/s" %
                      (avg["fps"], avg["juego_pct"],
                       sum(r.get("cuadros_delta", 0.0) for r in win) / len(win)))
                print("   ms por segundo: " + "  ".join(
                    "%s %.1f" % (label, avg[key]) for key, label in STAGE_COLS))
        by_role = {}
        for s in sel:
            by_role.setdefault(s[1], []).append(s)
        for role in ROLE_ORDER:
            lst = by_role.get(role)
            if not lst:
                continue
            counts = {}
            passes = 0
            for s in lst:
                nm = name_for(s[0])
                counts[nm] = counts.get(nm, 0) + 1
                if s[2] & 1:
                    passes += 1
            total = len(lst)
            print("   -- %s: %d muestras (%.1f %% en pase de render)" %
                  (ROLES.get(role, "rol%d" % role), total,
                   100.0 * passes / total))
            for fn, n in sorted(counts.items(), key=lambda kv: -kv[1])[:a.top]:
                print("      %6.2f %%  %6d  %s" % (100.0 * n / total, n, fn))
    return 0


if __name__ == "__main__":
    sys.exit(main())
