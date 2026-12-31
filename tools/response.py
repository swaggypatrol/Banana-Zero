"""Fit a compact HT control table on static real-image tiles. No online inference.
Material strata come from the old diagnostic mask only. The held-out group is
never used for selecting a row. See docs/ht-response.json for proxy metrics/limitations.
"""
import json,hashlib
from pathlib import Path
import numpy as np
from scipy.ndimage import uniform_filter
from atlas import BASE,GRID,N,W,H
LAB=BASE/'lab'
def areas(x):
    # 24x24 blocks, inner 288x288 from each tile. Exclude all atlas seams.
    return x.reshape(3,16,24,4,16,24)[:,2:14,:,:,2:14,:].mean((2,5)).flatten()
def lum(x):return .2126*x[:,:,0]+.7152*x[:,:,1]+.0722*x[:,:,2]
def bands(y):
    a=uniform_filter(y,3)
    b=uniform_filter(y,13)
    return y-a,a-b
def parse(name,lab=LAB):
    p=lab/name
    base=np.fromfile(p/'frame.rgba16','<f2').reshape(H,W,4)[:,:,:3].astype('f4')
    S=areas(np.fromfile(p/'strata.f32','f4').reshape(H,W))
    l=lum(base)
    hf,mf=bands(l)
    power=areas(abs(hf))
    strata=np.searchsorted([.818,.977,1.084,1.278],S)
    rich=(power>.017).astype(int)
    strata+=5*rich
    def read(j):return np.fromfile(p/('test%d.rgb16'%j),'<f2').reshape(H,W,3).astype('f4')
    clean=read(1)
    assert np.array_equal(clean,read(len(GRID))) and np.isfinite(clean).all()
    Y=lum(clean)
    h0,m0=bands(Y)
    e0=areas(abs(h0))
    e1=areas(abs(m0))
    # A detail proxy is energy at already supported edges, with a penalty
    # for change not aligned with the input and for coarse lighting drift.
    support=np.clip(abs(hf)/.03,0,1)
    orient=np.sign(hf)*support
    neutral=areas(abs(Y-l))
    results=[]
    for j,setting in enumerate(GRID[:-1],1):
        color=read(j)
        y=lum(color)
        assert np.isfinite(color).all()
        h,m=bands(y)
        dh=h-h0
        result=np.stack([
            100*areas(dh*orient)/(areas(abs(h0)*support)+.004),
            100*(areas(abs(h))-e0)/(e0+.004),
            100*(areas(abs(m))-e1)/(e1+.009),
            255*abs(areas(y-Y)),
            255*areas(abs(dh)*(1-support)),
            255*areas(abs((color[:,:,0]-color[:,:,2])-(clean[:,:,0]-clean[:,:,2]))),
            100*areas(((color.max(axis=2)>.996)&(clean.max(axis=2)<.985)).astype('f4')),
            255*(areas(abs(y-l))-neutral),
        ],axis=1)
        results.append(result)
    return strata,np.stack(results),areas(base.max(axis=2))
def summarize(group,results,bright):
    data=[]
    for j in range(12):
        if j<10:
            use=group==j
            if use.sum()<22:use=(group%5)==(j%5)
        elif j==10:use=bright>.73
        else:use=(bright>.56)&(group<5)
        assert use.any()
        # Robust winsorised mean across tiles with floors on denominators.
        a=results[:,use,:]
        v=np.clip(a,np.percentile(a,5,axis=1,keepdims=True),np.percentile(a,95,axis=1,keepdims=True))
        data.append((int(use.sum()),v.mean(axis=1)))
    return data
def cache(k,lab=LAB):
    path=lab/(k+'-metrics.npz')
    if not np.array_equal(np.loadtxt(lab/k/'settings.txt'),GRID):
        raise ValueError('response grid mismatch')
    # The two neutral frames are deliberately identical across sweeps.
    # Key every measurement, including the non-neutral controls in between.
    digest=hashlib.sha256(Path(__file__).read_bytes())
    for name in ['frame.rgba16','strata.f32','settings.txt']+[f'test{i+1}.rgb16' for i in range(len(GRID))]:
        digest.update((lab/k/name).read_bytes())
    code=digest.hexdigest()
    if path.exists():
        f=np.load(path)
        if f['hash'].item()==code:return [f[n] for n in ['strata','metrics','bright']]
    x=parse(k,lab)
    np.savez(path,hash=code,strata=x[0],metrics=x[1],bright=x[2])
    return x
if __name__=='__main__':
    for name in ['fit','holdout']:
        metrics=cache(name)
        rows=summarize(*metrics)
        print(name,'blocks',np.bincount(metrics[0]),flush=True)
        for j,(n,resp) in enumerate(rows):
            print(j,n,'range coherent,HF,MF,mean,noise,color,clip,retreat:',resp.min(axis=0).round(2),resp.max(axis=0).round(2),flush=True)
