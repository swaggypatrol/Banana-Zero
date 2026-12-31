"""Verify original 4K readbacks, PNG checksums and HDR code values, without re-encoding."""
from pathlib import Path
from struct import unpack_from
import sys, zlib
import numpy as np
w,h=3840,2160
lab=Path(sys.argv[1])
scenes=[("Face","pg1",1),("Base","pg1",2),("Trail","wt1",1),("Lake","wt1",2),("Pines","wt1",3)]
count=0
for scene,game,shot in scenes:
    buf=lab/"live"/game/"review"/(str(shot)+".pq10")
    original=np.memmap(buf,mode="r",dtype="<u4",shape=(4,h,w))
    for layer,key in enumerate("OABC"):
        for pq in (True,False):
            path=lab/"proof"/scene/(key+("-HDR" if pq else "")+".png")
            data=path.read_bytes()
            assert data[:8]==b"\x89PNG\r\n\x1a\n"
            at=8
            chunks={}
            while at<len(data):
                n,kind=unpack_from(">I4s",data,at)
                assert zlib.crc32(data[at+4:at+8+n])==unpack_from(">I",data,at+8+n)[0]
                chunks.setdefault(kind,[]).append(data[at+8:at+8+n])
                at+=n+12
            assert at==len(data) and kind==b"IEND"
            assert unpack_from(">IIBB",chunks[b"IHDR"][0]) == (w,h,16 if pq else 8,2)
            raw=zlib.decompress(b"".join(chunks[b"IDAT"]))
            assert len(raw)==h*(1+w*(6 if pq else 3))
            if pq:
                assert chunks[b"cICP"]==[bytes([9,16,0,1])]
                q=np.frombuffer(raw,"u1").reshape(h,-1)
                assert np.max(q[:,0])==0
                chan=q[:,1:].copy().view(">u2").reshape(h,w,3)
                for c in range(3):
                    assert np.array_equal(chan[:,:,c]>>6,(original[layer]>>(10*c))&1023)
                    assert np.array_equal((chan[:,:,c].astype(np.uint32)*1023+32767)//65535,chan[:,:,c]>>6)
            count+=1
    print(scene,"OK",count,flush=True)
print("PASS",count,"4K images. All 10-bit PQ pixels round trip exactly.")
