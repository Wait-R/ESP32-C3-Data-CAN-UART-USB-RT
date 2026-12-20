import { reactive, ref, shallowReactive, markRaw, watch } from 'vue'
import { invoke, isTauri } from '@tauri-apps/api/core'
import { ports, sessions, send, sendCan, serialRouteBlock, subscribe, type Session, type Config, type CanFrame } from './engine'
import { Decoder } from './engine/codec'
import { Capture, Samples, Integrity, concat, type Parser, type Dir } from './data'

export const modes = ['未读取','无线串口','无线 CAN','USB 转远端串口','USB 转远端 CAN','本地 USB 转串口','本地 USB 转 CAN','本地回环']
export const baudRates=[9600,14400,19200,38400,57600,115200,230400,460800,921600]
export const canRates=[20,50,100,125,250,500,800,1000]
export const radios={auto:'自动',fast:'高速',balanced:'均衡',long:'远距离'}
export const pad=(n:number,width=2)=>String(n).padStart(width,'0')
export const time=(n:number,ms=false)=>{
  const d=new Date(n)
  return [d.getHours(),d.getMinutes(),d.getSeconds()].map(i=>pad(i)).join(':') + (ms ? '.'+pad(d.getMilliseconds(),3) : '')
}
export const stamp=(n:number)=>new Date(n).toLocaleDateString('zh-CN')+' '+time(n)
export const rate=(v:number)=>v>=1024*1024 ? (v/1048576).toFixed(2)+' MiB/s' : v>=1024 ? (v/1024).toFixed(2)+' KiB/s' : Math.round(v)+' B/s'
export const duration=(v:number)=>[Math.floor(v/3600), Math.floor(v/60)%60,Math.floor(v)%60].map(n=>pad(n)).join(':')
export function ensure(value:number,min:number,max:number,field:string) {
  if (!Number.isInteger(value) || value<min || value>max) throw Error(field+' 应为 '+min+' 到 '+max+' 的整数')
}
export function canWrite(s:Session) {
  return s.state==='open' && s.mode==='data' && !s.requiresConfig && !s.pausedBy
}
export function canBlock(s:Session) {
  if (s.pausedBy) return s.pausedBy+' 正在管理关联设备，业务暂停'
  if (s.requiresConfig) return '请重新读取设备配置，确认 CAN 路径后退出配置'
  if (!canWrite(s)) return '需要打开串口并退出配置或测试'
  const c=s.config
  if (!c) return '请先进入配置，确认 USB 转 CAN 路径并退出配置'
  if (!s.sim&&!s.status?.viaUSB) return '请改用设备原生 USB 连接后操作 CAN'
  if (c.mode===4 && c.usbEnd) {
    if (s.peer?.mode!==4 || s.peer.usbEnd) return '请确认对端已配置为 M04 的 CAN 端'
    return s.peer.listen ? '对端 CAN 只监听' : ''
  }
  if (c.mode===6) return c.listen ? '本端 CAN 只监听' : ''
  return '请在 USB 端使用 M04 或 M06 路径'
}
export function serialBlock(s:Session) {
  if (s.pausedBy) return s.pausedBy+' 正在管理关联设备，业务暂停'
  if (s.requiresConfig) return '请重新读取设备配置，确认串口路径后退出配置'
  if (!canWrite(s)) return '需要打开串口并退出配置或测试'
  return serialRouteBlock(s)
}
export const toast=ref({message:'',error:false})
let hide=0
export function notify(message:string,error=false) {
  toast.value={message,error}
  clearTimeout(hide)
  hide=window.setTimeout(()=>toast.value.message='',error?6000:3200)
}
export async function run(fn:()=>unknown,success='') {
  try {
    await fn()
    if(success) notify(success)
    return true
  } catch(e) {
    notify(e instanceof Error ? e.message : String(e),true)
    return false
  }
}

export async function save(name:string,content:string | Uint8Array) {
  const payload=typeof content==='string' ? new TextEncoder().encode(content) : content
  if(isTauri()){
    let text=''
    for(let i=0;i<payload.length;i+=16384) text+=String.fromCharCode(...payload.subarray(i,i+16384))
    const file=await invoke<string|null>('save_file',{name,data:btoa(text)})
    if(file)notify('文件已保存至 '+file)
  } else {
    const a=document.createElement('a')
    a.href=URL.createObjectURL(new Blob([new Uint8Array(payload)]))
    a.download=name
    a.click()
    setTimeout(()=>URL.revokeObjectURL(a.href),5000)
  }
}
export function pickFile(e:Event) {
  const input=e.target as HTMLInputElement
  const file=input.files?.[0]
  input.value=''
  return file
}

export function newFrame() {
  return {id:'123',ext:false,rtr:false,dlc:8,value:'00 01 02 03 04 05 06 07',period:100,count:1,sent:0,key:crypto.randomUUID()}
}
type Job = {id:number; stop:()=>void}
function make(s:Session) {
  const usb=ports.value.find(p=>p.path===s.path)
  return reactive({
    s, capture:markRaw(new Capture()), updated:0, tick:0, jobs:shallowReactive(new Map<string,Job>()),
    canCapture:markRaw(new Capture()), passiveDecoder:markRaw(new Decoder()),
    passiveCan:!s.sim && usb?.vid===0x303a && usb.pid===0x1001,
    draft:null as {local:Config;peer:Config;peerMac?:string;base:Config;peerBase:Config;conflicts:string[]}|null,
    last: {rx:s.rx,tx:s.tx,at:performance.now()}, rx:[0], tx:[0], samples:markRaw(new Samples()),
    parser:{type:'Uint16',little:true,offset:0,stride:2} as Parser, parsing:false,
    txHex:false, message:'', suffix:'', method:0, period:1000, commands:[''], rxHex:false,
    reply:{enabled:false, match:'', answer:'', delay:500, seen:0, tail:new Uint8Array() as Uint8Array, trigger:new Uint8Array() as Uint8Array, data:new Uint8Array() as Uint8Array},
    frames:[newFrame()], stress:{target:s.path,can:false,id:'321',period:10,length:256,start:0,end:0,
      stats:null as Integrity|null, receiving:false, disconnects:0, reconnection:0, lastRx:0},
    fileStatus:'', fileLimit:0, tool:'手动发送', testTab:'无线链路', traceDir:'rx' as Dir,
  })
}
export type Workspace=ReturnType<typeof make>
const active = shallowReactive(new Map<string,Workspace>())
export function work(s:Session) {
  const w=active.get(s.path)
  if (w) return w
  const next=make(s)
  active.set(s.path,next)
  return next
}
export function halt(w:Workspace,key?:string) {
  for (const [k,job] of w.jobs) {
    if (key && key!==k) continue
    job.stop()
    w.jobs.delete(k)
  }
  if (!key) { w.reply.enabled=false; finish(w) }
}

export function repeat(w:Workspace,key:string,step:(n:number,alive:()=>boolean)=>Promise<number|null>,end?:()=>void) {
  halt(w,key)
  const job={id:0,stop(){clearTimeout(job.id); end?.()}}
  w.jobs.set(key,job)
  const running=()=>w.jobs.get(key)===job
  let n=0
  async function next(){
    if (!running())return
    if (!canWrite(w.s))return halt(w,key)
    try {
      const start=performance.now()
      const wait=await step(n++,running)
      if (!running())return
      if (wait===null)return halt(w,key)
      // Yield regularly even for synchronous simulator sends.
      const remaining=Math.max(0,wait-(performance.now()-start))
      if (remaining>0 || n%8===0) job.id=window.setTimeout(next,Math.min(2147483647,remaining))
      else void next()
    }catch(e){
      if(running()){ halt(w,key); notify(w.s.path+' · '+(e instanceof Error?e.message:String(e)),true) }
    }
  }
  void next()
}

export function finish(w:Workspace) {
  const t=w.stress
  if(t.receiving) { t.end=performance.now(); t.receiving=false }
}
export function stress(w:Workspace) {
  const t=w.stress, s=w.s
  const dest=sessions.find(d=>d.path===t.target)
  if (!dest || !canWrite(dest))throw Error('请选择处于业务模式的接收串口')
  const check=t.can ? canBlock : serialBlock
  const blocked=check(s) || (!t.can && check(dest))
  if(blocked)throw Error(blocked)
  ensure(t.period, t.can?1:0,60000,'发送间隔')
  if (t.can) {
    if (!/^[a-f\d]{1,3}$/i.test(t.id) || parseInt(t.id,16)>0x7ff)throw Error('标准 ID 应为 0 至 7FF')
  }else ensure(t.length,16,4096,'包长')
  halt(w)
  const seven=[s,dest].some(d=>d.options.bits===7||d.config?.bits===7||d.peer?.bits===7)
  const stats=markRaw(new Integrity(t.can ? 8 : t.length,t.can,seven))
  Object.assign(t,{stats,receiving:true,start:performance.now(),end:0,lastRx:0,disconnects:0,reconnection:0})
  repeat(w,'压测',async () => {
    if(!canWrite(dest) || stats.sent>=0xffffffff) return null
    const bytes=stats.packet()
    if (t.can) await sendCan(s,{id:parseInt(t.id,16),ext:false,rtr:false,dlc:8,data:Array.from(bytes)})
    else await send(s,bytes)
    stats.sent++
    return t.period
  },()=>{
    // Continue observing the selected RX briefly for bytes already in flight.
    t.end=performance.now()
    setTimeout(()=>{if (stats===t.stats)t.receiving=false},1500)
  })
}

export function observe() {
  function measure(s:Session,bytes:Uint8Array,frame?:CanFrame){
    for(const other of active.values()){
      const t=other.stress
      if(!t.receiving || !t.stats || t.target!==s.path)continue
      const prev=t.stats.valid
      if (t.can && frame && frame.id===parseInt(t.id,16) && !frame.ext && !frame.rtr)
        t.stats.push(Uint8Array.from(frame.data))
      if (!t.can && !frame)t.stats.push(bytes)
      if (prev!==t.stats.valid){
        const now=performance.now()
        if (t.lastRx && now-t.lastRx>Math.max(1000,t.period*5)){
          t.disconnects++
          t.reconnection=Math.round(now-t.lastRx)
        }
        t.lastRx=now
      }
    }
  }
  const off=subscribe((s,dir,bytes,frame)=>{
    const w=work(s)
    const capture=frame?w.canCapture:w.capture
    capture.add(dir,bytes,frame)
    if(dir!=='rx')return
    measure(s,bytes,frame)
    if(frame)return
    // A preview is local to this view. The engine and scripts get the original RX exactly once.
    if(w.passiveCan && !s.sim && !s.config && s.mode==='data'){
      w.passiveDecoder.feedCan(bytes,(preview,body)=>{
        w.canCapture.add('rx',body,preview)
        measure(s,body,preview)
      })
    }
    if(w.parsing)w.samples.push(bytes,w.parser)
    const r=w.reply
    if(!r.enabled || !canWrite(s))return
    const data=concat(r.tail,bytes)
    r.tail=data.slice(Math.max(0,data.length-r.trigger.length+1))
    const now=performance.now()
    if(now-r.seen<r.delay)return
    let at=data.indexOf(r.trigger[0])
    while(at!==-1 && at+r.trigger.length<=data.length){
      if(r.trigger.every((b,i)=>data[at+i]===b)){
        r.seen=now
        void run(()=>send(s,r.data)).then(ok=>{if(!ok)r.enabled=false})
        break
      }
      at=data.indexOf(r.trigger[0],at+1)
    }
  })
  const unwatch=watch(()=>sessions.map(s=>[s.path,s.mode,s.state,s.status,canWrite(s)] as const), (rows,prev)=>{
    for (const [key,w] of active) {
      if(!sessions.some(s=>s.path===key)) { halt(w); active.delete(key) }
    }
    for (const s of sessions) {
      const w=work(s)
      if (!s.status) w.updated=0
      if (s.mode==='data' || !s.config) w.draft=null
      if (!canWrite(s)) {
        halt(w)
        w.passiveDecoder.reset()
      }
      if (s.status && prev?.find(item=>item[0]===s.path)?.[3]!==s.status) w.updated=Date.now()
      if(w.jobs.has('压测') && !rows.some(([p,,,,ready])=>p===w.stress.target && ready)) halt(w,'压测')
    }
  },{immediate:true})
  const id=setInterval(()=>{
    const now=performance.now()
    for(const w of active.values()){
      w.tick++
      const elapsed=(now-w.last.at)/1000
      if(elapsed<0.95)continue
      for(const dir of ['rx','tx'] as const){
        w[dir].push(Math.max(0,(w.s[dir]-w.last[dir])/elapsed))
        if(w[dir].length>60)w[dir].shift()
      }
      w.last={rx:w.s.rx,tx:w.s.tx,at:now}
    }
  },100)
  return ()=>{clearInterval(id);off();unwatch();active.forEach(w=>halt(w))}
}
