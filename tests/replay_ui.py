"""Native UICorrection replay on a real DXGI chain, Streamline, DLSS and NR.
Use a dedicated fresh validation-live directory with the files in replay_late.py.
The three raw frames are the scene, game+HUD and final image, in actual display encoding.
"""
from pathlib import Path
import os,sys,subprocess
import numpy as np
from wide_checks import check_wide
root=Path.cwd().resolve()
files={"dxgi.dll","nrhost.exe","sl.interposer.dll","sl.common.dll",
       "sl.dlss.dll","nvngx_dlss.dll","nvngx_dlssnr.dll"}
if os.environ.get("BZ_LEGACY_BRIDGE") == "1":
    files.add("banana.nvngx.dll")
if root.name!="validation-live" or {x.name for x in root.iterdir()}!=files:
    sys.exit("Use a fresh validation-live with only: " + ", ".join(sorted(files)))
(root/"local").mkdir()
env=dict(os.environ, BZ_REAL_SL="1",LOCALAPPDATA=str(root/"local"),OPENBLAS_NUM_THREADS="1")
w,h=1280,720
y,x=np.indices((h,w),dtype="f4")
a=(.35+.17*np.sin(x/14)+.11*np.cos(y/8)+.1*np.sin((x+y)*1.05))[:,:,None]*np.array([1,.8,.55],dtype="f4")
a[y>h*.5,:]*=np.array([.24,.85,1.22],dtype="f4")
a[(x-660)**2+(y-500)**2<50**2]=[4.2,3,1.3]
with open('lamp.pfm','xb') as f:
    f.write(b'PF\n1280 720\n-1.0\n')
    f.write(a.astype('<f4').tobytes())
def check(mode):
    path=root/mode
    display,kind=mode.split('-')
    env.update(BZ_UI_TEST=kind,BZ_TEST_DISPLAY=display)
    choice={'probe':'probe','mismatch':'scrgb'}.get(kind,'auto' if os.environ.get('BZ_VERIFY_AUTO')=='1' else display)
    cmd=[str(root/"nrhost.exe"),"--snippets",str(root),"--out",str(path),"--frames","40","--fps","45",
         "--set","Preset=1","--set","StatsLog=1","--set","LateNR="+choice,"--set","Warmth=0.07",
         "--set","MatchRange=1","--exposure","1.2","--pre-exposure","1.05","--capture","39",str(root/"lamp.pfm")]
    if os.environ.get('BZ_VERIFY_DUAL')=='1':
        cmd[1:1]=["--set","SecondPass=1","--set","PassDetail=1.0","--set","PassLight=0"]
    last=39
    if kind in ("upgrade","demote"):
        last=71
        cmd[cmd.index("--frames")+1]=str(last+1)
        cmd[cmd.index("--capture")+1]=f"30,{last}"
    if choice=="auto":
        k=cmd.index("LateNR=auto")
        del cmd[k-1:k+1]  # Exercise the default, including upgrades from a sparse INI.
    if kind=="split":cmd[1:1]=["--set","Compare=1","--set","CompareSplit=40"]
    subprocess.run(cmd,env=env,check=True)
    log=(root/"dlssnr.log").read_bytes()
    (root/(mode+".log")).write_bytes(log)
    def load(i):
        p=path/f"{last}.{i}.raw"
        if display=='scrgb':return np.fromfile(p,dtype='<f2').reshape(h,w,4).astype('f4')
        if display=='sdr':return np.fromfile(p,dtype='u1').reshape(h,w,4)/255.
        v=np.fromfile(p,dtype='<u4').reshape(h,w)
        return np.stack([((v>>k)&1023)/1023 for k in (0,10,20)]+[(v>>30)/3],axis=2)
    scene,shown,after=map(load,range(3))
    early=(path/f"{last:04d}.nr.pfm").read_bytes()!=(path/f"{last:04d}.dlss.pfm").read_bytes()
    native=b'UI native: applied=' in log
    if os.environ.get('BZ_VERIFY_DUAL')=='1':
        assert b"Pass2: delivered=" in log and b"Pass2: evaluation failed" not in log
        assert b"Pass2: created independent history" in log
    diff=np.any(shown!=after,axis=2)
    opaque=diff[64:128,:128].sum()
    semi=diff[64:128,128:256].sum()
    print(f'CASE {mode} early={early} native={native} changed={diff.mean():.4f} opaqueChanged={opaque} semiChanged={semi}',flush=True)
    assert np.isfinite(after).all() and np.array_equal(shown[:,:,3],after[:,:,3])
    if kind!="demote":assert opaque==0
    if kind in ("upgrade","demote"):
        direct = b"Late NR: applied 1;" in log
        assert direct and native and not early
        assert (log.index(b"Late NR: applied 1;") < log.index(b"UI native: applied=")) == (kind=="upgrade")
        for n in (30,last):
            # Early NR must not also run when a late path has delivered.
            assert (path/f"{n:04d}.nr.pfm").read_bytes()==(path/f"{n:04d}.dlss.pfm").read_bytes()
            a,b,c=[np.fromfile(path/f"{n}.{i}.raw",dtype="<u4").reshape(h,w) for i in range(3)]
            assert np.array_equal(a>>30,b>>30) and np.array_equal(b>>30,c>>30)
            if (n==30)==(kind=="upgrade"):
                assert np.mean(a[128:]!=b[128:])>.1 and np.array_equal(b[128:],c[128:])
                assert np.all(c[64:128,:128]==c[64,0])  # opaque game HUD
            else:
                assert np.array_equal(a[128:],b[128:]) and np.mean(b[128:]!=c[128:])>.1
                assert np.array_equal(b[64:128,:128],c[64:128,:128])
        return
    if kind in ('cut','drop'):
        assert native and not diff.any()
        if kind=='drop':assert early and b'UI fallback:' in log
        return
    if kind in ('bad','opaque','missing','mismatch','probe'):
        assert not native and early and not diff.any()
        return
    assert native and not early and diff.mean()>.1
    expected=b'binding=DLSSNR.UI\n' if kind=='rgba' else b'binding=DLSSNR.UIAlpha\n'
    assert expected in log.replace(b'\r\n',b'\n')
    assert not any(v in log for v in (b'UI fallback:',b'Late NR: applied ',b'paired applied'))
    assert np.array_equal(scene[128:],shown[128:])
    assert np.array_equal(shown[64:128,:128],after[64:128,:128])
    if kind=='split':
        # NR rounds the seam to an odd pixel. At 40% the intentional
        # two black and two paper-white columns overlap the wide gamut patch.
        edge=int(w*.4+.5)|1
        assert not diff[:,:edge-2].any()
        assert (after[:32,edge-2:edge,:3]==0).all()
        assert np.max(np.abs(after[:32,edge:edge+2,:3]*1023-594))<=1
        assert not diff[:32,edge+2:640].any()
    else:
        assert semi>0
    if display!='sdr':
        check_wide(shown,after,display=='scrgb')
        assert not diff[:32,:256].any()
        if kind!='split':assert not diff[:32,512:640].any()
        def nits(q):
            if display=='scrgb':return q*80
            t=q**(32/2523)
            return 10000*(max(t-3424/4096,0)/(2413/128-2392/128*t))**(16384/2610)
        assert abs(nits(after[10,10,0])-1000)<6 and abs(nits(after[10,150,0])-600)<6
        print('PEAK',mode,'%.2f, %.2f nits'%(nits(after[10,10,0]),nits(after[10,150,0])))
fail=[]
modes=sys.argv[1:] or 'hdr10-r8 hdr10-rgba scrgb-r8 scrgb-rgba sdr-r8 sdr-rgba hdr10-reverse hdr10-both hdr10-both2 hdr10-split hdr10-cut hdr10-drop hdr10-missing hdr10-bad hdr10-opaque hdr10-mismatch hdr10-probe'.split()
if len(sys.argv)==1 and os.environ.get('BZ_VERIFY_AUTO')=='1':
    modes.extend(['hdr10-upgrade','hdr10-demote'])
for mode in modes:
    try:check(mode)
    except AssertionError:
        import traceback
        traceback.print_exc()
        fail.append(mode)
if fail:sys.exit("FAIL "+" ".join(fail))
print("PASS all UI cases")
