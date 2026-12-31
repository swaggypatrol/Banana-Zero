"""Prepare reproducible in-memory-derived HT response atlases, no frame data in the source archive."""
from pathlib import Path
import json,sys,hashlib,itertools
import numpy as np
BASE=Path(__file__).resolve().parents[1]
N=384
W,H=4*N,3*N
# centres include bright and dark surfaces, soft, polished, rough. No validation tile in the fit.
TRAIN=[('wt',4,755,1156),('wt',4,1510,1000),('wt',4,2790,1630),('wt',4,1128,480),
       ('wt',3,978,724),('wt',3,2225,1740),('wt',3,2510,874),('pg',3,1407,1120),
       ('pg',3,855,1065),('pg',3,2812,1520),('pg',3,1848,440),('pg',3,3440,940)]
CHECK=[('wt',2,673,820),('wt',2,775,1375),('wt',2,2620,670),('wt',2,2636,1620),
       ('pg',2,2325,834),('pg',2,2152,1207),('pg',2,3340,1320),('pg',2,2650,1686),
       ('wt',1,1600,1120),('wt',1,2750,1570),('pg',4,1370,1270),('pg',4,2010,818)]
# Every excitation exactly representable in FP16. Repeat central sample for determinism.
GRID=[(1.,1.,1.)]+[(1.,g,b) for g,b in itertools.product([.84375,.9375,1.,1.0625,1.125],
        [.6875,.8125,.9375,1.,1.09375,1.1875,1.3125,1.40625,1.5]) if (g,b)!=(1.,1.)]+[
        (r,g,b) for r in (.71875,.875) for g,b in ((.84375,.6875),(.9375,.8125),(.9375,1.),(1.,.9375),(1.,1.),(1.,1.1875))]+[(1.,1.,1.)]
def encode(p):
    q=(((p[...,None] >> np.array([0,10,20],dtype='u4'))&1023)/1023)**(32/2523)
    nits=10000*(np.maximum(q-3424/4096,0)/(2413/128-2392/128*q))**(16384/2610)
    # Same primaries, reference white and shoulder as late_colour.hlsli and nr_common.hlsli.
    light=(nits @ np.array([[1.660491,-.587641,-.072850],[-.124550,1.132900,-.008350],[-.018151,-.100579,1.118730]]).T)/203
    rgb=np.maximum(light,0)
    m=rgb.max(axis=2,keepdims=True)
    d=np.maximum(m-.70,0)
    rgb*=np.minimum(1,(.70+.30*d/(d+.30))/np.maximum(m,1e-8))
    return np.where(rgb<=.0031308,12.92*rgb,1.055*rgb**(1/2.4)-.055)
def build(root,name,tiles):
    out=BASE/'lab'/name
    out.mkdir(parents=True, exist_ok=True)
    frame=np.ones((H,W,4),dtype='<f2')
    association=np.zeros((H,W),dtype='f4')
    for idx,(game,i,x,y) in enumerate(tiles):
        cap=np.memmap(root/game/'run'/(str(i)+'.pq10'),dtype='<u4',mode='r',shape=(4,2160,3840))
        cut=cap[:,y-N//2:y+N//2,x-N//2:x+N//2]
        j,k=divmod(idx,4)
        region=np.s_[N*j:N*(j+1),N*k:N*(k+1)]
        frame[region][:,:,:3]=encode(cut[0])
        # RR01 structure only supplies continuous material strata; no supervision from the A/B images.
        association[region]=((cut[3]>>20)&1023)*(2/1023)
    assert np.isfinite(frame).all()
    frame.tofile(out/'frame.rgba16')
    association.tofile(out/'strata.f32')
    (out/'settings.txt').write_text(''.join('%g %.8f %.8f\n'%p for p in GRID))
    print(name,W,H,hashlib.sha256(frame).hexdigest(),len(GRID),np.round(np.percentile(association,[0,10,25,50,75,90,100]),3))
if __name__=='__main__':
    root=Path(sys.argv[1])
    build(root,'fit',TRAIN)
    build(root,'holdout',CHECK)
