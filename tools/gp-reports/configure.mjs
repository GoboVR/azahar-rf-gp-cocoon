import { createHash, randomBytes } from 'node:crypto'
import { readFileSync, writeFileSync, existsSync } from 'node:fs'
const db = readFileSync('id.local.txt','utf8').trim()
if (!/^[\da-f-]{36}$/.test(db)) throw Error('Check D1 ID')
const path = process.argv[2]
if(!path) throw Error('Supply a private key path outside the repository')
if(process.argv.includes('--new-key')) writeFileSync(path, randomBytes(32).toString('hex'), {flag:'wx', mode:0o600})
if(!existsSync(path)) throw Error('No key. Use --new-key only for setup or intentional rotation.')
const key = readFileSync(path,'utf8').trim()
if(!/^[a-f0-9]{64}$/.test(key)) throw Error('Invalid admin key')
const config = {
  name:'azahar-gp-reports', main:'worker.mjs', compatibility_date:'2025-10-01',
  workers_dev:false, preview_urls:false, observability:{enabled:false},
  vars:{ADMIN_SHA256:createHash('sha256').update(key).digest('hex')},
  d1_databases:[{binding:'DB', database_name:'azahar-gp-reports',database_id:db}],
  ratelimits:[{name:'LIMIT',namespace_id:'7419253',simple:{limit:10,period:60}}],
  triggers:{crons:['23 * * * *']}
}
writeFileSync('wrangler.jsonc',JSON.stringify(config,null,2)+'\n')
writeFileSync('pages/wrangler.jsonc',JSON.stringify({
  name:'azahar-gp-console',compatibility_date:config.compatibility_date,
  pages_build_output_dir:'./public',services:[{binding:'REPORTS',service:config.name}]
},null,2)+'\n')
