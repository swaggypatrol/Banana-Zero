"""Real Streamline regression. Use an empty, dedicated validation-live directory as described in the report."""
import os
from pathlib import Path
import subprocess
import sys
import numpy as np

root=Path.cwd().resolve()
required={"dxgi.dll","nrhost.exe","sl.interposer.dll","sl.common.dll",
          "sl.dlss.dll","nvngx_dlss.dll","nvngx_dlssnr.dll"}
if os.environ.get("BZ_LEGACY_BRIDGE") == "1":
    required.add("banana.nvngx.dll")
if root.name!="validation-live" or {x.name for x in root.iterdir()}!=required:
    sys.exit("Use a fresh validation-live outside the game folder with only: " + ", ".join(sorted(required)))
(root/"local").mkdir()
env=os.environ.copy()
env.update(BZ_REAL_SL="1",LOCALAPPDATA=str(root/"local"),OPENBLAS_NUM_THREADS="1")
w,h=1280,720
y,x=np.indices((h,w),dtype='f4')
p=.35+.17*np.sin(x/14)+.11*np.cos(y/8)+.1*np.sin((x+y)*1.05)
a=p[:,:,None]*np.array([1.0,.8,.55],dtype='f4')
a[y>h*.5,:]*=np.array([.24,.85,1.22],dtype='f4')
a[(x-660)**2+(y-500)**2<50**2]=[4.2,3,1.3]
with open('lamp.pfm','xb') as f:
    f.write(b'PF\n1280 720\n-1.0\n')
    f.write(a.astype('<f4').tobytes())
verify_lens = os.environ.get("BZ_VERIFY_LENS") == "1"
env.pop("BZ_TEST_LENS", None)
modes = ("hdr10 zero dynamic drop invalid split" if verify_lens else
         "hdr10 scrgb sdr implicit copy stable notag mismatch probe").split()
if os.environ.get("BZ_VERIFY_AUTO")=="1" and not verify_lens:
    modes.extend(["sdr10","undeclared","change"])
if len(sys.argv)>1:
    modes=sys.argv[1:]
for mode in modes:
    env["BZ_TEST_DISPLAY"]="hdr10" if verify_lens else mode
    space={"sdr":"sdr","scrgb":"scrgb","mismatch":"scrgb","probe":"probe"}.get(mode,"hdr10")
    if os.environ.get("BZ_VERIFY_AUTO")=="1" and mode not in ("mismatch","probe"):
        space="auto"
    cmd=[str(root/"nrhost.exe"),"--snippets",str(root),"--out",str(root/mode),"--frames","40","--fps","45",
         "--set","Preset=1","--set","StatsLog=1","--set","LateNR="+space,"--set","Warmth=0.07",
         "--set","MatchRange=1","--exposure","1.2","--pre-exposure","1.05","--capture","39",str(root/"lamp.pfm")]
    if mode=="change":
        cmd[cmd.index("--capture")+1]="17,22,39"
    if verify_lens:
        # Adaptive uses wall time, so use fixed exposure for the bitwise controls.
        cmd[1:1] = ["--set", "ExposureStability=off"]
        if mode != "hdr10":
            env["BZ_TEST_LENS"] = mode
    if os.environ.get("BZ_VERIFY_DUAL")=="1":
        cmd[1:1]=["--set","SecondPass=1","--set","PassDetail=1.0","--set","PassLight=0"]
    subprocess.run(cmd,env=env,check=True)
    log=(root/"dlssnr.log").read_bytes()
    (root/(mode+".log")).write_bytes(log)
    if os.environ.get("BZ_VERIFY_DUAL")=="1":
        if b"Pass2: delivered=" not in log or b"Pass2: evaluation failed" in log:
            sys.exit("Second pass check failed in "+mode)
    if verify_lens and (b"Lens guides: recorded=1 " in log) != (mode in ("zero", "dynamic", "drop")):
        sys.exit("Unexpected lens activation in "+mode)
    if (b"Late NR: applied 1;" in log) != (mode in ("hdr10","scrgb","sdr","implicit","zero","dynamic","drop","change")):
        sys.exit("Unexpected stage in "+mode)
if verify_lens:
    def image(mode, index):
        return (root/mode/f"39.{index}.raw").read_bytes()
    for i in range(3):
        if image("zero", i) != image("hdr10", i):
            sys.exit(f"Zero field changed image {i}")
    if image("dynamic", 0) != image("zero", 0) or image("dynamic", 1) == image("zero", 1):
        sys.exit("Expected identical input and a nonzero temporal response to changing lens offsets")
subprocess.run([sys.executable,"-B",str(Path(__file__).with_name("check_late.py")),*modes],check=True)
