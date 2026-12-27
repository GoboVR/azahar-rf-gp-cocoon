import { DatabaseSync } from 'node:sqlite'
import { readFileSync } from 'node:fs'
import { createHash } from 'node:crypto'
import assert from 'node:assert/strict'
import worker, {purge,valid} from './worker.mjs'
const sql=new DatabaseSync(':memory:')
sql.exec(readFileSync('schema.sql','utf8'))
const db={prepare(q){
 const s=sql.prepare(q)
 return {bind(...args){return {run:()=>({meta:s.run(...args)}),first:()=>s.get(...args),all:()=>({results:s.all(...args)})}}}
}}
const key='a'.repeat(64)
const env={DB:db,ADMIN_SHA256:createHash('sha256').update(key).digest('hex'), LIMIT:{limit:()=>({success:true})}}
const sample={id:crypto.randomUUID(),build:'1.1.0-beta14-gp-32ffb2762-solo',variant:'solo',reason:'native',model:'Test hardware',androidApi:34,ramMiB:4096,game:'0000000000000000',events:'Render.Vulkan.Error.111'}
function req(path,data,token,method=data?'POST':'GET'){
 const body=data?JSON.stringify(data):undefined
 const headers=body?{'Content-Type':'application/json','Content-Length':String(Buffer.byteLength(body))}:{}
 if(token) headers.Authorization='Bearer '+token
 return worker.fetch(new Request('https://test.invalid'+path,{method,headers,body}),env)
}
const post=(data)=>req('/v1/report',data)
for (const q of [0, ...Array.from({length:69},(_,i)=>i+4)]) {
  assert.ok(valid({...sample,Renderer_UseResolutionFactor:String(q/4)}))
}
for (const scale of ['0.5','-1','1.2','1.5000','18.25','19','01','NaN',1.5]) {
  assert.equal((await post({...sample,Renderer_UseResolutionFactor:scale})).status,400)
}
const rows=()=>sql.prepare('SELECT COUNT(*) n FROM reports').get().n
assert.equal((await req('/health')).status,200)
for(const path of ['/api/list','/api/groups','/api/report']) {
 assert.equal((await req(path)).status,401)
 assert.equal((await req(path,null,'b'.repeat(64))).status,401)
}
for(const obj of [{path:'/sdcard/foo'}, {events:'other'}, {id:123}, {build:'bad\n'}, {ramMiB:-1},
 {model:'x'.repeat(5000)}, {constructor:'evil'}, {reason:'anything'}, {game:'xyz'}, {model:'<script>'}])
 assert.equal((await post({...sample,...obj})).status,400)
assert.equal(rows(),0)
const full = {...sample, config:{Renderer_GraphicsAPI:'Vulkan',Core_CPUClockPercentage:'100',
  Renderer_TextureSampling:'SharpBilinear',Renderer_BottomResolutionFactor:'1.25',Renderer_AsyncPresentation:'true'},launchMs:{renderer:54,ready:105},
  lastLoadMs:{kernelGpu:102},timeline:Array.from({length:128},(_,i)=>i+'ms Common.Filesystem.Error.'+(i+1)+'#archive')}
for (const mode of ['GameControlled','NearestNeighbor','Linear','Smart','SharpBilinear']) {
  assert.ok(valid({...sample,config:{Renderer_TextureSampling:mode}}))
}
assert.equal((await post({...sample,config:{Renderer_TextureSampling:'private'}})).status,400)
const size = Buffer.byteLength(JSON.stringify(full))
assert.ok(size>4096 && size<=16384)
for(const length of [16385,16384]){
  const body=JSON.stringify(full).padEnd(length)
  const response=await worker.fetch(new Request('https://test.invalid/v1/report',{method:'POST',body,
    headers:{'Content-Type':'application/json','Content-Length':String(length)}}),env)
  assert.equal(response.status,length===16384?201:400)
}
assert.equal((await post(full)).status,201)
const [stored]=await (await req('/api/list?id='+full.id,null,key)).json()
assert.deepEqual(stored.timeline,full.timeline)
assert.equal((await req('/api/report?id='+full.id,null,key,'DELETE')).status,204)
for (const bad of [{config:{Renderer_PostProcessingShader:'private'}},{config:{Core_UseFastInterp:'path'}},
    {config:{Renderer_FrameLimit:'9999999'}},{config:{Renderer_GraphicsAPI:['OpenGL']}},
    {launchMs:{cpu:-1}},{lastLoadMs:{path:1}},{lastLoadMs:{shutdown:0.5}},{timeline:[...full.timeline,'1ms save.end']},
    {timeline:['1ms PRIVATE.Error.12']},{timeline:['2ms Service.FS.Error.2#path']},
    {timeline:['2ms Core.Error.2 /sdcard/path']},{timeline:['3ms save.begin slot 1']},
    {timeline:[{path:'secret'}]},{timeline:[]},{timeline:null}])
  assert.equal((await post({...sample,...bad})).status,400)
assert.ok(valid({...sample,timeline:['0ms save.begin','100ms save.end','110ms cache.load','112ms hd.mode=6',
  '112ms load.ms=221','212ms decoder.workMs=1.25 waitMs=0.05','355ms Service.FS.Warning.229#save x37']}))
assert.equal(rows(),0)
console.log('PASS 16 KiB boundary, context fields, timeline, malformed and unapproved data')
const core = {reason:'core',guestFault:'Write32 @ 0x00000004 PC 0x00123456'}
const driver = {reason:'driver',gpuFault:'present_pipeline vk=-13'}
for(const fields of [
    {reason:'native',displayFallback:'0 surface',gpuFault:'present_pipeline vk=-13'},
    {reason:'driver',displayFallback:'1 address'},
    {reason:'restore',displayFallback:'2 format',restoreFault:'init_gpu allocation same'},
    {reason:'native',nativeStatus:11,lastGuestAccess:core.guestFault,updatedInstall:true,guestSystem:'New3DS auto JPN ja'},
    {reason:'core',guestException:'Break',lastGuestAccess:core.guestFault},
    {reason:'restore',restoreFault:'services archive different',updatedInstall:false,guestSystem:'3DS manual CHN zh_CN'},
    {reason:'unknown',gpuFault:'timeline_wait vk=-4'}, {reason:'vk_capacity',gpuFault:'stream_map oversized'},
    {reason:'driver',gpuFault:'surface_format no_format'}, {reason:'host',gpuFault:'present_pipeline host'},
    core,driver,{reason:'driver',gpuFault:'cursor_pipeline null_handle'},
    {reason:'vk_lost',gpuFault:'present vk=-4'}, {reason:'vk_capacity',gpuFault:'texture_image vk=-2'}]) {
  const report={...sample,...fields,id:crypto.randomUUID()}
  assert.equal((await post(report)).status,201)
  const [saved]=await (await req('/api/list?id='+report.id,null,key)).json()
  for(const name of Object.keys(fields)) assert.equal(saved[name],fields[name])
  assert.equal((await req('/api/report?id='+report.id,null,key,'DELETE')).status,204)
}
for(const bad of [
    {reason:'native',displayFallback:'3 stride'}, {reason:'native',displayFallback:'0 private'},
    {reason:'native',displayFallback:'2 extent /sdcard'}, {reason:'core',displayFallback:'0 stride'},
    {reason:'native',displayFallback:['0 address']}, {reason:'restore',restoreFault:'init_misc gpu same'},
    {reason:'native',guestSystem:'New3DS auto JPN private'}, {updatedInstall:1},
    {nativeStatus:32}, {nativeStatus:0}, {reason:'core',nativeStatus:11}, {guestException:'PRIVATE'},
    {...core,guestException:'Break'}, {...core,guestException:'Unmapped Read'},
    {lastGuestAccess:'Write32 0xDEADBEEF @ 0x00000004 PC 0x00123456'},
    {reason:'restore',restoreFault:'services archive different secret'},
    {reason:'native',restoreFault:'services archive different'}, {reason:'restore',restoreFault:'unknown archive same'},
    {reason:'driver',gpuFault:'stream_map oversized'}, {reason:'unknown',gpuFault:'stream_map private'},
    {reason:'vk_capacity',gpuFault:'timeline_wait oversized'}, {reason:'runtime',gpuFault:'timeline_wait host'},
    {...core,reason:'native'}, {...core,...driver}, {...core,writeValue:123},
    {...core,guestFault:'Write32 0xDEADBEEF @ 0x00000004 PC 0x00123456'},
    {...core,guestFault:'Read8 @ 0x1234567890ABCDEF PC 0x00123456'},
    {...core,guestFault:core.guestFault+'\nsecret'}, {...core,guestFault:[core.guestFault]},
    {...driver,reason:'vk_lost'}, {...driver,gpuFault:'present_pipeline vk=-4'},
    {...driver,gpuFault:'present_pipeline vk=0'}, {...driver,gpuFault:'present_pipeline vk=2147483648'},
    {...driver,gpuFault:'user_data vk=-13'}, {...driver,gpuFault:'present_pipeline vk=-13 /sdcard/file'},
    {...driver,stack:'raw'}, {...driver,gpuFault:{}}]) {
  assert.equal((await post({...sample,...bad})).status,400)
}
assert.equal(rows(),0)
assert.equal((await post(sample)).headers.get('X-GP-Receipt'),sample.id)
assert.equal((await post(sample)).status,201)
assert.equal((await post({...sample,reason:'core'})).status,409)
assert.equal(rows(),1)
const list=await (await req('/api/list',null,key)).json()
assert.equal(list[0].id,sample.id)
assert.equal((await (await req('/api/groups',null,key)).json())[0].count,1)
assert.equal((await req('/api/report?id='+sample.id,null,null,'DELETE')).status,401)
assert.equal(rows(),1)
assert.equal((await req('/api/report?id='+sample.id,null,key,'DELETE')).status,204)
assert.equal(rows(),0)
assert.equal((await req('/api/report?id='+sample.id,null,key,'DELETE')).status,404)
assert.equal((await req('/api/list?before=invalid',null,key)).status,400)
assert.equal((await req('/api/list?id=invalid',null,key)).status,400)
assert.equal((await post({...sample,versionCode:-2})).status,400)
for(let i=0;i<207;i++) {
 const report={...sample,id:crypto.randomUUID(),versionCode:i%2+321}
 assert.equal((await post(report)).status,201)
}
sql.exec("UPDATE reports SET created=unixepoch()-1")
const expected=sql.prepare('SELECT id FROM reports ORDER BY id DESC').all().map(r=>r.id)
const found=[]
let cursor=null
do{
 const path=cursor ? 'before='+encodeURIComponent(cursor) : 'page=1'
 const {items,next}=await (await req('/api/list?'+path,null,key)).json()
 assert.ok(items.length>0 && items.length<=50)
 found.push(...items.map(r=>r.id))
 if(!cursor) await post(sample) // A newer arrival must not shift older pages.
 cursor=next
}while(cursor)
assert.deepEqual(found,expected)
const oldest=expected.at(-1)
const match=await (await req('/api/list?id='+oldest.toUpperCase(),null,key)).json()
assert.equal(match[0].id,oldest)
const groups=await (await req('/api/groups',null,key)).json()
assert.deepEqual(new Set(groups.map(g=>g.versionCode)),new Set([321,322,null]))
assert.equal((await req('/api/report?id='+oldest,null,key,'DELETE')).status,204)
assert.deepEqual(await (await req('/api/list?id='+oldest,null,key)).json(),[])
sql.prepare('UPDATE reports SET created=unixepoch()-2592001 WHERE id=?').run(sample.id)
assert.deepEqual(await (await req('/api/list?id='+sample.id,null,key)).json(),[])
console.log('PASS 207 ties, new arrival, exact ID, old build, grouping, expiry and delete')
await purge(env,Math.floor(Date.now()/1000)+30*86400)
assert.equal(rows(),0)
sql.exec("WITH RECURSIVE c(n) AS (SELECT 1 UNION ALL SELECT n+1 FROM c WHERE n<1500) INSERT INTO reports SELECT n,unixepoch(),'{}' FROM c")
assert.equal(sql.prepare('SELECT n FROM daily').get().n,1500)
assert.equal((await post(sample)).status,429)
assert.equal(rows(),1500)
console.log('PASS schema, consent payload contract, D1 SQLite, duplicate, conflict, auth, delete, expiry, quota')
