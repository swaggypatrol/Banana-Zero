"""Real SR + NR, synthetic Streamline tags. Standalone, fresh validation-live as for replay_ui.py."""
import os, re, subprocess, sys
from pathlib import Path
import numpy as np
root=Path.cwd().resolve()
files={'dxgi.dll','nrhost.exe','sl.interposer.dll','sl.common.dll',
       'sl.dlss.dll','nvngx_dlss.dll','nvngx_dlssnr.dll'}
if os.environ.get('BZ_LEGACY_BRIDGE') == '1':
    files.add('banana.nvngx.dll')
if root.name!='validation-live' or {x.name for x in root.iterdir()}!=files:
    sys.exit('Use a fresh validation-live with only: ' + ', '.join(sorted(files)))
(root/'local').mkdir()
env=dict(os.environ, BZ_REAL_SL='1',LOCALAPPDATA=str(root/'local'),OPENBLAS_NUM_THREADS='1',
         BZ_TEST_DISPLAY='hdr10',BZ_UI_TEST='r8')
h,w=720,1280
y,x=np.indices((h,w),dtype='f4')
p=.33+.13*np.sin(x/14)+.13*np.cos(y/8)+.1*np.sin((x+y)*1.05)
a=p[:,:,None]*np.array([1.0,.8,.55],dtype='f4')
a[(x-660)**2+(y-500)**2<50**2]=[4.2,3,1.3]
with open('lamp.pfm','xb') as f:
    f.write(b'PF\n1280 720\n-1.0\n')
    a.astype('<f4').tofile(f)
frames={}
cut='--cut' in sys.argv
cc='--cc' in sys.argv
def test(mode):
    path=root/mode
    env["BZ_SR_HINT"]={'off':'none','disabled':'rough'}.get(mode,mode)
    cmd=[str(root/'nrhost.exe'),'--snippets',str(root),'--out',str(path),'--frames','48','--fps','45',
         '--set','Preset=1','--set','StatsLog=1','--set','LateNR=hdr10','--set','MaterialMask='+str(int(mode not in ('off','disabled'))),
         '--set','AutoMask=0','--set','SecondPass=0','--set','ExposureStability=off',
         '--set','MatchRange=1','--exposure','1.2','--pre-exposure','1.05','--capture','47',str(root/'lamp.pfm')]
    if os.environ.get("BZ_VERIFY_AUTO")=="1":
        cmd[cmd.index("LateNR=hdr10")]="LateNR=auto"
    if cc:
        # The 310.9.16 default must also use the preset-2 response table.
        cmd[cmd.index("Preset=1")]="Preset=0"
    if os.environ.get("BZ_VERIFY_MATERIAL")=="1":
        cmd[cmd.index("AutoMask=0")]="AutoMask=1"
        cmd[1:1]=["--set","SkinStructure=0.75","--set","SkyStructure=0.95"]
    # A real cut restarts the wall-time-based exposure history. Without a cut,
    # two independently scheduled processes do not receive the same dt.
    if cut:
        cmd[cmd.index('ExposureStability=off')]='ExposureStability=scene'
        cmd[-2:]=['27,28,127','--cuts',str(root/'lamp.pfm')+'*28',str(root/'lamp.pfm')+'*100']
    subprocess.run(cmd,env=env,check=True)
    data=(root/'dlssnr.log').read_bytes()
    (root/(mode+'.log')).write_bytes(data)
    s=data.decode('utf8','replace')
    def check_stage(i,late):
        img=lambda plane:np.fromfile(path/(str(i)+'.'+str(plane)+'.raw'),'<u4').reshape(h,w)
        before,after=img(1),img(2)
        assert np.array_equal(before>>30,after>>30) and np.array_equal(before[64:128,:128],after[64:128,:128])
        def early(suffix):
            with (path/('%04d.%s.pfm'%(i,suffix))).open('rb') as fh:
                assert fh.readline().strip()==b'PF' and fh.readline().strip()==b'1280 720'
                assert float(fh.readline())<0
                return np.fromfile(fh,'<f4').reshape(h,w,3)
        a,b=early('dlss'),early('nr')
        assert np.isfinite(b).all()
        if late:
            assert (before!=after).mean()>.1 and np.array_equal(a,b),i
            return after
        assert np.array_equal(before,after) and (a!=b).mean()>.1,i
        return b
    assert 'UI native: applied=1 ' in s
    if cut:
        # The UI pair is deliberately invalidated by the cut. Check the early
        # path on the reset frame, and the verified late route after recovery.
        check_stage(27,True)
        after=check_stage(28,False)
        check_stage(127,True)
        assert 'ExposureStability adaptive' in s and 'UI fallback: frame not eligible' in s
        assert s.count('UI fallback:')==1 and 'NR: the game reset DLSS' in s
    else:
        after=check_stage(47,True)
        assert 'UI fallback:' not in s
    frames[mode]=after
    assert 'Pass2 totals: 0 successful' in s
    assert ('preset request 0, resolved 2' if cc else 'preset request 1, resolved 1') in s
    report=list(map(int,re.search(r'Adaptive totals: recorded=(\d+) reproject=(\d+) cold=(\d+)',s).groups()))
    keys=re.findall(r'RR material: enabled=(\d+) available=0x(\w+)',s)
    n,r,c=report
    print('SR',mode,keys,report,'changed samples vs off',int((frames['off']!=after).sum()),flush=True)
    assert '0 failed; off:' in s
    if mode in ('off','disabled','none','wrong'):
        assert report==[0,0,0] and np.array_equal(frames['off'],after)
        assert keys==[('0','8' if mode=='disabled' else '0')]
    elif mode=='drop':
        assert np.array_equal(frames['off'],after)
        assert 2<n<=16 and r>0 and keys==[('1','8'),('0','0')]
        if os.environ.get("BZ_VERIFY_MATERIAL")=="1":
            scales=re.findall(r'NR: MaskBlendMode 2 .*?local scale ([0-9.]+)',s)
            assert scales==['2.00','1.00'],scales
    else:
        if 'known 310.9.16.0' in s:
            response=(2 if mode=='matte' else 0) if cc else 1
            assert re.search(rf'Adaptive: mask=.* calibrated={int(response!=0)} .* response={response}\b',s)
        assert re.search('SL survey: type='+('26' if mode=='fx' else '6')+' populated=1 .*inline=1 ',s)
        if mode=='matte':
            assert 'guides=[ 0 1 3 6 7 13 ] inline=2' in s
        else:
            assert 'guides=[ 0 1 3 13 26 ]' in s if mode=='fx' else 'guides=[ 0 1 3 6 13 ] inline=1' in s
        if os.environ.get("BZ_VERIFY_MATERIAL")=="1":
            assert "MaskBlendMode 2" in s and "local scale 2.00" in s
        if cut and mode=='rough':assert c>=2
        assert n>=40 and keys==[('1',{'fx':'200','matte':'9'}.get(mode,'8'))]
        assert (r==0 if mode=='fx' else r>0) and (frames['off']!=after).mean()>.10
fail=[]
cases=['off','disabled','none','wrong','rough','fx','drop']
if cc:
    cases.append('matte')
for name in cases:
    try:test(name)
    except AssertionError:
        import traceback
        traceback.print_exc()
        fail.append(name)
if fail:sys.exit('FAIL '+' '.join(fail))
print('PASS',len(cases),'SR adaptive cases', 'exposure + cut' if cut else 'isolated')
