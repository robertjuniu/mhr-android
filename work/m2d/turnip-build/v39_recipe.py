"""Rebuild Turnip Gen8 V39 from source: the script-based steps of StevenMXZ's build_turnip.sh (a8xx-gen8 variant, commit 1112e4ed33), applied without
running his scripts. Each script's edits are text replacements; this reads their string constants with ast (never executes them) and makes the same edits.
Usage: v39_recipe.py <mesa tree> <StevenMXZ repo at 1112e4ed33> <step>, step one of: gralloc (fix_gralloc_flushall + add_aimapper_gralloc +
add_ubwc_swapchain_usage), compat (a8xx_gpu_ids + apply_a8xx_cat4_rpt + process_heap_usage), ssbo (game_ssbo_profiles). Every replacement must find its
anchor exactly once, or the step stops (the original scripts sometimes only warn)."""
import ast, os, re, shutil, sys
from pathlib import Path

mesa, repo, step = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
pat = repo / "patches"

def consts(script):
    """Module-level NAME = "string" assignments of a script, without running it."""
    env = {}
    for n in ast.parse(script.read_text(encoding="utf-8")).body:
        if isinstance(n, ast.Assign) and len(n.targets) == 1 and isinstance(n.targets[0], ast.Name):
            try: env[n.targets[0].id] = ast.literal_eval(n.value)
            except ValueError: pass
    return env

def value(node, env):
    if isinstance(node, ast.Name): return env[node.id]
    if isinstance(node, ast.Call) and ast.unparse(node.func) == "os.path.join": return os.path.join(*(value(a, env) for a in node.args))
    if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add): return value(node.left, env) + value(node.right, env)
    return ast.literal_eval(node)

def calls(script, fname):
    """The literal arguments of every call to fname (edit / replace) in a script."""
    env = consts(script)
    out = []
    for n in ast.walk(ast.parse(script.read_text(encoding="utf-8"))):
        if isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id == fname:
            out.append([value(a, env) for a in n.args])
    return out

def replace(path, old, new, what):
    f = mesa / path; t = f.read_text(encoding="utf-8")
    assert t.count(old) == 1 and not (new and new in t), f"{path}: anchor for {what!r} found {t.count(old)} times"
    t = t.replace(old, new, 1)
    if f.suffix == ".py": compile(t, str(f), "exec")
    f.write_text(t, encoding="utf-8", newline="\n"); print(f"{path}: {what}")

if step == "gralloc":
    # fix_gralloc_flushall.py: after the gen8 stack the UBWC read is unguarded; make it the bounds-checked form and drop the commented-out gmsm block
    c = consts(pat / "patchsv1/android/fix_gralloc_flushall.py"); g = "src/util/u_gralloc/u_gralloc_fallback.c"
    replace(g, c["GEN8_COMMENT"], "", "gmsm comment block removed")
    replace(g, c["GEN8_UNGUARDED"], c["NEW_BLOCK"], "bounds-checked UBWC detection")
    # add_aimapper_gralloc.py: the IMapper5 stable-C backend (read in full before use: loads the vendor mapper through libvndksupport, parses metadata)
    shutil.copyfile(pat / "patchsv1/android/aimapper/u_gralloc_aimapper.c", mesa / "src/util/u_gralloc/u_gralloc_aimapper.c")
    for path, old, new, what in calls(pat / "patchsv1/android/add_aimapper_gralloc.py", "edit"): replace(path, old, new, what)
    # add_ubwc_swapchain_usage.py: the vendor usage bit asking gralloc for UBWC swapchain buffers
    for path, old, new, what in calls(pat / "patchsv1/android/add_ubwc_swapchain_usage.py", "edit"): replace(path, old, new, what)
elif step == "compat":
    # a8xx_gpu_ids.py: KGSL chip ids for A810, A829, A845, A850 (none is the A830's)
    d = mesa / "src/freedreno/common/freedreno_devices.py"; text = d.read_text(encoding="utf-8")
    def put_ids(anchor_ids, wanted):
        global text
        m = next(m for a in anchor_ids if (m := re.search(r"^\s*GPUId\(chip_id=" + re.escape(a) + r"\b[^\n]*$", text, re.M | re.I)))
        stop = text.find("], A6xxGPUInfo(", m.end()); assert text.rfind("add_gpus([", 0, m.start()) >= 0 and stop >= 0
        add = "".join(f'        GPUId(chip_id={cid}, name="Adreno (TM) {name}"), # KGSL\n' for cid, name in wanted
                      if not re.search(r"GPUId\(chip_id=" + re.escape(cid) + r"\b", text, re.I))
        text = text[:stop] + add + text[stop:]; print("ids:", [w[0] for w in wanted], "added" if add else "present")
    put_ids(("0xffff44010000", "0x44010000"), (("0x44010000", "810"),))
    put_ids(("0x44030a20", "0x44030a00", "0xffff44030a00"), (("0x44030A00", "829"), ("0xffff44030A00", "829")))
    put_ids(("0xffff44050A31", "0x44050A31"), (("0x44041430", "845"), ("0x44051431", "850")))
    compile(text, str(d), "exec"); d.write_text(text, encoding="utf-8", newline="\n")
    for s in ("apply_a8xx_cat4_rpt.py", "process_heap_usage.py"):
        for path, old, new, what in calls(pat / "patchsv3/scripts" / s, "replace"): replace(path, old, new, what)
elif step == "ssbo":
    # game_ssbo_profiles.py: driconf SSBO emulation for two Windows games (inert here; kept for parity)
    p = "src/freedreno/vulkan/00-turnip-defaults.conf"; t = (mesa / p).read_text(encoding="utf-8")
    entry = "".join(f'        <application name="{n}" application_name_match="{r}">\n            <option name="tu_enable_ssbo_emulation" value="true" />\n'
                    "        </application>\n" for n, r in (("MIO: Memories in Orbit", "^mio[.]exe$"), ("UNCHARTED: Legacy of Thieves Collection", "^(u4|tll)(-l)?[.]exe$")))
    i = t.rfind("    </device>"); assert i >= 0 and "mio[.]exe" not in t
    (mesa / p).write_text(t[:i] + entry + t[i:], encoding="utf-8", newline="\n"); print(p, ": two SSBO profiles")
else:
    sys.exit("unknown step " + step)
