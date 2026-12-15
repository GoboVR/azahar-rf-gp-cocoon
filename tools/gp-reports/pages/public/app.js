'use strict'
const el=id=>document.getElementById(id)
let token='',data=[],groups=[],revision=0,historyStack=[''],next=null,lookup=''
async function api(path,method='GET'){
  const response=await fetch('/api/'+path,{method,headers:{Authorization:'Bearer '+token},
    cache:'no-store',redirect:'error',credentials:'omit'})
  if(!response.ok)throw Error(response.status===401?'密钥无效':response.status===404?'报告已删除或已过期':'请求失败，请重试')
  return response.status===204 ? null : response.json()
}
function logout(){
  revision++
  token='';data=[];groups=[];historyStack=[''];next=null;lookup=''
  for(const name of ['key','filter','number'])el(name).value=''
  for(const name of ['reports','groups','page'])el(name).replaceChildren()
  el('login').hidden=false;el('content').hidden=true;el('message').textContent='已退出'
}
function build(item){
  return [item.variant,item.build,item.versionCode?'#'+item.versionCode:'构建号未知'].join(' · ')
}
function render(){
  const matches=item=>JSON.stringify(item).toLowerCase().includes(el('filter').value.trim().toLowerCase())
  el('groups').replaceChildren()
  el('reports').replaceChildren()
  for(const item of groups.filter(matches)){
    const p=document.createElement('div')
    p.className='group'
    p.textContent=[item.game,build(item),item.reason].join(' · ')
    const count=document.createElement('strong')
    count.textContent=item.count+' 份'
    p.append(count);el('groups').append(p)
  }
  const visible=lookup ? data : data.filter(matches)
  el('page').textContent=(lookup?'编号查询':'第 '+historyStack.length+' 页')+' · '+visible.length+' 份'
  el('prev').disabled=!!lookup||historyStack.length===1
  el('next').disabled=!!lookup||!next
  el('reset').hidden=!lookup
  el('filter').disabled=!!lookup
  if(!visible.length)el('reports').textContent=lookup?'未找到此报告，可能已删除或过期。':'本页暂无匹配的报告。'
  for(const row of visible){
    const box=document.createElement('details'),title=document.createElement('summary')
    title.textContent=[new Date(row.created*1000).toLocaleString(),row.game,row.reason,row.model,build(row)].join(' · ')
    const pre=document.createElement('pre')
    pre.textContent=JSON.stringify(row,null,2)
    const del=document.createElement('button')
    del.textContent='删除这份报告'
    del.onclick=async()=>{
      if(!confirm('确定永久删除报告 '+row.id+'？'))return
      const active=revision
      del.disabled=true
      try{
        await api('report?id='+encodeURIComponent(row.id),'DELETE')
        if(active===revision)await load(historyStack,lookup,true,'已删除报告。')
      }catch(e){if(active===revision){del.disabled=false;el('message').textContent=e.message}}
    }
    box.open=!!lookup
    box.append(title,pre,del);el('reports').append(box)
  }
}
async function load(stack=[''],target='',refreshGroups=false,notice=''){
  const request=++revision
  el('message').textContent='正在读取…'
  const cursor=stack.at(-1)
  const path=target?'list?id='+encodeURIComponent(target):'list?page=1'+(cursor?'&before='+encodeURIComponent(cursor):'')
  try{
    const [result,stats]=await Promise.all([api(path),refreshGroups?api('groups').catch(()=>null):groups])
    if(request!==revision)return
    groups=stats||[]
    historyStack=stack;lookup=target
    data=target?result:result.items
    next=target?null:result.next
    if(target)el('filter').value=''
    el('number').value=target
    el('content').hidden=false;el('login').hidden=true
    el('message').textContent=notice+(stats?'数据来自用户自愿提交，未经设备认证。':'统计暂不可用，仍可查询报告。')
    render()
  }catch(e){if(request===revision){logout();el('message').textContent=e.message}}
}
el('login').onsubmit=e=>{e.preventDefault();token=el('key').value.trim();el('key').value='';load([''],'',true)}
el('lookup').onsubmit=e=>{
  e.preventDefault()
  const id=el('number').value.trim().toLowerCase()
  if(!/^[a-f0-9]{8}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{4}-[a-f0-9]{12}$/.test(id)){
    el('message').textContent='请输入完整的报告编号。'
    return
  }
  load(historyStack,id)
}
el('reset').onclick=()=>load(historyStack)
el('prev').onclick=()=>load(historyStack.slice(0,-1))
el('next').onclick=()=>load([...historyStack,next])
el('refresh').onclick=()=>load([''],'',true)
el('exit').onclick=logout
el('filter').oninput=render
window.addEventListener('pagehide',logout)
