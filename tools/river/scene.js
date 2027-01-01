import * as T from 'three';
import { GLTFLoader } from 'three/addons/loaders/GLTFLoader.js';

// Lee Perry-Smith, Infinite 3D head scan, CC BY 3.0, via three.js r180.
const { w, h, shot, start, light, pan, pulse } = window.config;
const alpine = window.config.terrain && window.config.terrain!=='classic' ? await import('./alpine.js') : null;
const surfaces = alpine ? await alpine.loadSurfaces() : null;
let seed = 74189;
const rnd = () => (seed = Math.imul(1664525, seed) + 1013904223 >>> 0) / 4294967296;
const {cos, sin, abs, max, min, exp, pow, floor, PI} = Math;
const V = (x,y,z) => new T.Vector3(x,y,z);
const rgb = c => new T.Color(c);
const sun = V(-.32, light==='dusk'?.31:.59, -.84).normalize();
const renderer = new T.WebGLRenderer({ antialias:false, powerPreference:'high-performance' });
renderer.setSize(w,h,false);
renderer.shadowMap.enabled = true;
renderer.shadowMap.type = T.PCFSoftShadowMap;
const scene = new T.Scene(), camera = new T.PerspectiveCamera(180/PI,w/h,.1,1000);
const haze = light==='dusk'?0xec9991:0xb9d2da;
scene.fog = new T.FogExp2(haze,.007);
const key = new T.DirectionalLight(light==='dusk'?0xffaa64:0xffebc4,light==='dusk'?2.1:3.4);
key.position.copy(sun).multiplyScalar(85);
key.position.z -= 9;
key.target.position.z = -9;
Object.assign(key.shadow.camera,{left:-24,right:24,bottom:-24,top:24,near:1,far:160});
key.shadow.mapSize.set(2048,2048);
key.shadow.normalBias=.016; key.shadow.bias=-.00014; key.castShadow=true;
const lamp = new T.PointLight(0xffab54,0,8);
lamp.position.set(1,1.7,5);
scene.add(key,key.target,lamp,new T.HemisphereLight(0xd9edff,0xc2aa81,light==='dusk'?.68:1.24));
function mesh(g,m,p=V(0,0,0)){
    const o=new T.Mesh(g,m);
    o.position.copy(p); o.castShadow=o.receiveShadow=true;
    scene.add(o); return o;
}
const material = (color,opts={})=>new T.MeshStandardMaterial({color,...opts});
const noise = `
float hash(vec2 p){
    vec3 a=fract(vec3(p.xyx)*vec3(.1031,.103,.0973));
    a+=dot(a,a.yzx+33.33);
    return fract((a.x+a.y)*a.z);
}
float noise2(vec2 p){
    vec2 f=fract(p), i=floor(p); f=f*f*(3.-2.*f);
    return mix(mix(hash(i),hash(i+vec2(1,0)),f.x),
               mix(hash(i+vec2(0,1)),hash(i+1.),f.x),f.y);
}
float fbm(vec2 v){
    float n=0.,a=.5;
    for(int i=0;i<5;++i){n+=a*noise2(v);v=mat2(1.71,-1.19,1.19,1.71)*v+8.9;a*=.5;}
    return n;
}`;
const sky = mesh(new T.SphereGeometry(350,48,24),new T.ShaderMaterial({
    side:T.BackSide, depthWrite:false, uniforms:{sun:{value:sun},haze:{value:rgb(haze)}},
    vertexShader:`varying vec3 ray;
    void main(){ray=position;gl_Position=projectionMatrix*modelViewMatrix*vec4(position,1.);}`,
    fragmentShader:noise+`
    varying vec3 ray; uniform vec3 sun,haze;
    void main(){
        vec3 d=normalize(ray);
        float k=max(dot(d,sun),0.);
        vec3 c=mix(haze,vec3(.05,.20,.42),smoothstep(-.03,.68,d.y));
        float clouds=fbm(d.xz/max(.08,d.y)*1.65);
        c=mix(c,vec3(1.32,1.22,1.1),smoothstep(.49,.75,clouds)*smoothstep(.02,.22,d.y));
        gl_FragColor=vec4(c+vec3(1,.74,.4)*(.45*pow(k,14.)+2.*pow(k,320.)+24.*smoothstep(.99977,.99988,k)),1.);
    }`}));
sky.castShadow=false; sky.renderOrder=-100;
if(window.config.terrain==='alpine')await alpine.illuminate(scene,sky,key,sun,light==='dusk');
function hash(x,y){
    let n=Math.imul(x,1597334677)^Math.imul(y,3812015801);
    n=Math.imul(n^n>>>15,2246822519);
    return ((n^n>>>13)>>>0)/4294967296;
}
function n(x,z) {
    const i=floor(x), j=floor(z), u=x-i,v=z-j,a=u*u*(3-2*u),b=v*v*(3-2*v);
    return (1-b)*((1-a)*hash(i,j)+a*hash(i+1,j))+b*((1-a)*hash(i,j+1)+a*hash(i+1,j+1));
}
const axis=z=>2.2*sin(.19*z)+.065*z-1.32;
const width=z=>3.5+.50*cos(.35*z)+.012*abs(z);
function height(x,z){
    const bank=abs(x-axis(z))-width(z);
    const uplift=max(0,bank-.7);
    return bank*.45 + .12*sin(z*2.3)+.35*(n(x*1.4,z*1.4)-.5)+uplift*(.72*n(x*.15,z*.15)+.17*n(x,z))+
           1.04*exp(-((x-2.02)**2+(z-3)**2)/1.65);
}
function grid(nx,nz,fn){
    const pos=[],colors=[],ix=[],c=new T.Color();
    for(let j=0;j<=nz;j++) for(let i=0;i<=nx;i++){
        pos.push(...fn(i/nx,j/nz,c)); colors.push(c.r,c.g,c.b);
        const a=j*(nx+1)+i;
        if(i&&j)ix.push(a-nx-2,a-nx-1,a,a-nx-2,a,a-1);
    }
    const g=new T.BufferGeometry();
    g.setAttribute('position',new T.Float32BufferAttribute(pos,3));
    g.setAttribute('color',new T.Float32BufferAttribute(colors,3));
    g.setIndex(ix);g.computeVertexNormals();
    return mesh(g,material(0xffffff,{vertexColors:true,roughness:.89}));
}
const bed=grid(240,280,(u,v,c)=>{
    const x=(u-.5)*(46+v*105),z=11-99*pow(v,1.65),y=height(x,z);
    c.set(y<.25?0x65564c:0x766d50).lerp(rgb(0x475721),min(1,max(0,y*1.5))*n(x,z)).multiplyScalar(.6+.7*n(4*x,4*z));
    return [x,y,z];
});
const peaks=grid(450,170,(u,v,c)=>{
    const x=(u-.5)*390,z=-46-165*v;
    let ridge=0;
    for(let a=1;a<=64;a*=2)ridge+=(1-abs(2*n(.022*x*a,z*.018*a)-1))/a;
    const y=-8+min(1,v*3.3)*(11+16*ridge+30*exp(-((x-14)**2/1500+(z+136)**2/1100))+13*sin(x*.066));
    c.set(0x495462).lerp(rgb(0xf0f6ff),max(0,min(1,(y-34-12*n(x*.12,z*.1))*.26))).multiplyScalar(.58+.78*ridge);
    return [x,y,z];
});
peaks.castShadow=false;
if(alpine) {
    alpine.ground(bed,surfaces.floor,2.9,1.53);
    alpine.ground(peaks,surfaces.cliff,24,3.2);
}
function batch(g,m,items,shadow=true){
    if(!alpine && (items===stones || items===branches)) m.onBeforeCompile=shader=>{
        shader.vertexShader='varying vec3 stonePos;\n'+shader.vertexShader.replace('#include <project_vertex>',
            '#include <project_vertex>\nstonePos=(instanceMatrix*vec4(transformed,1.)).xyz;');
        shader.fragmentShader='varying vec3 stonePos;\n'+noise+'\n'+shader.fragmentShader.replace('#include <color_fragment>',
            '#include <color_fragment>\n'+(items===stones?
            'vec2 uvRock=stonePos.xz+stonePos.y*vec2(.61,1.1);float grain=fbm(uvRock*13.)*.67+.33*fbm(stonePos.xy*23.);diffuseColor.rgb*=(.36+1.15*grain)*(.81+.29*smoothstep(.1,.49,noise2(uvRock*vec2(4.,23.)+grain)));':
            'float leaf=noise2(stonePos.xz*31.+stonePos.y*34.);if(leaf<.31)discard;diffuseColor.rgb*=.44+1.03*leaf;'));
    };
    m.customProgramCacheKey=()=>items===stones?'rock':items===branches?'pine':'base';
    const group=new T.InstancedMesh(g,m,items.length),o=new T.Object3D();
    items.forEach(([x,y,z,sx,sy,sz,rot,tint,tilt=0],i)=>{
        o.position.set(x,y,z);o.scale.set(sx,sy,sz);o.rotation.set(tilt,rot,0);o.updateMatrix();
        group.setMatrixAt(i,o.matrix);group.setColorAt(i,tint);
    });
    group.castShadow=shadow;group.receiveShadow=true;scene.add(group);
}
const trunks=[],branches=[],stones=[],grass=[];
for(let i=0;i<1340;i++){
    const z=6-rnd()*89,x=axis(z)+(i%2?1:-1)*(width(z)+1.38+rnd()*(12-.3*z)), y=height(x,z);
    if(y<.42 || z>0 && abs(x)<6) continue;
    const t=(1.2+4.7*rnd())*(1+.04*y);
    trunks.push([x,y+t*.44,z,t*.018,t*.95,t*.018,0,rgb(0x453427)]);
    const tint=rgb(i%3?0x234839:0x49622e).multiplyScalar(.52+.68*rnd());
    for(let k=0;k<7;k++){
        const r=t*(.151-.016*k)*(.72+.32*rnd());
        branches.push([x,y+t*(.36+.093*k),z,r,t*(.43-.026*k),r,rnd()*PI,tint.clone().multiplyScalar(.68+.08*k)]);
    }
}
const pine=new T.ConeGeometry(1,1,22,3),p=pine.attributes.position;
for(let i=0;i<p.count;i++){
    const k=.54+.59*rnd(); p.setXYZ(i,p.getX(i)*k,p.getY(i)+rnd()*.13,p.getZ(i)*k);
}
pine.computeVertexNormals();
if(alpine){
    for(const t of trunks)t[7].setRGB(1,1,1);
    batch(new T.CylinderGeometry(.31,1,1,9),surfaces.bark,trunks);
    alpine.pines(scene,branches);
} else {
batch(new T.CylinderGeometry(.55,1,1,6),material(0xffffff),trunks);
batch(pine,material(0xffffff,{flatShading:true,side:T.DoubleSide}),branches);
}
for(let i=0;i<1340;i++){
    const z=8-48*rnd(),x=axis(z)+(i%2?1:-1)*(width(z)+rnd()*4-1.8),y=height(x,z);
    const r=.045+.96*pow(rnd(),3);
    if(z>2 && x>1 && x<2.9 && z<4.2)continue;
    stones.push([x,y-.08,z,1.25*r,r*(.4+rnd()),r,rnd()*PI,rgb(y<.17?0x534a43:0x827566).multiplyScalar(.45+.78*rnd()),rnd()]);
}
if(alpine){
    for(const t of stones) {
        const brightness=t[7].r;
        t[7].setRGB(.31+brightness*3.9,.34+brightness*3.71,.38+brightness*3.43);
    }
    batch(alpine.boulder(),surfaces.stone,stones);
} else batch(new T.DodecahedronGeometry(1,1),material(0xffffff,{flatShading:true,roughness:.58}),stones);
for(let i=0;i<21000;i++){
    const z=8-30*rnd(),x=axis(z)+(i%2?1:-1)*(width(z)+rnd()*5),y=height(x,z);
    if(y<.14)continue;
    grass.push([x,y+.1,z,.024,.18+.4*rnd(),.015,rnd()*6,rgb(i%6?0x819538:0xefab36).multiplyScalar(.35+rnd()),rnd()-.5]);
}
if(alpine)for(const blade of grass) {
    blade[1]-=.067; blade[7].multiplyScalar(.86);
}
if(alpine)batch(alpine.tuft(),material(0xffffff,{side:T.DoubleSide,vertexColors:true}),grass,false);
else batch(new T.ConeGeometry(1,1,3),material(0xffffff),grass,false);
const mirror = new T.PerspectiveCamera();
const reflection = new T.WebGLRenderTarget(min(w,1280),min(h,720),{type:T.HalfFloatType});
const reflected = new T.Matrix4();
const water = mesh(new T.PlaneGeometry(96,110).rotateX(-PI/2),new T.ShaderMaterial({
    uniforms:{ reflection:{value:reflection.texture},reflected:{value:reflected},sun:{value:sun},clock:{value:0}},
    vertexShader:`varying vec3 world;
    void main(){world=(modelMatrix*vec4(position,1.)).xyz;
        gl_Position=projectionMatrix*viewMatrix*vec4(world,1.);}`,
    fragmentShader:noise+`
    uniform sampler2D reflection; uniform mat4 reflected;
    uniform float clock; uniform vec3 sun; varying vec3 world;
    void main(){
        vec2 p=world.xz;
        float dist=length(cameraPosition-world);
        float center=2.2*sin(.19*p.y)+.065*p.y-1.32;
        float bank=3.5+.50*cos(.35*p.y)+.012*abs(p.y)-abs(p.x-center);
        vec2 river=vec2(p.x-.7*center,p.y-clock*.64);
        vec2 s=river*vec2(3.,7.);
        float ripple=fbm(s+clock*.4)+.6*fbm(s*.26-clock*.2);
        vec3 normal=normalize(vec3(-dFdx(ripple)*.0025/max(.0001,length(dFdx(p))),1.,
                                   -dFdy(ripple)*.008/max(.0001,length(dFdy(p)))));
        normal.xz+=vec2(noise2(s*.23)-.5,ripple-.77)*vec2(.135,.19);
        normal=normalize(normal);
        vec3 view=normalize(cameraPosition-world);
        float f=.026+.92*pow(1.-clamp(dot(normal,view),0.,1.),5.);
        vec4 screen=reflected*vec4(world,1.);
        vec2 uv=screen.xy/screen.w*.5+.5+normal.xz*vec2(.065,.32);
        vec3 refl=texture2D(reflection,clamp(uv,.002,.998)).rgb;
        vec3 bed=mix(vec3(.21,.148,.075),vec3(.018,.082,.071),smoothstep(-.6,2.8,bank));
        bed*=.5+.94*fbm(p*9.+normal.xz*4.);
        float glint=max(dot(reflect(-view,normal),sun),0.);
        vec3 c=mix(bed,refl,f)+vec3(1,.86,.7)*(12.*pow(glint,1100.)+.35*pow(glint,90.));
        c+=vec3(.46,.54,.54)*smoothstep(.94,1.12,ripple)*(1.-smoothstep(.1,1.4,bank));
        gl_FragColor=vec4(mix(c,vec3(.54,.65,.73),smoothstep(20.,120.,dist)),1.);
    }`}),V(0,0,-42));
water.castShadow=false;
const tex=new T.TextureLoader();
const [gltf,skin,norm]=await Promise.all([new GLTFLoader().loadAsync('/assets/LeePerrySmith.glb'),
    tex.loadAsync('/assets/Map-COL.jpg'),tex.loadAsync('/assets/Infinite-Level_02_Tangent_SmoothUV.jpg')]);
skin.colorSpace=T.SRGBColorSpace;
let head;
gltf.scene.traverse(o=>{if(o.isMesh)head=o.geometry;});
head.center();
const anchor=V(1.23,1.65,3.58);
const portrait=mesh(head,material(0xffffff,{map:skin,normalMap:norm,normalScale:new T.Vector2(.83,.83),roughness:.61}),anchor);
portrait.scale.setScalar(.126);portrait.rotation.y=-.57;
// Local approximation of skin diffusion. Smooth the surface normals along
// the scan, not the output color. Keep the pore-scale normal for specular.
if (window.config.sss) {
    head.computeBoundingBox();
    const pos=head.attributes.position, normal=head.attributes.normal;
    let broad=normal.clone();
    for(let r=0;r<5;r++){
        const sum=broad.clone();
        for(let j=0;j<head.index.count;j+=3)for(let k=0;k<3;k++){
            const a=head.index.getX(j+k), b=head.index.getX(j+(k+1)%3);
            for(let d=0;d<3;d++) {
                sum.array[a*3+d]+=broad.array[b*3+d];
                sum.array[b*3+d]+=broad.array[a*3+d];
            }
        }
        for(let i=0;i<pos.count;i++){
            const v=V().fromBufferAttribute(sum,i).normalize();
            sum.setXYZ(i,v.x,v.y,v.z);
        }
        broad=sum;
    }
    head.setAttribute('broad',broad);
    portrait.material.onBeforeCompile = s=>{
        s.uniforms.keyDir={value:key.position.clone().sub(key.target.position).normalize()};
        s.uniforms.keyRGB={value:key.color.clone().multiplyScalar(key.intensity)};
        s.vertexShader='attribute vec3 broad; varying vec3 diffusionN; varying vec3 localP;\n'+
            s.vertexShader.replace('#include <begin_vertex>',
                '#include <begin_vertex>\n diffusionN=normalMatrix*broad;localP=position;');
        s.fragmentShader='varying vec3 diffusionN;varying vec3 localP;uniform vec3 keyDir,keyRGB;\n'+
            s.fragmentShader.replace('#include <lights_fragment_end>',`
            #include <lights_fragment_end>
            vec3 L=normalize(mat3(viewMatrix)*keyDir);
            vec3 N=normalize(diffusionN);
            float cosine=dot(N,L);
            vec3 wrap=vec3(.37,.16,.075);
            vec3 dispersed=max(vec3(0.),(cosine+wrap)/(1.+wrap));
            vec3 extra=max(vec3(0.),dispersed-max(0.,dot(normal,L)));
            float ear=smoothstep(1.27,1.85,abs(localP.x))*(1.-smoothstep(.76,1.36,abs(localP.y-.42)));
            float back=pow(max(0.,dot(normalize(vViewPosition),-L)),3.)*max(0.,-cosine);
            reflectedLight.directDiffuse+=keyRGB*(diffuseColor.rgb*extra*.25+
                vec3(.38,.055,.022)*back*(.022+.57*ear));
            `);
    };
}
const fill=new T.DirectionalLight(0xffe7d1,1.4);
fill.position.set(-5,5,4);scene.add(fill);
// Ribbed wool cap and shell. A dark collar gives skin-tone tests a local neutral edge.
const outfit = new T.Group();
outfit.position.copy(anchor);
outfit.rotation.y=portrait.rotation.y;
scene.add(outfit);
function garment(g,m,x,y,z){
    const o=new T.Mesh(g,m);
    o.position.set(x,y,z);
    o.receiveShadow=o.castShadow=true;outfit.add(o);
    return o;
}
function shell(profile,m,z,frequency=0,amount=0){
    const geometry=new T.LatheGeometry(profile.map(([r,y])=>new T.Vector2(r,y)),256);
    const a=geometry.attributes.position;
    for(let i=0;i<a.count;i++){
        const angle=Math.atan2(a.getX(i),a.getZ(i));
        const f=1+amount*(cos(frequency*angle)+.24*sin(frequency*3*angle));
        a.setXYZ(i,a.getX(i)*f,a.getY(i),a.getZ(i)*f*z);
    }
    geometry.computeVertexNormals();
    return garment(geometry,m,0,0,0);
}
const knit=material(0x97412a,{roughness:.95,side:T.DoubleSide});
const hat=shell([[.21,.304],[.228,.334],[.237,.39],[.224,.48],[.196,.532],[.148,.576],[.08,.598],[.001,.604]],knit,1.14,52,.012);
const brim=shell([[.216,.296],[.239,.299],[.244,.31],[.245,.386],[.242,.397],[.226,.398]],
    material(0xbd5531,{roughness:.95,side:T.DoubleSide}),1.14,82,.009);
for(const o of [brim,hat]){o.position.z=-.024;o.scale.z=1.15;o.rotation.z=.04;o.rotation.x=.095;}
const coat=material(0x214140,{roughness:.83,side:T.DoubleSide});
const liner=material(0x202b32,{roughness:.92,side:T.DoubleSide});
shell([[.53,-2.1],[.55,-1.16],[.59,-.72],[.618,-.5],[.586,-.365],[.506,-.292],[.34,-.214],[.232,-.159],[.195,-.134]],coat,.65,12,.017);
shell([[.331,-.29],[.315,-.24],[.293,-.15],[.305,-.086],[.31,-.065],[.294,-.06],[.257,-.13],[.219,-.26]],liner,.92,14,.015).position.y=-.041;
shell([[.312,-.228],[.311,-.167],[.34,-.122],[.327,-.098],[.303,-.11]],coat,.93,14,.018).position.y=-.042;
for(const side of [-1,1]){
    const arm=garment(new T.SphereGeometry(1,40,28),coat,side*.554,-1.02,-.025);
    arm.scale.set(.194,.721,.266);arm.rotation.z=side*.12;
    const strap=garment(new T.TorusGeometry(.373,.057,10,60),liner,side*.393,-.582,-.035);
    strap.rotation.y=PI/2;strap.scale.y=1.21;
}
for(const [offset,r,m] of [[0,.025,liner],[.021,.006,knit]]){
    const seam=new T.CatmullRomCurve3([[.295,-.15],[.292,-.2],[.36,-.31],[.399,-.47],[.377,-.79],[.36,-1.5]]
        .map(([z,y])=>V(0,y,z+offset)));
    garment(new T.TubeGeometry(seam,52,r,8,false),m,0,0,0);
}
garment(new T.BoxGeometry(.031,.067,.018),material(0xaca585,{metalness:.44}),0,-.202,.326);

const color = new T.WebGLRenderTarget(w,h,{type:T.HalfFloatType,depthTexture:new T.DepthTexture(w,h,T.UnsignedIntType)});
const guides = new T.WebGLRenderTarget(w,h,{type:T.HalfFloatType,depthBuffer:false});
const reprojection=new T.Matrix4(), prev=new T.Matrix4();
const fs=new T.Scene(), quadCam=new T.OrthographicCamera(-1,1,1,-1,0,1);
fs.add(new T.Mesh(new T.PlaneGeometry(2,2),new T.ShaderMaterial({
    uniforms:{zMap:{value:color.depthTexture},dim:{value:new T.Vector2(w,h)},previous:{value:reprojection}},
    vertexShader:'void main(){gl_Position=vec4(position.xy,0.,1.);}',
    fragmentShader:`uniform sampler2D zMap;uniform vec2 dim;uniform mat4 previous;
    void main(){
        float z=texelFetch(zMap,ivec2(gl_FragCoord.xy),0).r;
        vec3 ndc=vec3(gl_FragCoord.xy/dim,z)*2.-1.;
        vec4 a=previous*vec4(ndc,1.);
        vec2 motion=(a.xy/a.w-ndc.xy)*dim*vec2(.5,-.5);
        gl_FragColor=vec4(floor(z*1024.),fract(z*1024.),motion);
    }`
})));
const buffer=new Uint16Array(w*h*4);
const render=(cam,target)=>{
    sky.position.copy(cam.position);
    renderer.setRenderTarget(target);
    renderer.render(scene,cam);
};
window.draw = async i=>{
    const frame=start+i, time=frame/60, slide=pan*sin(time*.92);
    const focus=shot==='face'?anchor.clone().add(V(0,.098,0)):shot==='rapids'?V(-1,.12,-3):V(0,5.12,-14);
    camera.position.copy(shot==='face'?V(.56,1.86,4.76):shot==='rapids'?V(-.68,.84,4.5):V(0,1.96,7.35));
    camera.position.x+=slide*(shot==='face'?.28:1);
    camera.lookAt(focus);
    camera.updateMatrixWorld();
    const vp=new T.Matrix4().multiplyMatrices(camera.projectionMatrix,camera.matrixWorldInverse);
    if(i>0 && pan)reprojection.multiplyMatrices(prev,vp.clone().invert());
    else reprojection.identity();
    prev.copy(vp);
    lamp.intensity=pulse*(.55+.45*sin(frame*.81));
    mirror.copy(camera);
    mirror.position.y*=-1;
    mirror.lookAt(focus.x,-focus.y,focus.z);
    mirror.updateMatrixWorld();
    reflected.multiplyMatrices(mirror.projectionMatrix,mirror.matrixWorldInverse);
    water.visible=false;
    render(mirror,reflection);
    water.visible=true;
    water.material.uniforms.clock.value=time;
    render(camera,color);
    renderer.setRenderTarget(guides);renderer.render(fs,quadCam);
    if(renderer.getContext().isContextLost()) throw Error('WebGL context lost');
    // WebGL clip z is [-w,w]. The DX12 replay and Streamline use [0,w].
    const toD3D = new T.Matrix4().set(1,0,0,0, 0,1,0,0, 0,0,.5,.5, 0,0,0,1);
    const clip=toD3D.clone().multiply(reprojection).multiply(toD3D.invert());
    const e=camera.matrixWorld.elements;
    const view=new Float32Array([...clip.elements,...clip.clone().invert().elements,
        ...camera.position.toArray(),...e.slice(0,3),...e.slice(4,7),...camera.getWorldDirection(V()).toArray()]);
    const parts=[new Uint32Array([0x32564952,w,h]),view];
    for(const target of [color,guides]){
        renderer.readRenderTargetPixels(target,0,0,w,h,buffer);
        parts.push(new Blob([buffer]));
    }
    const link=document.createElement('a');
    link.href=URL.createObjectURL(new Blob(parts));link.download='frame.riv';
    link.click();
    return link.href;
};
window.ready=true;
