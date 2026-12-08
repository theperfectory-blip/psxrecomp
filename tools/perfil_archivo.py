#!/usr/bin/env python3
"""Lee un perfil de sesion de la build PSX_PERF_FILE (tareas x86b/x86d).

El juego (build x86 con -DPSX_PERF_FILE=ON) deja junto al .exe:
  perfil/perfil_FECHA.bin          cabecera de 64 B + muestras
  perfil/perfil_FECHA.tsv          una linea por segundo (FPS, etapas, GL)
  perfil/perfil_FECHA_modulos.tsv  (formato 2) modulos y sus bases
  perfil/perfil_FECHA_info.txt     (formato 2) renderer, GL_VENDOR/RENDERER/
                                   VERSION, perfil de contexto y por que

Formatos de muestra:
  v1 "PSXPRF1": { rva u32; rol u8; flags u8; segundo u16 }   (8 B)
     rva = pc - base del .exe. Las direcciones fuera del .exe van como
     "(fuera del .exe: sistema/espera)".
  v2 "PSXPRF2": { rva u32; modulo u16; rol u8; flags u8; segundo u16;
                  reservado u16 }                              (12 B)
     rva = pc - base del modulo; 0xFFFF = sin modulo.

Esta herramienta mapea las direcciones a funciones con la tabla de simbolos
del propio .exe (llvm-nm), y en v2 con el modulo de la tabla. Con --dlls
<carpeta> ademas lee la tabla de exportaciones del PE de cada DLL que el
usuario haya copiado ahi y da el nombre exportado mas cercano.

  python -I perfil_archivo.py --bin perfil/perfil_20261208_120000.bin \
      --exe WE2002_Recompiled.exe \
      --tramos "intro=0:60,titulo=61:120,menu=121:180,partido=181:300"

Sin --tramos imprime un resumen por segundo y el top global.
"""
import argparse
import bisect
import os
import shutil
import struct
import subprocess
import sys

HDR = struct.Struct("<8sIIQQQQIIII")   # 64 bytes, ver PerfHeader en host_sampler.c
SAMPLE1 = struct.Struct("<IBBH")       # formato 1, 8 bytes
SAMPLE2 = struct.Struct("<IHBBHH")     # formato 2, 12 bytes
MAGIC1 = b"PSXPRF1\0"
MAGIC2 = b"PSXPRF2\0"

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
GL_COLS = [
    ("gl_draw", "dibujos/s"),
    ("gl_tex_calls", "subidas tex/s"),
    ("gl_tex_kb", "tex KB/s"),
    ("gl_buf_calls", "subidas buf/s"),
    ("gl_buf_kb", "buf KB/s"),
    ("gl_read_calls", "lecturas GPU/s"),
    ("gl_read_kb", "leidos KB/s"),
    ("gl_read_ms", "lecturas GPU ms/s"),
    ("gl_finish_calls", "glFinish/s"),
    ("gl_flush_calls", "glFlush/s"),
    ("gl_wait_calls", "esperas fence/s"),
    ("gl_wait_ms", "esperas fence ms/s"),
    ("gl_fbo_changes", "cambios FBO/s"),
    ("gl_prog_changes", "cambios programa/s"),
    ("gl_swap_calls", "swaps/s"),
    ("gl_swap_ms", "swap ms/s"),
    ("gl_ms", "GL en hilo emu ms/s"),
]
# Lo que escribe cada muestra en v2, normalizado a tuplas:
#   (rva, modulo, rol, flags, segundo)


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


def pe_exports(path):
    """(lista [(rva, nombre)] ordenada, base de imagen) de un PE."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 0x40 or data[:2] != b"MZ":
        return [], 0
    pe = int.from_bytes(data[0x3C:0x40], "little")
    if pe + 24 > len(data) or data[pe:pe + 4] != b"PE\0\0":
        return [], 0
    nsec = int.from_bytes(data[pe + 6:pe + 8], "little")
    optsz = int.from_bytes(data[pe + 20:pe + 22], "little")
    opt = pe + 24
    magic = int.from_bytes(data[opt:opt + 2], "little")
    if magic == 0x20B:
        image_base = int.from_bytes(data[opt + 24:opt + 32], "little")
        ddoff = opt + 112
        nrva = int.from_bytes(data[opt + 108:opt + 112], "little")
    else:
        image_base = int.from_bytes(data[opt + 28:opt + 32], "little")
        ddoff = opt + 96
        nrva = int.from_bytes(data[opt + 92:opt + 96], "little")
    if nrva < 1 or ddoff + 8 > len(data):
        return [], image_base
    exp_rva = int.from_bytes(data[ddoff:ddoff + 4], "little")
    if not exp_rva:
        return [], image_base
    secs = []
    so = opt + optsz
    for i in range(nsec):
        s = so + i * 40
        if s + 40 > len(data):
            break
        vsize = int.from_bytes(data[s + 8:s + 12], "little")
        va = int.from_bytes(data[s + 12:s + 16], "little")
        rawsize = int.from_bytes(data[s + 16:s + 20], "little")
        raw = int.from_bytes(data[s + 20:s + 24], "little")
        secs.append((va, max(vsize, rawsize), raw))

    def rva2off(rva):
        for va, size, raw in secs:
            if va <= rva < va + size:
                return raw + (rva - va)
        return None

    off = rva2off(exp_rva)
    if off is None or off + 40 > len(data):
        return [], image_base
    nnames = int.from_bytes(data[off + 24:off + 28], "little")
    afunc = int.from_bytes(data[off + 28:off + 32], "little")
    anames = int.from_bytes(data[off + 32:off + 36], "little")
    aords = int.from_bytes(data[off + 36:off + 40], "little")
    names_off = rva2off(anames)
    funcs_off = rva2off(afunc)
    ords_off = rva2off(aords)
    if names_off is None or funcs_off is None or ords_off is None:
        return [], image_base
    out = []
    for i in range(min(nnames, 65536)):
        no = rva2off(int.from_bytes(data[names_off + i * 4:names_off + i * 4 + 4],
                                    "little"))
        if no is None:
            continue
        end = data.find(b"\0", no)
        if end < 0:
            continue
        name = data[no:end].decode("ascii", "replace")
        ordv = int.from_bytes(data[ords_off + i * 2:ords_off + i * 2 + 2],
                              "little")
        fo = funcs_off + ordv * 4
        if fo + 4 > len(data):
            continue
        frva = int.from_bytes(data[fo:fo + 4], "little")
        if frva:
            out.append((frva, name))
    out.sort()
    return out, image_base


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
     guest_milli, period_us, nthreads, last) = HDR.unpack_from(raw, 0)
    if magic == MAGIC1:
        version = 1
        sample_size = SAMPLE1.size
    elif magic == MAGIC2:
        version = 2
        sample_size = last if 8 <= last <= 64 else SAMPLE2.size
    else:
        sys.exit("no es un perfil PSXPRF1/PSXPRF2 (magic %r)" % magic)
    body = raw[hdr_size:]
    have = len(body) // sample_size
    n = count if count and count <= have else have
    samples = []
    if version == 1:
        for i in range(n):
            rva, role, flags, sec = SAMPLE1.unpack_from(body, i * sample_size)
            samples.append((rva, 0xFFFF, role, flags, sec))
    else:
        for i in range(n):
            rva, mod, role, flags, sec, _res = SAMPLE2.unpack_from(
                body, i * sample_size)
            samples.append((rva, mod, role, flags, sec))
    return {
        "version": version, "image_base": image_base, "freq": freq,
        "start_unix": start_unix, "count": n, "guest_hz": guest_milli / 1000.0,
        "period_us": period_us, "nthreads": nthreads, "samples": samples,
    }


def find_side(bin_path, suffix):
    stem = os.path.splitext(bin_path)[0]
    cand = stem + suffix
    return cand if os.path.isfile(cand) else None


def read_modules(path):
    """[{desde, mods: [(base, size, nombre), ...]}, ...] en orden."""
    snaps = []
    cur = None
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line:
                continue
            if line.startswith("#"):
                if " snapshot=" in line and "desde_segundo=" in line:
                    try:
                        desde = int(line.split("desde_segundo=")[1].split()[0])
                    except (IndexError, ValueError):
                        desde = 0
                    cur = {"desde": desde, "mods": []}
                    snaps.append(cur)
                continue
            if cur is None:
                continue
            parts = line.split("\t")
            if len(parts) < 4:
                continue
            try:
                base = int(parts[1], 0)
                size = int(parts[2], 0)
            except ValueError:
                continue
            cur["mods"].append((base, size, parts[3]))
    return snaps


def read_info(path):
    info = {}
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            info[k.strip()] = v.strip()
    return info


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
    ap.add_argument("--modulos", help="perfil_FECHA_modulos.tsv (por defecto al lado)")
    ap.add_argument("--info", help="perfil_FECHA_info.txt (por defecto al lado)")
    ap.add_argument("--dlls", help="carpeta con copias de las DLL para leer sus "
                                   "exportaciones (opcional)")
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
    dur = max(s[4] for s in samples) + 1

    exe_table, image_size = load_symbols(find_nm(a.nm), a.exe)
    exe_keys = [t[0] for t in exe_table]

    mods_path = a.modulos or find_side(a.bin, "_modulos.tsv")
    snaps = read_modules(mods_path) if (mods_path and prof["version"] == 2) else []
    info_path = a.info or find_side(a.bin, "_info.txt")
    info = read_info(info_path) if info_path else {}

    # Exportaciones de las DLL que el usuario haya dejado en --dlls.
    exports = {}   # nombre de modulo (minusculas) -> (lista rva/nombre, base)
    dll_dir = None
    if a.dlls:
        dll_dir = {n.lower(): os.path.join(a.dlls, n) for n in os.listdir(a.dlls)}
    for snap in snaps:
        for _base, _size, name in snap["mods"]:
            if not dll_dir:
                break
            p = dll_dir.get(os.path.basename(name).lower())
            if p and name.lower() not in exports:
                try:
                    exports[name.lower()] = pe_exports(p)
                except OSError:
                    pass

    def snap_for(sec):
        pick = snaps[0] if snaps else None
        for s in snaps:
            if s["desde"] <= sec:
                pick = s
            else:
                break
        return pick

    def exe_name_for(rva, limit=None):
        i = bisect.bisect_right(exe_keys, rva) - 1
        if i < 0:
            return None
        if limit is not None and rva - exe_table[i][0] > limit:
            return None
        return exe_table[i][1]

    def name_for(sec, rva, mod):
        if prof["version"] == 1:
            if image_size is not None and rva >= image_size:
                return "(fuera del .exe: sistema/espera)"
            return exe_name_for(rva) or "(sin simbolo)"
        snap = snap_for(sec)
        if mod == 0xFFFF or not snap or mod >= len(snap["mods"]):
            return "(sin modulo)" if mod == 0xFFFF else "(modulo %d desconocido)" % mod
        mbase, _msize, mname = snap["mods"][mod]
        # El .exe: primero los simbolos de nm, que dan la funcion exacta.
        if mbase == prof["image_base"]:
            sym = exe_name_for(rva)
            if sym:
                return sym
        exp = exports.get(os.path.basename(mname).lower())
        if exp:
            exps, _b = exp
            keys = [e[0] for e in exps]
            j = bisect.bisect_right(keys, rva) - 1
            if j >= 0:
                d = rva - exps[j][0]
                if d == 0:
                    return exps[j][1]
                if d < 0x2000:
                    return "%s+0x%X" % (exps[j][1], d)
        return "%s+0x%X" % (os.path.basename(mname), rva)

    tsv_path = find_tsv_path(a.bin, a.etapas)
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
                  "emu_ms  present_ms  espera_ms  gl_draw")
            for s in order:
                if s % 5:
                    continue
                r = rows[s]
                print("   %6d  %5.1f  %6.1f  %7.1f  %10.1f  %9.1f  %7.0f" % (
                    s, r.get("fps", 0.0), r.get("juego_pct", 0.0),
                    r.get("emu_ms", 0.0), r.get("present_ms", 0.0),
                    r.get("espera_ms", 0.0), r.get("gl_draw", 0.0)))

    print("perfil %s (formato %d)" % (os.path.basename(a.bin), prof["version"]))
    print("  muestras %d, duracion %d s, periodo %d us, hilos %d, "
          "frec. invitado %.2f Hz" % (prof["count"], dur, prof["period_us"],
                                      prof["nthreads"], prof["guest_hz"]))
    if snaps:
        print("  modulos: %d tabla(s), %d modulo(s) en la ultima" %
              (len(snaps), len(snaps[-1]["mods"])))
    if info:
        keys = ("renderer_pedido", "renderer_activo", "gl_resultado",
                "gl_error", "gl_vendor", "gl_renderer", "gl_version",
                "gl_sl_version", "gl_perfil", "render_thread", "present_thread",
                "pantalla")
        print("  ficha: " + " | ".join("%s=%s" % (k, info[k])
                                       for k in keys if k in info))
    if tsv_path:
        print("  etapas %s (%d segundos)" % (os.path.basename(tsv_path), len(rows)))
    else:
        print("  etapas: no hay .tsv; solo se muestran funciones")

    for name, lo, hi in tramos:
        sel = [s for s in samples if lo <= s[4] <= hi]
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
                if any("gl_draw" in r for r in win):
                    glavg = {k: sum(r.get(k, 0.0) for r in win) / len(win)
                             for k, _ in GL_COLS}
                    print("   GL por segundo: " + "  ".join(
                        "%s %.1f" % (label, glavg[k]) for k, label in GL_COLS))
        by_role = {}
        for s in sel:
            by_role.setdefault(s[2], []).append(s)
        for role in ROLE_ORDER:
            lst = by_role.get(role)
            if not lst:
                continue
            counts = {}
            passes = 0
            for s in lst:
                nm = name_for(s[4], s[0], s[1])
                counts[nm] = counts.get(nm, 0) + 1
                if s[3] & 1:
                    passes += 1
            total = len(lst)
            print("   -- %s: %d muestras (%.1f %% en pase de render)" %
                  (ROLES.get(role, "rol%d" % role), total,
                   100.0 * passes / total))
            for fn, n in sorted(counts.items(), key=lambda kv: -kv[1])[:a.top]:
                print("      %6.2f %%  %6d  %s" % (100.0 * n / total, n, fn))
        if prof["version"] == 2 and snaps:
            # Top modulos del tramo: cuanto tiempo de cada hilo esta en cada
            # DLL/.exe. Es el resumen que dice si el coste cae fuera del .exe.
            per_mod = {}
            for s in sel:
                snap = snap_for(s[4])
                if not snap or s[1] == 0xFFFF or s[1] >= len(snap["mods"]):
                    mname = "(sin modulo)"
                else:
                    mname = os.path.basename(snap["mods"][s[1]][2])
                per_mod[mname] = per_mod.get(mname, 0) + 1
            tot = len(sel)
            print("   -- top modulos (%d muestras):" % tot)
            for mname, n in sorted(per_mod.items(), key=lambda kv: -kv[1])[:15]:
                print("      %6.2f %%  %6d  %s" % (100.0 * n / tot, n, mname))
    return 0


def find_tsv_path(bin_path, explicit):
    if explicit:
        return explicit
    cand = os.path.splitext(bin_path)[0] + ".tsv"
    return cand if os.path.isfile(cand) else None


if __name__ == "__main__":
    sys.exit(main())
