from pathlib import Path
import numpy as np,sys
from wide_checks import check_wide
def run(folder,n):
    f=Path(folder)
    is16=f.name=='scrgb'
    sdr=f.name=='sdr'
    def load(i):
        p=f/(str(n)+'.'+str(i)+'.raw')
        if is16:return np.fromfile(p,dtype='<f2').reshape(720,1280,4).astype('f4')
        if sdr:return np.fromfile(p,dtype='u1').reshape(720,1280,4)/255.
        a=np.fromfile(p,dtype='<u4').reshape(720,1280)
        return np.stack([((a>>k)&1023)/1023 for k in (0,10,20)]+[(a>>30)/3],axis=2)
    a,b,c=map(load,range(3))
    for img in (a,b,c): assert np.isfinite(img).all()
    assert np.array_equal(a[:,:,3],b[:,:,3]) and np.array_equal(b[:,:,3],c[:,:,3])
    ui=np.zeros(a.shape[:2],dtype=bool)
    ui[64:128,:256]=True
    assert np.array_equal(b[~ui],c[~ui])
    over=np.array([.25,.50,.75])
    opaque=np.max(np.abs(c[64:128,:128,:3]-over))
    blend=np.max(np.abs(c[64:128,128:256,:3]-.5*(b[64:128,128:256,:3]+over)))
    step=1/255 if sdr else 1/1023 if not is16 else .001
    assert opaque<=step and blend<=step*1.1,(opaque,blend)
    if not sdr:
        assert np.array_equal(a[:32,:256],b[:32,:256])
        assert np.array_equal(a[:32,512:640],b[:32,512:640])
        def cd(q):
            if is16:return q*80
            t=q**(32/2523)
            return 10000*(max(t-3424/4096,0)/(2413/128-2392/128*t))**(16384/2610)
        assert abs(cd(b[10,10,0])-1000)<6 and abs(cd(b[10,150,0])-600)<6
    diff=np.any(a!=b,axis=2).mean()
    if not sdr and diff>.1:check_wide(a,b,is16)
    early=(f/('%04d.nr.pfm'%n)).read_bytes()!=(f/('%04d.dlss.pfm'%n)).read_bytes()
    print(f.name,n,'earlyChanged',early,'lateChanged %.2f%%'%(100*diff),'opaque %.3f LSB'%(opaque/step),'blend %.3f LSB'%(blend/step),'peak',round(cd(b[10,10,0]),2) if not sdr else 'SDR')
    assert not (early and diff>0),'double NR'
    if f.name in ('probe','copy','mismatch','stable','notag','invalid','split','sdr10','undeclared') or (f.name=='change' and n>22):
        assert early and diff==0
    elif f.name=='change' and n==22:
        # Transfer changed after SR. It is too late to run early NR on this frame.
        assert not early and diff==0
    elif f.name=='gaps' and 16<=n<27: assert diff==0
    else: assert not early and diff>0.1
for folder in sys.argv[1:]:
    found=sorted(int(p.name.split('.')[0]) for p in Path(folder).glob('*.0.raw'))
    assert 39 in found
    for n in found:run(folder,n)
