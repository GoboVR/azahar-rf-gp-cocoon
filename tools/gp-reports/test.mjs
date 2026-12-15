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
