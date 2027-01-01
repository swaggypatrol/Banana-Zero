"""Headless Three.js scene -> D3D12 DLAA + Banana-Zero. No desktop capture."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time

import numpy as np
from PIL import Image

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1] / "build"
CONFIG = BUILD / "river.path"
WORK = Path(CONFIG.read_text().strip()) if CONFIG.exists() else BUILD / "river"


def run(args, cwd, timeout, env=None):
    result = subprocess.run(args, cwd=cwd, env=env, timeout=timeout, capture_output=True,
                            creationflags=subprocess.CREATE_NO_WINDOW | subprocess.BELOW_NORMAL_PRIORITY_CLASS)
    output = (result.stdout + result.stderr).decode(errors="replace")
    if result.returncode:
        raise RuntimeError(f"{args[0]} exited {result.returncode}\n{output[-2500:]}")
    return output


def prepare(cfg):
    digest = hashlib.sha256(json.dumps(cfg, sort_keys=True).encode())
    for file in (HERE / "render.mjs", HERE / "scene.js", HERE / "cards.js"):
        digest.update(file.read_bytes())
    if cfg.get("terrain","classic") != "classic":
        digest.update((HERE/"alpine.js").read_bytes())
        manifest=(HERE/"alpine.json").read_bytes()
        digest.update(manifest)
        for name, sha in json.loads(manifest).items():
            path=WORK/"assets"/"alpine"/name
            if not path.is_file() or hashlib.sha256(path.read_bytes()).hexdigest()!=sha:
                raise ValueError(f"Missing or changed {name}. Run tools/river/alpine.ps1")
    if cfg["shot"] == "portraits":
        digest.update((WORK / "assets/portraits.png").read_bytes())
    folder = WORK / "cache" / digest.hexdigest()[:20]
    files = [folder / f"{i}.riv" for i in range(cfg["count"])]
    expected = 188 + cfg["w"] * cfg["h"] * 16
    if not all(f.exists() and f.stat().st_size == expected for f in files):
        folder.mkdir(parents=True, exist_ok=True)
        if shutil.disk_usage(folder).free < expected * len(files) + 512*1024**2:
            raise RuntimeError("Not enough space for the requested sequence")
        run(["node", HERE / "render.mjs", WORK, folder, json.dumps(cfg)], HERE, 60 + len(files)*12)
        if not all(f.stat().st_size == expected for f in files):
            raise RuntimeError("Incomplete scene export")
        return files, False
    return files, True


def load_frame(file, w, h):
    header = np.fromfile(file, "<u4", count=3)
    if list(header) != [0x32564952, w, h]:
        raise ValueError(f"Bad scene header {file}")
    data = np.memmap(file, dtype="<f2", offset=188, mode="r", shape=(2,h,w,4))
    rgb = data[0,::-1,:,:3].astype("f")
    g = data[1,::-1].astype("f")
    z = (g[:,:,0] + g[:,:,1])/1024
    mv = g[:,:,2:]
    if not np.isfinite(rgb).all() or not np.isfinite(g).all() or z.min() < 0 or z.max() > 1:
        raise ValueError("Bad scene data")
    return rgb, z, mv


def pfm(file, w, h):
    with file.open("rb") as f:
        if f.readline().strip()!=b"PF" or list(map(int,f.readline().split()))!=[w,h] or float(f.readline())>=0:
            raise ValueError(f"Unexpected PFM header {file}")
        return np.fromfile(f,"<f4").reshape(h,w,3)[::-1]


def display(x):
    # Shared fixed preview transform. PFM files are the untouched linear values.
    x = np.maximum(0,x)
    return np.clip((x*(2.51*x+.03))/(x*(2.43*x+.59)+.14),0,1)**(1/2.2)


def png(path, x):
    if not np.isfinite(x).all():
        raise ValueError(f"Non-finite pixels in {path.name}")
    Image.fromarray(np.uint8(np.clip(x,0,1)*255+.5)).save(path, compress_level=2)


def capture(o, files, folder, w, h):
    work = WORK / "runtime"
    app = work / "nrhost.exe"
    if not app.is_file():
        raise FileNotFoundError("Run setup.ps1 after building Release x64")
    env = {k:v for k,v in os.environ.items() if not k.upper().startswith("BZ_")}
    local = WORK / "profile"
    local.mkdir(exist_ok=True)
    env["LOCALAPPDATA"] = str(local)
    if o.streamline or o.ui:
        env["BZ_REAL_SL"] = "1"
    if o.ui:
        env.update(BZ_TEST_DISPLAY="scrgb",BZ_UI_TEST="alpha")
    warm = max(o.warmup, 250 if o.two else 0, 80 if o.ui else 0,
               (340 if o.two else 200) if o.ms and not o.fixed_grid else 40 if o.ms else 0)
    picks = list(range(len(files))) if o.all else [len(files)-1]
    frames = [warm+i for i in picks]
    args = [app, "--snippets", work, "--out", folder, "--river", "--frames", "1",
            "--fps", str(o.fps), "--capture", ",".join(map(str, frames))]
    if not (o.streamline or o.ui):
        args.append("--gpu-time")
    for option in ["LateNR=auto", "MatchRange=1", "ExposureStability=adaptive",
                   "Preset="+("1" if o.model=="ht" else "2"), f"NRBudgetMs={o.ms}",
                   f"NRBudgetAuto={int(not o.fixed_grid)}",
                   f"SecondPass={int(o.two)}", "PassDetail=1", f"PassLight={o.light_gain}"]:
        args += ["--set",option]
    args += [str(files[0])+f"*{warm+1}", *files[1:]]
    text = run(args,work,120+(warm+len(files))*2,env)
    (folder/"host.txt").write_text(text,encoding="utf8")
    log = (work/"dlssnr.log").read_text(encoding="utf8",errors="replace")
    (folder/"nr.log").write_text(log,encoding="utf8")
    totals = re.search(r"NR (\d+) frames, .*?(\d+) failed; off:",log)
    if not totals or not int(totals[1]) or int(totals[2]) or "0 evaluations failed" not in text:
        raise RuntimeError(f"NR not confirmed. Inspect {folder/'nr.log'}")
    if o.two and not re.search(r"Pass2 totals: [1-9]\d* successful evaluations, errors=0",log):
        raise RuntimeError("Second pass was requested but not confirmed")
    if o.two and "Pass2 fixed:" not in log:
        raise RuntimeError("No locked Pass 2 calibration. Refresh the River runtime from the current build.")
    if o.ui and not re.search(r"UI totals: .*nativeCalls=[1-9]\d* .*errors=0",log):
        raise RuntimeError("Native UI was requested but not confirmed")
    if "NR focus: frozen" in log and not re.search(r"NR focus: (locked|over budget|low contrast|VRAM|unavailable)",log):
        raise RuntimeError("Scene calibration still running at capture. Increase --warmup.")
    return list(zip(picks,frames)), [s.strip() for s in log.splitlines() if "NR budget measured:" in s or "NR focus" in s]


def export(o, folder, file, w, h, i, f):
    stem = "%04d" % (o.start+i)
    rgb,z,mv = load_frame(file,w,h)
    png(folder/f"{stem}-scene.png",display(rgb))
    # Logarithmic display only, with the same near/far as the camera.
    png(folder/f"{stem}-depth.png",np.log(.1*1000/(1000-z*999.9)/.1)/math.log(10000))
    png(folder/f"{stem}-flow.png",np.dstack([.5+mv/24,np.minimum(1,np.linalg.norm(mv,axis=-1)/12)]))
    if o.ui:
        def raw(k):
            return np.memmap(folder/f"{f}.{k}.raw",mode="r",dtype="<f2",shape=(h,w,4))
        a,b = raw(1),raw(2)
        if not np.array_equal(a[64:128,:128],b[64:128,:128]):
            raise ValueError("Opaque HUD changed")
        left,right=a[:,:,:3].astype("f"),b[:,:,:3].astype("f")
    else:
        left,right = [pfm(folder/f"{f:04}.{k}.pfm",w,h) for k in ("dlss","nr")]
    if not np.isfinite(left).all() or not np.isfinite(right).all():
        raise ValueError("Non-finite NR or DLSS output")
    a,b = display(left),display(right)
    png(folder/f"{stem}-dlss.png",a)
    png(folder/f"{stem}-nr.png",b)
    png(folder/f"{stem}-delta.png",abs(b-a)*5)
    return dict(scene=o.start+i,replay=f,sky_fraction=float((z==1).mean()),
                motion_max_px=float(np.abs(mv).max()),preview_rgb_mae=float(abs(b-a).mean()),
                changed_fraction=float(np.any(left!=right,axis=2).mean()))

def main():
    t=time.perf_counter()
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("shot",choices=["valley","face","rapids","portraits"],nargs="?",default="valley")
    p.add_argument("--terrain", choices=["auto","classic","surfaces","alpine"], default="auto")
    p.add_argument("--width",type=int,default=0,help="16:9 landscape or 3:2 portrait sheet")
    p.add_argument("--start",type=int,default=0,help="first source frame at 60 Hz")
    p.add_argument("--count",type=int,default=1,help="consecutive frames, capture the last by default")
    p.add_argument("--all",action="store_true",help="capture each frame after warmup")
    p.add_argument("--pan",type=float,default=0,help="camera arc amplitude")
    p.add_argument("--pulse",type=float,default=0,help="vary the point light (candela)")
    p.add_argument("--dusk",action="store_true")
    p.add_argument("--no-sss",action="store_true",help="disable skin scattering on the scanned mesh")
    p.add_argument("--streamline",action="store_true",help="use the native Streamline runtime")
    p.add_argument("--ui",action="store_true",help="use the Streamline scRGB test HUD")
    p.add_argument("--model",choices=["ht","fp8"],default="ht")
    p.add_argument("--two",action="store_true",help="second pass with detail gain 1")
    p.add_argument("--light-gain",type=float,default=0)
    p.add_argument("--ms",type=float,default=0,help="total NR time budget, 0 = native")
    p.add_argument("--fixed-grid",action="store_true",help="use the budget curve without scene calibration")
    p.add_argument("--warmup",type=int,default=24)
    p.add_argument("--fps",type=int,default=30,help="limit replay load, 0 = unpaced")
    p.add_argument("--prepare",action="store_true",help="populate the scene cache without running DLSS")
    o=p.parse_args()
    cards=o.shot=="portraits"
    w=o.width or (1536 if cards else 1280)
    h=round(w*(2/3 if cards else 9/16))
    if not (512<=w<=3840 and 0<=o.start<1000000 and 1<=o.count<=96 and 0<=o.fps<=240
            and 8<=o.warmup<=600 and 0<=o.ms<=50 and 0<=o.pulse<=500 and abs(o.pan)<=1.5
            and 0<=o.light_gain<=1 and (not o.light_gain or o.two)):
        p.error("Invalid size, frame range, or controls")
    if cards and (o.count!=1 or o.pan or o.dusk or o.pulse or o.no_sss):
        p.error("Portrait references are single static frames with baked lighting")
    cfg=dict(w=w,h=h,shot=o.shot,count=o.count,start=o.start,pan=o.pan,pulse=o.pulse,
             light="dusk" if o.dusk else "sun",sss=not o.no_sss and not cards)
    if o.terrain=="auto":
        assets=WORK/"assets"/"alpine"
        ready=not cards and all((assets/name).is_file() for name in json.loads((HERE/"alpine.json").read_bytes()))
        o.terrain="alpine" if ready else "classic"
    if o.terrain!="classic":
        if cards: p.error("Portrait cards have no terrain")
        cfg["terrain"]=o.terrain
    files,cached=prepare(cfg)
    ts=time.perf_counter()
    print(f"{o.shot} {o.terrain} {w}x{h}  {'cached' if cached else 'rendered'}  {ts-t:.2f}s  {files[0].parent}",flush=True)
    if o.prepare:
        return
    dest=WORK/"shots"
    dest.mkdir(exist_ok=True)
    folder=Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%d-%H%M%S-")+o.shot+"-",dir=dest))
    print(folder,flush=True)
    frames,measured=capture(o,files,folder,w,h)
    done=time.perf_counter()
    results=[export(o,folder,files[i],w,h,i,f) for i,f in frames]
    if not any(r["changed_fraction"] for r in results):
        raise ValueError("No visible NR change in captured frames")
    record=dict(scene=cfg,options=vars(o),cache=files[0].parent.name,render_s=round(ts-t,3),
                replay_s=round(done-ts,3),total_s=round(time.perf_counter()-t,3),frames=results,timing=measured)
    js=json.dumps(record,indent=2)
    (folder/"capture.json").write_text(js,encoding="utf8")
    (folder/"index.html").write_text((HERE/"viewer.html").read_text(encoding="utf8").replace("__RECORD__",js),encoding="utf8")
    print(f"DLSS + NR verified. {done-ts:.2f}s replay / {record['total_s']:.2f}s total")
    print(results[-1])
    for s in measured:
        print(s)


if __name__=="__main__":
    # nrhost owns one INI and log in a private runtime directory.
    import msvcrt
    with (WORK/"capture.lock").open("a+b") as lock:
        lock.seek(0)
        msvcrt.locking(lock.fileno(),msvcrt.LK_NBLCK,1)
        main()
