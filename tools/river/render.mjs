import { createRequire } from 'node:module';
import { dirname,join,resolve,sep } from 'node:path';
import { fileURLToPath } from 'node:url';
import { existsSync } from 'node:fs';

const [work,dir,json] = process.argv.slice(2), config = JSON.parse(json);
const source=dirname(fileURLToPath(import.meta.url));
const require=createRequire(join(work,'package.json'));
const {chromium}=require('playwright-core');
const three=join(work,'node_modules','three');
const browser=await chromium.launch({channel:'msedge',headless:true,
    args:['--disable-background-networking','--no-first-run','--disable-sync','--disable-extensions']});
const errors=[];
try {
    const page=await browser.newPage({acceptDownloads:true,serviceWorkers:'block'});
    page.on('pageerror',error=>errors.push(error.message));
    page.on('console',msg=>{if(msg.type()==='error')errors.push(msg.text());});
    // Serve just this test's files inside the private browser context. No HTTP server.
    await page.route('**/*',async route=>{
        const u=new URL(route.request().url());
        if(u.origin!=='http://river.test')return route.abort();
        const p=u.pathname;
        if(p==='/')return route.fulfill({contentType:'text/html',body:`<!doctype html>
          <script type="importmap">{"imports":{"three":"/three/build/three.module.js","three/addons/":"/three/examples/jsm/"}}</script>
          <script type="module" src="/${config.shot==='portraits'?'cards':'scene'}.js"></script>`});
        const root=p.startsWith('/three/')?three:p.startsWith('/assets/')?join(work,'assets'):source;
        const path=resolve(root,p.split('/').slice(root===source?1:2).join('/'));
        if(!path.startsWith(root+sep)||!existsSync(path))return route.fulfill({status:404,body:''});
        return route.fulfill({path});
    });
    await page.addInitScript(cfg=>{window.config=cfg;
        window.addEventListener('unhandledrejection',e=>window.failure=String(e.reason));
        window.addEventListener('error',e=>window.failure=e.message);
    },config);
    await page.goto('http://river.test/');
    await page.waitForFunction(()=>window.ready||window.failure,null,{timeout:25000});
    const failure=await page.evaluate(()=>window.failure);
    if(failure)throw Error(failure);
    for(let i=0;i<config.count;i++){
        const [dl,url]=await Promise.all([page.waitForEvent('download'),page.evaluate(i=>window.draw(i),i)]);
        await dl.saveAs(join(dir,i+'.riv'));
        await page.evaluate(url=>URL.revokeObjectURL(url),url);
        await dl.delete();
        if(errors.length)throw Error(errors.join('\n'));
    }
}finally{
    await browser.close();
    if(errors.length)console.error(errors);
}
