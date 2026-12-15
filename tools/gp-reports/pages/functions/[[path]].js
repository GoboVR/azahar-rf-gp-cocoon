// Only /api/*, /v1/report and /health are routed through Pages Functions.
export async function onRequest({request,env}){
  const url=new URL(request.url)
  if(url.protocol!=='https:' || !['/api/list','/api/groups','/api/report','/v1/report','/health'].includes(url.pathname))
    return new Response(null,{status:404})
  if(!env.REPORTS) return new Response(null,{status:503})
  return env.REPORTS.fetch(request)
}
