"""Inspect true GPU output. Plane 4 contains diagnostic control factors, not RGB."""
import sys,json
from pathlib import Path
import numpy as np
W,H=3840,2160
p=Path(sys.argv[1])
x=np.memmap(p,mode="r",dtype="<u4",shape=(4,H,W))
o,a,b,c=x
def frac(t):return round(float(t.mean())*100,5)
def ch(im,k):return (im>>(k*10))&1023
def deviation(k):return ch(c,k).astype(np.float32)*(2/1023.)-1.
diff=np.zeros((H,W),np.uint16)
for k in range(3):
    diff=np.maximum(diff,np.abs(ch(a,k).astype('i2')-ch(b,k).astype('i2')).astype('u2'))
assert (c>>30==3).all()
s=deviation(2)
t=deviation(1)
q=np.maximum.reduce([ch(o,k) for k in range(3)])
def gated(test):
    return dict(n=int(test.sum()),meanMax=round(float(diff[test].mean()),3),
        share=frac(diff[test]>0)) if test.any() else None
r=dict(file=p.name, different=int((diff>0).sum()),alphaMismatch=int(((a>>30)!=(b>>30)).sum()),
    rgb10Max=int(diff.max()),pctRGB=frac(diff>0),pct4=frac(diff>=4),meanMax=round(float(diff.mean()),3),
    p95Max=float(np.percentile(diff,95)),intensityMaxError=round(float(np.abs(deviation(0)).max()),6),
    intensityPct=[round(float(v+1),4) for v in np.percentile(deviation(0),[0,10,50,90,100])],
    protected=frac(deviation(0)<-.015),alphaDelta=int(((a>>30)!=(o>>30)).sum()),
    structurePct=[round(float(v+1),4) for v in np.percentile(s,[0,10,50,90,100])],
    tonePct=[round(float(v+1),4) for v in np.percentile(t,[0,10,50,90,100])],
    more=frac(s>.012),less=frac(s<-.012),neutral=frac(np.abs(s)<=.012),above=gated(s>.05),
    below=gated(s<-.05),peak=gated(q>=669))
print(json.dumps(r),flush=True)
if 'control' in sys.argv:
    assert np.array_equal(a,b), 'A/A not bit identical'
else:
    assert r["different"]>0 and r["alphaMismatch"]==0
    assert (deviation(0)>-.315).all() and (deviation(0)<.002).all()
    assert (s>-.35).all() and (s<.51).all()
    assert (t>-.18).all() and (t<.17).all()
