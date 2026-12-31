"""Offline summary of Banana-Zero's UICorrection measurements. No image or path output."""
from collections import Counter
import argparse
from pathlib import Path
import json
import re
import sys

def summary(path):
    stats=Counter()
    roles=set()
    slots=set()
    notice=0
    exact=None
    last_recorded=0
    fallbacks=[]
    time_span=[]
    version="unknown"
    resolution=None
    gpu=[]
    nr=None
    active=False
    for line in Path(path).read_text(encoding='utf-8',errors='replace').splitlines():
        if 'dlssnr ' in line and ', built' in line:
            version=line.split('dlssnr ',1)[1].split(',',1)[0]
        pairs={k:int(v) for k,v in re.findall(r'\b([A-Za-z]+)=(\d+)',line)}
        sec=re.match(r'\s*(\d+\.\d+)',line)
        if 'UI fallback:' in line:
            fallbacks.append(line.split("UI fallback: ",1)[-1].split(' (serial=')[0])
            active=False
        if 'UI native:' in line and pairs.get('UICorrection')==1:
            active=True
            notice+=1
            last_recorded=max(last_recorded,pairs.get('applied',0))
            if 'binding=' in line:roles.add(line.split('binding=',1)[1].split()[0])
            else:roles.add('packed')
            shape=re.search(r'\b(\d+x\d+) (HDR10 PQ|scRGB|SDR)\b',line)
            if shape:resolution=shape[0]
            slots.add(pairs.get('role'))
        if 'UI totals:' in line:
            exact=pairs.get('nativeCalls')
        if 'UI pixels:' in line and pairs.get('applied')==1:
            if sec:time_span.append(float(sec[1]))
            stats['samples']+=1
            stats['visibleSamples']+=pairs.get('changed',0)>0
            stats['samplesWithUi']+=int(pairs.get('translucent',0)+pairs.get('opaque',0)>0)
            for key in ('clear','match','opaque','nearOpaque','translucent','midChange','changed','bright',
                        'alphaErr','uiErr','solidErr','brightErr','bad'):
                stats[key]+=pairs.get(key,0)
            if pairs.get('changed',0):
                stats['visibleOpaque']+=pairs.get('opaque',0)
                stats['visibleAlmostOpaque']+=pairs.get('nearOpaque',0)
        total=re.search(r'totals: .*?NR (\d+) frames, (\d+) skipped.*?, (\d+) failed',line)
        if total:nr={'frames':int(total[1]),'skipped':int(total[2]),'failures':int(total[3])}
        timing=re.search(r'the pass ([.\d]+) ms .*?\(the model ([.\d]+) ms\)',line)
        if timing and active and 'FG 11 ' in line and 'RR 13 ' in line and '0 skipped, the model' in line:
            gpu.append([float(timing[1]),float(timing[2])])
    return dict(build=version,display=resolution,roles=sorted(slots),bindings=sorted(roles),
                selectedLogLines=notice,nativeCalls=exact,nativeCallsLowerBound=exact or last_recorded,
                sampledSeconds=[min(time_span),max(time_span)] if time_span else [],
                counters=dict(stats),fallbacks=fallbacks,lastReportedAllStages=nr,
                recentGpuMsPassAndModel=gpu[-3:])

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log",nargs="?",default="dlssnr.log")
    parser.add_argument("--require-visible",action="store_true")
    opt=parser.parse_args()
    data=summary(opt.log)
    print(json.dumps(data,indent=2))
    c=data['counters']
    if any(c.get(key) for key in ('alphaErr','uiErr','solidErr','brightErr')):
        return 1
    if opt.require_visible and not c.get('visibleSamples'):return 2
    return 0
if __name__=='__main__':sys.exit(main())
