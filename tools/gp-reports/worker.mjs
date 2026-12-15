// SPDX-License-Identifier: GPL-3.0-or-later
const days = 30 * 86400
const id = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/
const safe = /^[A-Za-z0-9 ._()+-]{1,96}$/
const rules = {
  id, build: /^[A-Za-z0-9._+-]{1,96}$/, variant: /^(main|solo)$/, game: /^[A-F0-9]{16}$/,
  reason: /^(vk_lost|vk_capacity|driver|vk_init|allocation|host|runtime|restore|core|java|native|anr|memory|unknown|stop)$/,
  versionCode: 2147483647, androidApi: 200, ramMiB: 1048576, model: safe, seconds: 31536000,
  VK_DEVICE: safe, VK_DRIVER: safe, VK_VERSION: safe,
  Renderer_UseResolutionFactor: /^(?:0|18|(?:[1-9]|1[0-7])(?:\.(?:25|5|75))?)$/, Renderer_DynamicResolution: /^(true|false|0|1)$/,
  Core_UseCpuJit: /^(true|false|0|1)$/, Renderer_UseShaderJit: /^(true|false|0|1)$/,
  events: /^[A-Za-z0-9_.]{1,32}\.(Error|Critical)\.\d{1,6}(,[A-Za-z0-9_.]{1,32}\.(Error|Critical)\.\d{1,6}){0,15}$/
}
export function valid(data) {
  return data && Object.getPrototypeOf(data) === Object.prototype &&
    ['id','build','variant','game','reason','androidApi','ramMiB','model'].every(k=>Object.hasOwn(data,k)) &&
    Object.entries(data).every(([key,value])=>{
      if (!Object.hasOwn(rules,key)) return false
      const test=rules[key]
      return typeof test==='number' ? Number.isSafeInteger(value) && value>=0 && value<=test :
        typeof value==='string' && test.test(value)
    })
}
function reply(status, body=null, headers={}) {
  return new Response(body===null ? null : JSON.stringify(body),{status,headers:{
    'Content-Type':'application/json','Cache-Control':'no-store','X-Content-Type-Options':'nosniff',...headers
  }})
}
async function input(request) {
  if(!/^application\/json(?:;|$)/i.test(request.headers.get('Content-Type')||'')) return null
  const n=Number(request.headers.get('Content-Length'))
  if(!Number.isInteger(n)||n<1||n>4096||request.headers.has('Content-Encoding')) return null
  const bytes=await request.arrayBuffer()
  if(bytes.byteLength!==n) return null
  return JSON.parse(new TextDecoder('utf-8',{fatal:true}).decode(bytes))
}
async function authorized(req, env) {
  const auth=req.headers.get('Authorization')||''
  if(!/^Bearer [a-f0-9]{64}$/.test(auth)||!env.ADMIN_SHA256) return false
  const sum=await crypto.subtle.digest('SHA-256',new TextEncoder().encode(auth.slice(7)))
  return Array.from(new Uint8Array(sum),v=>v.toString(16).padStart(2,'0')).join('')===env.ADMIN_SHA256
}
export async function purge(env, now) {
  const cutoff=now-days
  await env.DB.prepare('DELETE FROM daily WHERE day < ?').bind(Math.floor(now/86400)-1).run()
  await env.DB.prepare('DELETE FROM reports WHERE created <= ?').bind(cutoff).run()
}
async function receive(request,env,now) {
  const data=await input(request).catch(()=>null)
  if(!valid(data)) return reply(400)
  const payload=JSON.stringify(data)
  const result=await env.DB.prepare(
    'INSERT OR IGNORE INTO reports(id,created,payload) SELECT ?,?,? WHERE COALESCE((SELECT n FROM daily WHERE day = ?),0) < 1500'
  ).bind(data.id,now,payload,Math.floor(now/86400)).run()
  if(!result.meta.changes){
    const prev=await env.DB.prepare('SELECT payload FROM reports WHERE id=?').bind(data.id).first()
    if(!prev) return reply(429)
    if(prev.payload!==payload) return reply(409)
  }
  return reply(201,null,{'X-GP-Receipt':data.id})
}
async function admin(request,env,now,url) {
  if(!await authorized(request,env)) return reply(401)
  const cutoff=now-days
  if(request.method==='GET' && url.pathname==='/api/list'){
    const params=url.searchParams
    const record=r=>({created:r.created,...JSON.parse(r.payload)})
    if(params.has('id')){
      const key=params.get('id').trim().toLowerCase()
      if(!id.test(key) || params.has('before')) return reply(400)
      const row=await env.DB.prepare('SELECT created,payload FROM reports WHERE id=? AND created>?')
        .bind(key,cutoff).first()
      return reply(200,row?[record(row)]:[])
    }
    const args=[cutoff]
    let where='created>?'
    if(params.has('before')){
      const fields=params.get('before').split(':')
      if(fields.length!==2 || !/^\d{1,11}$/.test(fields[0]) || !id.test(fields[1])) return reply(400)
      where+=' AND (created,id)<(?,?)'
      args.push(Number(fields[0]),fields[1])
    }
    // Keep the old unpaged response usable until the new dashboard is live.
    const paged=params.has('page')||params.has('before')
    const {results}=await env.DB.prepare(
      'SELECT created,payload FROM reports WHERE '+where+' ORDER BY created DESC,id DESC LIMIT ?'
    ).bind(...args,paged?51:200).all()
    if(!paged) return reply(200,results.map(record))
    const items=results.slice(0,50).map(record)
    const last=items.at(-1)
    const next=results.length>50 ? last.created+':'+last.id : null
    return reply(200,{items,next})
  }
  if(request.method==='GET' && url.pathname==='/api/groups'){
    const {results}=await env.DB.prepare("SELECT json_extract(payload,'$.game') game,json_extract(payload,'$.reason') reason,json_extract(payload,'$.build') build,json_extract(payload,'$.versionCode') versionCode,json_extract(payload,'$.variant') variant,COUNT(*) count FROM reports WHERE created>? GROUP BY game,reason,build,versionCode,variant ORDER BY count DESC,game,build,versionCode,variant,reason LIMIT 100").bind(cutoff).all()
    return reply(200,results)
  }
  if(request.method==='DELETE' && url.pathname==='/api/report' && id.test(url.searchParams.get('id')||'')){
    const key=url.searchParams.get('id')
    const result=await env.DB.prepare('DELETE FROM reports WHERE id=?').bind(key).run()
    return reply(result.meta.changes ? 204 : 404)
  }
  return reply(404)
}
export default {
  async fetch(request,env){
    try {
      const url=new URL(request.url)
      if(url.protocol!=='https:') return reply(400)
      if(url.pathname==='/health' && request.method==='GET') return reply(200,{ok:true})
      const now=Math.floor(Date.now()/1000)
      if(url.pathname.startsWith('/api/')) return await admin(request,env,now,url)
      if(request.method!=='POST'||url.pathname!=='/v1/report'||url.search) return reply(404)
      if(!(await env.LIMIT.limit({key:request.headers.get('CF-Connecting-IP')||'other'})).success) return reply(429)
      return await receive(request,env,now)
    } catch {return reply(503)}
  },
  async scheduled(_event,env){await purge(env,Math.floor(Date.now()/1000))}
}
