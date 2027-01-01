// A flat reference for skin, eyes and hair. No inferred depth or simulated motion.
import * as T from 'three';
const {w,h}=window.config;
const map=await new T.TextureLoader().loadAsync('/assets/portraits.png');
map.colorSpace=T.SRGBColorSpace;
const r=new T.WebGLRenderer(), c=new T.OrthographicCamera(-1,1,1,-1,0,2);
const scene=new T.Scene();
c.position.z=1;
scene.add(new T.Mesh(new T.PlaneGeometry(2,2),new T.MeshBasicMaterial({map})));
const target=new T.WebGLRenderTarget(w,h,{type:T.HalfFloatType});
window.draw=async ()=>{
    r.setRenderTarget(target);r.render(scene,c);
    const pixels=new Uint16Array(w*h*4), guides=new Uint16Array(w*h*4);
    r.readRenderTargetPixels(target,0,0,w,h,pixels);
    for(let i=0;i<guides.length;i+=4) guides[i]=T.DataUtils.toHalfFloat(512);
    const identity=new T.Matrix4().elements;
    const header=new Float32Array([...identity,...identity,0,0,0,1,0,0,0,1,0,0,0,1]);
    const a=document.createElement('a');
    a.href=URL.createObjectURL(new Blob([new Uint32Array([0x32564952,w,h]),header,pixels,guides]));
    a.download='frame.riv';a.click();return a.href;
};
window.ready=true;
