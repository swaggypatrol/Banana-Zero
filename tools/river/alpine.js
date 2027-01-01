// Optional measured surfaces and outdoor illumination for the River test.
import * as T from 'three';
import { HDRLoader } from 'three/addons/loaders/HDRLoader.js';

const file = name => '/assets/alpine/'+name;
const loader=new T.TextureLoader();
async function surface(name,res) {
    const [map,normalMap,arm]=await Promise.all(['diff','nor_gl','arm'].map(
        k=>loader.loadAsync(file(name+'_'+k+'_'+res+'.jpg'))));
    for (const t of [map,normalMap,arm]) {
        t.wrapS=t.wrapT=T.RepeatWrapping;
        t.anisotropy=8;
    }
    map.colorSpace=T.SRGBColorSpace;
    arm.channel=0;
    return new T.MeshStandardMaterial({map,normalMap,aoMap:arm,roughnessMap:arm,
        aoMapIntensity:.83,normalScale:new T.Vector2(.83,.83)});
}

// An atlas of needle sprays, with a separate seed so terrain placement
// stays identical across the reference and the measured-material shots.
function frond(random) {
    const canvas=document.createElement('canvas');
    canvas.width=768;canvas.height=512;
    const ctx=canvas.getContext('2d');
    function twig(x,y,u,v,thick,color) {
        ctx.strokeStyle=color;ctx.lineWidth=thick;
        ctx.beginPath();ctx.moveTo(x,y);ctx.lineTo(u,v);ctx.stroke();
    }
    for(let k=0;k<5;k++){
        const angle=(k-2)*.44;
        const x=384,y=484;
        const dx=Math.sin(angle)*395,dy=-Math.cos(angle)*410;
        twig(x,y,x+dx,y+dy,5,'#685134');
        for(let j=0;j<22;j++){
            const p=.13+.83*j/22, a=angle+(j%2?1:-1)*(.46+.6*random());
            const len=24+(1-p)*125*(.42+.58*random());
            const bx=x+dx*p,by=y+dy*p;
            const ux=Math.sin(a),uy=-Math.cos(a);
            twig(bx,by,bx+ux*len,by+uy*len,2.6,'#514d25');
            for(let m=0;m<60;m++){
                const r=m/60, b=a+(m%2?1:-1)*(.37+random());
                const px=bx+r*ux*len,py=by+r*uy*len;
                const s=8+random()*21;
                const intensity=Math.floor(55+90*r+34*random());
                twig(px,py,px+s*Math.sin(b),py-s*Math.cos(b),1.5+random()*2,
                    'rgb('+Math.floor(intensity*.76)+','+intensity+','+Math.floor(intensity*.43)+')');
            }
        }
    }
    const map=new T.CanvasTexture(canvas);
    map.colorSpace=T.SRGBColorSpace;map.anisotropy=4;
    return map;
}
export function pines(scene,branches){
    let seed=811;
    const rnd=()=> (seed=Math.imul(1664525,seed)+1013904223>>>0)/4294967296;
    const map=frond(rnd);
    const mat=new T.MeshStandardMaterial({map,side:T.DoubleSide,alphaTest:.33,roughness:.87});
    // Cluster cards in radial whorls. Every visible needle writes actual
    // depth, including the shadow and mirror passes.
    const geo=new T.PlaneGeometry(1,1,2,3);
    const a=geo.attributes.position;
    for(let i=0;i<a.count;i++){
        const t=a.getY(i)+.5;
        a.setXYZ(i,a.getX(i)*(.64+.48*t),t,.12*Math.sin(t*Math.PI));
    }
    geo.computeVertexNormals();
    const group=new T.InstancedMesh(geo,mat,branches.length*14);
    const o=new T.Object3D();
    let i=0;
    for(const [x,y,z,r,h,,angle,tint] of branches){
        const count=z< -36?5:14;
        for(let j=0;j<count;j++){
            const az=angle+j*2.39996, slope=.78+rnd()*1.24;
            o.position.set(x,y-h*.25+h*.59*rnd(),z);
            o.rotation.set(slope,az,(rnd()-.5)*.86,'YXZ');
            o.scale.set(r*(.81+rnd()*.61),r*(1.08+.68*rnd())+.19*h,1);
            o.updateMatrix();
            group.setMatrixAt(i,o.matrix);
            const c=.72+1.42*tint.g+rnd()*.83;
            group.setColorAt(i++,new T.Color(c*.77,c*.94,c*(1.07+rnd()*.54)));
        }
    }
    group.count=i;group.castShadow=group.receiveShadow=true;scene.add(group);
}
export function boulder(){
    const g=new T.IcosahedronGeometry(1,6), a=g.attributes.position;
    for(let i=0;i<a.count;i++){
        const x=a.getX(i),y=a.getY(i),z=a.getZ(i);
        const f=1+.09*Math.sin(x*4+y*2)*Math.cos(z*4-y)
                 +.036*Math.sin(x*11-z*6)*Math.cos(y*8+z*5);
        const flatten=v=>Math.sign(v)*Math.pow(Math.abs(v),.82);
        a.setXYZ(i,flatten(x)*f,flatten(y)*f,flatten(z)*f);
    }
    g.computeVertexNormals();
    return g;
}
export function ground(o,m,scale,amount) {
    const g=o.geometry,p=g.attributes.position,uv=[];
    for(let i=0;i<p.count;i++)uv.push(p.getX(i)/scale,(p.getZ(i)-p.getY(i)*.67)/scale);
    g.setAttribute('uv',new T.Float32BufferAttribute(uv,2));
    m.vertexColors=true;m.color.setRGB(amount,amount,amount);
    o.material=m;
}
export async function loadSurfaces() {
    const [stone,bark,floor,cliff]=await Promise.all([surface('rock_boulder_dry','2k'),
        surface('pine_bark','1k'),surface('forest_floor','1k'),surface('rock_face_03','2k')]);
    for(const t of [bark.map,bark.normalMap,bark.aoMap]) t.repeat.set(1,4);
    stone.onBeforeCompile=s=>{
        s.vertexShader='varying float riverHeight;\n'+s.vertexShader.replace('#include <project_vertex>',
            '#include <project_vertex>\nriverHeight=(instanceMatrix*vec4(transformed,1.)).y;');
        s.fragmentShader='varying float riverHeight;\n'+s.fragmentShader
            .replace('#include <color_fragment>', '#include <color_fragment>\nfloat dry=smoothstep(.04,.29,riverHeight+.13*diffuseColor.r); diffuseColor.rgb*=mix(.21,.68,dry);')
            .replace('#include <roughnessmap_fragment>', '#include <roughnessmap_fragment>\nroughnessFactor*=mix(.32,1.,dry);');
    };
    return {stone,bark,floor,cliff};
}

export async function illuminate(scene,sky,key,sun,dusk) {
    const name=dusk?'qwantani_dusk_2_puresky':'kloofendal_48d_partly_cloudy_puresky';
    const hdr=await new HDRLoader().loadAsync(file(name+'_4k.hdr'));
    // A separate direct source casts shadows. Bound the sun's radiance
    // in the environment to avoid counting the solar disc twice.
    const data=hdr.image.data, cap=T.DataUtils.toHalfFloat(dusk?4:2.75);
    for(let i=0;i<data.length;i++) if(data[i]>cap)data[i]=cap;
    hdr.mapping=T.EquirectangularReflectionMapping;
    hdr.wrapS=T.RepeatWrapping;
    scene.environment=hdr;
    scene.environmentIntensity=dusk?.21:.40;
    const elevation=dusk?.276:.47;
    const az=-1.89;
    sun.set(Math.cos(az)*Math.cos(elevation),Math.sin(elevation),Math.sin(az)*Math.cos(elevation));
    const rotation=((dusk?.60376:.59497)-.5)*Math.PI*2-az;
    scene.environmentRotation.y=-rotation;
    key.position.copy(sun).multiplyScalar(85).add(key.target.position);
    key.intensity=dusk?2.25:4.35;
    key.shadow.mapSize.set(4096,4096);
    key.shadow.camera.updateProjectionMatrix();
    scene.fog.density=dusk?.008:.0053;
    scene.fog.color.set(dusk?0xecac90:0xb7cee4);
    for(const o of scene.children) if(o.isHemisphereLight)o.intensity=dusk?.14:.26;
    sky.material=new T.ShaderMaterial({
        side:T.BackSide,depthWrite:false,
        uniforms:{env:{value:hdr},sun:{value:sun},rotationY:{value:rotation},
            gain:{value:dusk?.41:.79},stretch:{value:dusk?1:Math.tan(.836)/Math.tan(elevation)},
            solar:{value:dusk?new T.Vector3(1,.47,.15):new T.Vector3(1,.872,.68)}},
        vertexShader:'varying vec3 ray;void main(){ray=position;gl_Position=projectionMatrix*modelViewMatrix*vec4(position,1.);}',
        fragmentShader:`varying vec3 ray; uniform vec3 sun,solar; uniform sampler2D env;
        uniform float gain,rotationY,stretch;
        void main(){
            vec3 d=normalize(ray);
            vec2 uv=vec2(.5+(atan(d.z,d.x)+rotationY)*.159154943,
                         .5+atan(max(.001,d.y)*stretch,length(d.xz))*.318309886);
            vec3 c=texture2D(env,uv).rgb*gain;
            c=pow(c,vec3(1.1))*vec3(.90,.98,1.01);
            float theta=length(d-sun);
            float aa=max(fwidth(theta),.0001);
            float disc=1.-smoothstep(.00465-aa*.6,.00465+aa*.6,theta);
            c+=solar*(42.*disc+.72*exp(-theta*29.)+.115*exp(-theta*5.));
            gl_FragColor=vec4(c,1.);
        }`
    });
}


export function tuft(){
    const g=new T.BufferGeometry(),p=[],c=[],ix=[];
    for(let j=0;j<7;j++){
        const az=j*2.4,x=Math.sin(az),z=Math.cos(az),h=.53+.27*Math.cos(17*j);
        const a=p.length/3;
        for(let k=0;k<=3;k++){
            const u=k/3,r=.35+u*u*(1.5+1.65*Math.sin(j*51)),w=.36*(1-u);
            for(const side of [-1,1]){
                p.push(x*r+side*z*w,u*h-.42,z*r-side*x*w);
                c.push(.14+u*.92,.2+u*.72,.12+u*.38);
            }
            const v=a+k*2;
            if(k)ix.push(v-2,v-1,v,v,v-1,v+1);
        }
    }
    g.setAttribute('position',new T.Float32BufferAttribute(p,3));
    g.setAttribute('color',new T.Float32BufferAttribute(c,3));g.setIndex(ix);
    g.computeVertexNormals();return g;
}
