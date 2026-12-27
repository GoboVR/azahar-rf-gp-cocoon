// SPDX-License-Identifier: GPL-3.0-or-later
const days = 30 * 86400
const id = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/
const safe = /^[A-Za-z0-9 ._()+-]{1,96}$/
const gpuStages = new Set([
  'present_pipeline', 'optional_pipeline', 'cursor_pipeline', 'graphics_pipeline', 'compute_pipeline',
  'depth_stencil_blit_pipeline', 'filter_pipeline', 'shader_module', 'present', 'acquire',
  'direct_acquire', 'presentation_submit', 'presentation_image', 'presentation_fence',
  'texture_image', 'buffer_allocation', 'command_buffer_allocation', 'descriptor_set_allocation',
  'command_worker', 'game_launch_or_execution', 'timeline_refresh', 'timeline_wait',
  'timeline_submit', 'fence_submit', 'fence_wait', 'memory_type', 'stream_map', 'download',
  'stream_commit', 'readback', 'allocation', 'surface_format', 'swapchain_images', 'core_loop',
  'gpu_decoder', 'renderer_drain', 'renderer_idle', 'display_texture', 'screenshot_staging',
  'urgent_pipeline', 'pipeline_build', 'pipeline_optimizer', 'pipeline_cache_worker',
  'pipeline_cache_read', 'driver_cache_writer', 'fence_worker', 'presentation', 'window_drain',
  'window_idle', 'android_surface_recreation', 'shader_worker', 'shader_cache_append',
  'stand_in_shader', 'stand_in_cache'
])
const zeroResults = new Map([
  ['memory_type no_heap','vk_capacity'],
  ['stream_map oversized','vk_capacity'],
  ['download oversized','vk_capacity'],
  ['stream_commit exceeded','vk_capacity'],
  ['readback unmapped','vk_capacity'],
  ['allocation no_buffer','vk_capacity'],
  ['surface_format no_format','driver'],
  ['swapchain_images no_images','driver']
])
const gpuContextReasons = new Set(['native','unknown','restore'])
function validGpuFault(value, reason) {
  if(typeof value !== 'string' || value.length > 64) return false
  const match = /^([a-z_]+) (?:vk=(-?[1-9][0-9]{0,9})|([a-z_]+))$/.exec(value)
  if(!match || !gpuStages.has(match[1])) return false
  let kind
  if(match[2]) {
    const code = Number(match[2])
    if(code < -2147483648 || code > 2147483647) return false
    kind = code === -4 ? 'vk_lost' : code === -1 || code === -2 ? 'vk_capacity' : 'driver'
  } else if(['null_handle','missing_shader'].includes(match[3])) {
    kind = 'driver'
  } else if(['host','allocation','runtime','vk_init'].includes(match[3])) {
    kind = match[3]
  } else {
    kind = zeroResults.get(value)
  }
  return kind !== undefined && (kind === reason || gpuContextReasons.has(reason))
}
const guestAccess = /^(?:Read|Write)(?:8|16|32|64) @ 0x[A-F0-9]{8} PC 0x[A-F0-9]{8}$/
const restoreFault = /^(prefix|shutdown|init|init_memory|init_kernel|init_cpu|init_audio|init_services|init_gpu|init_finish|clear|timing|cores|services|archives|dsp|memory|kernel|gpu|movie|rebind|cache|post|trailer) (archive|stream|allocation|system|gpu|other) (same|different)$/
const rules = {
  id, build: /^[A-Za-z0-9._+-]{1,96}$/, variant: /^(main|solo)$/, game: /^[A-F0-9]{16}$/,
  reason: /^(vk_lost|vk_capacity|driver|vk_init|allocation|host|runtime|restore|core|java|native|anr|memory|unknown|stop)$/,
  versionCode: 2147483647, androidApi: 200, ramMiB: 1048576, model: safe, seconds: 31536000,
  guestSystem: /^(New3DS|3DS) (auto|manual) (JPN|USA|EUR|AUS|CHN|KOR|TWN|unknown) (ja|en|fr|de|it|es|zh_CN|ko|nl|pt|ru|zh_TW|unknown)$/,
  VK_DEVICE: safe, VK_DRIVER: safe, VK_VERSION: safe,
  Renderer_UseResolutionFactor: /^(?:0|18|(?:[1-9]|1[0-7])(?:\.(?:25|5|75))?)$/, Renderer_DynamicResolution: /^(true|false|0|1)$/,
  Core_UseCpuJit: /^(true|false|0|1)$/, Renderer_UseShaderJit: /^(true|false|0|1)$/,
  events: /^[A-Za-z0-9_.]{1,32}\.(Error|Critical)\.\d{1,6}(,[A-Za-z0-9_.]{1,32}\.(Error|Critical)\.\d{1,6}){0,15}$/
}
const modules = new Set(`Log Common Common.Filesystem Common.Memory Core Core.ARM11 Core.Timing Core.Cheats Config Savestate
Debug Debug.Emulated Debug.GPU Debug.Breakpoint Debug.GDBStub Kernel Kernel.SVC Applet Applet.SWKBD
Service Service.SRV Service.FRD Service.FS Service.ERR Service.ACT Service.APT Service.BOSS Service.GSP
Service.AC Service.AM Service.PTM Service.LDR Service.MIC Service.NDM Service.NFC Service.NIM Service.NS
Service.NWM Service.CAM Service.CECD Service.CFG Service.CSND Service.DSP Service.DLP Service.HID
Service.HTTP Service.SOC Service.IR Service.Y2R Service.PS Service.PLGLDR Service.NEWS
HW HW.Memory HW.LCD HW.GPU HW.AES HW.RSA HW.ECC Frontend Render Render.Software Render.OpenGL
Render.Vulkan Audio Audio.DSP Audio.Sink Input Network Movie Loader WebService RPC_Server`.split(/\s+/))
const toggle = /^(true|false|0|1)$/
const config = {
  Core_UseFastInterp:toggle, Core_UseNativeExecution:toggle, Core_CPUClockPercentage:/^[1-9][0-9]{0,2}$/,
  Renderer_GraphicsAPI:/^(Vulkan|OpenGL|Software)$/, Renderer_AsyncShaders:toggle,
  Renderer_StandInShaders:/^[0-2]$/, Renderer_AsyncPresentation:toggle, Renderer_SpirvShaderGen:toggle,
  Renderer_DisableSpirvOptimizer:toggle, Renderer_UseHwShader:toggle, Renderer_ShadersAccurateMul:toggle,
  Renderer_BottomResolutionFactor:rules.Renderer_UseResolutionFactor, Renderer_SampleCount:/^(0|1|2|3|4|8|16)$/,
  Renderer_FrameLimit:/^(1000|[0-9]{1,3}(?:\.[0-9]{1,3})?)$/, Renderer_VSyncNew:toggle,
  Renderer_SkipDuplicateFrames:toggle, Renderer_UseLimitFramesAheadOfGPU:toggle,
  Renderer_ScreenUpscaling:/^[0-4]$/, Renderer_ScreenSupersampling:toggle,
  Renderer_TextureSampling:/^(GameControlled|NearestNeighbor|Linear|Smart|SharpBilinear)$/,
  Renderer_TextureFilter:/^(None|Anime4K|Bicubic|ScaleForce|xBRZ|MMPX)$/,
  Renderer_Simulate3DSGPUTimings:toggle, Mods_ExternalMods:toggle
}
const launchKeys = new Set(['core','cpu','services','servicesReady','renderer','application','ready'])
const loadKeys = new Set(['shutdown','init','cores','services','memory','kernelGpu','post'])
function fields(value,check) {
  return value != null && Object.getPrototypeOf(value) === Object.prototype &&
    Object.keys(value).length > 0 && Object.entries(value).every(([k,v])=>check(k,v))
}
function timelineItem(item) {
  if(typeof item !== 'string' || item.length > 96) return false
  const event = /^[0-9]{1,13}ms (.+)$/.exec(item)
  if(!event) return false
  const code = event[1]
  const location = /^([A-Za-z0-9_.]{1,32})\.(Warning|Error|Critical)\.\d{1,6}(?:#(?:sd|save|fs|archive|online|memory|exception|gpu|pipeline|font|renderer|state))?(?: x[1-9]\d{0,5})?$/.exec(code)
  if(location) return modules.has(location[1])
  return /^(?:load\.(?:begin|verified|init|reuse|rebuild|rebind|end|ms=\d{1,7})|save\.(?:begin|end)|cache\.(?:load|store|miss)|hd\.(?:redraw|mode=[0-9])|decoder\.workMs=\d{1,5}\.\d{2} waitMs=\d{1,5}\.\d{2})$/.test(code)
}
export function valid(data) {
  return data && Object.getPrototypeOf(data) === Object.prototype &&
    ['id','build','variant','game','reason','androidApi','ramMiB','model'].every(k=>Object.hasOwn(data,k)) &&
    Object.entries(data).every(([key,value])=>{
      if(key === 'updatedInstall') return typeof value === 'boolean'
      if(key === 'nativeStatus') return data.reason === 'native' && Number.isInteger(value) && value>=1 && value<=31
      if(key === 'guestException') return ['native','core'].includes(data.reason) &&
        ['Break','Data Abort','Prefetch Abort','Undefined Instruction','Unmapped Read','Unmapped Write'].includes(value)
      if(key === 'guestFault') return data.reason === 'core' && typeof value === 'string' &&
        guestAccess.test(value) && (!Object.hasOwn(data,'guestException') ||
          data.guestException === (value.startsWith('Read') ? 'Unmapped Read' : 'Unmapped Write'))
      if(key === 'lastGuestAccess') return (data.reason === 'native' ||
        (data.reason === 'core' && data.guestException === 'Break')) && typeof value === 'string' && guestAccess.test(value)
      if(key === 'restoreFault') return data.reason === 'restore' && typeof value === 'string' && restoreFault.test(value)
      if(key === 'displayFallback') return (gpuContextReasons.has(data.reason) ||
        ['vk_lost','vk_capacity','driver','vk_init','allocation','host','runtime'].includes(data.reason)) &&
        typeof value === 'string' && /^[012] (address|format|stride|extent|surface)$/.test(value)
      if(key === 'gpuFault') return validGpuFault(value, data.reason)
      if(key === 'config') return fields(value,(k,v)=>Object.hasOwn(config,k) &&
        typeof v === 'string' && config[k].test(v))
      if(key === 'launchMs' || key === 'lastLoadMs') {
        const allowed = key === 'launchMs' ? launchKeys : loadKeys
        return fields(value,(k,v)=>allowed.has(k) && Number.isInteger(v) && v>=0 && v<=9999999)
      }
      if(key === 'timeline') return Array.isArray(value) && value.length>0 && value.length<=128 &&
        value.every(timelineItem)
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
  if(!Number.isInteger(n)||n<1||n>16*1024||request.headers.has('Content-Encoding')) return null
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
