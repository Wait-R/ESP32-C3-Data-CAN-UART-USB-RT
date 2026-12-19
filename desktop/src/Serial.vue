<script setup lang="ts">
import { computed, ref, reactive, markRaw } from 'vue'
import { Plus, Send, Square, Upload, X, Play, Download } from 'lucide-vue-next'
import { send } from './engine'
import { fileLimits, filePlan } from './engine/file'
import { Samples, checkParser, compose, hex, widths, sums, saveTrace, loadTrace } from './data'
import { run, pickFile, ensure, save, repeat, halt, serialBlock, type Workspace } from './work'
import CaptureView from './CaptureView.vue'
import Chart from './Chart.vue'
const p=defineProps<{w:Workspace}>()
const w=p.w
const s=w.s
const tabs=['手动发送','快捷轮询','文件与回放','自动应答','解析与波形']
const blocked=computed(()=>serialBlock(s))
const input=ref<HTMLInputElement>()
const preview=computed(()=>{
  if(!w.message)return ''
  try{return hex(data(w.message).slice(0,80))}catch(e){return String(e)}
})
const custom=reactive({...w.parser})
const pts=computed(()=>{void w.tick; return [...w.samples.points]})
const total=computed(()=>{void w.tick;return w.samples.total})
const data=(text:string)=>compose(text,w.txHex,w.suffix,w.method)
function once(text:string){void run(()=>send(s,data(text)))}
function cycle(poll:boolean){
  void run(()=>{
    const commands=(poll?w.commands:[w.message]).filter(Boolean).map(data)
    if(!commands.length)throw Error('请先填写要发送的内容')
    ensure(w.period,1,3600000,'间隔')
    const ms=w.period
    repeat(w,'串口', async n=>{await send(s,commands[n%commands.length]);return ms})
  })
}
function reply(){
  void run(()=>{
    const r=w.reply
    ensure(r.delay,50,60000,'应答冷却时间')
    r.trigger=compose(r.match,w.txHex)
    r.data=data(r.answer)
    r.tail=new Uint8Array()
    r.seen=-Infinity
    r.enabled=true
  })
}
function parse(){
  void run(()=>{
    checkParser(custom)
    Object.assign(w.parser,custom)
    w.samples=markRaw(new Samples())
    w.parsing=true
  })
}
const trace=ref<ReturnType<typeof loadTrace>>([])
const file=ref<File>()
const limits=computed(()=>fileLimits(s))
async function choose(e:Event,replay=false){
  const f=pickFile(e)
  if(!f)return
  if(!replay){file.value=f;return}
  trace.value=[]
  await run(async()=>{
    if(f.size>20*1024*1024)throw Error('记录超过大小限制')
    trace.value=loadTrace(await f.text())
  })
}
function sendFile(){
  const f=file.value
  if(!f||!f.size)return
  const {limit,chunk}=filePlan(limits.value,w.fileLimit)
  w.fileStatus=f.name
  let offset=0, next=0
  repeat(w,'文件',async(_,alive)=>{
    const start=performance.now()
    if(start<next)return Math.ceil(next-start)
    const data=new Uint8Array(await f.slice(offset,offset+chunk).arrayBuffer())
    if(!alive())return null
    next=performance.now()+(limit?1000*data.length/limit:0)
    await send(s,data)
    if(!alive())return null
    offset+=data.length
    w.fileStatus=f.name+' · 已提交至端口 '+offset.toLocaleString()+' / '+f.size.toLocaleString()+' B'
    return offset<f.size?Math.ceil(next-start):null
  },()=>{
    if(offset<f.size)w.fileStatus+=' · 已停止'
  })
}
function play(){
  const list=trace.value,start=performance.now()
  let i=0
  repeat(w,'文件',async()=>{
    const delta=list[i].time+start-performance.now()
    if(delta>0)return delta
    await send(s,list[i++].bytes)
    w.fileStatus='回放 '+i+' / '+list.length
    return i===list.length?null:list[i].time+start-performance.now()
  })
}
</script>
<template>
  <div class="stack">
    <div v-if="blocked" class="notice">{{blocked}}</div>
    <CaptureView :w="w"/>
    <section class="panel">
      <div class="tabs"><button v-for="t in tabs" :key="t" :class="{active:t===w.tool}" @click="w.tool=t">{{t}}</button></div>
      <div class="toolbar filters" v-if="['手动发送','快捷轮询','自动应答'].includes(w.tool)">
        <label><input type="checkbox" v-model="w.txHex">HEX 发送</label>
        <select v-model="w.suffix" aria-label="换行符">
          <option value="">不追加</option><option :value="'\r'">CR</option><option :value="'\n'">LF</option><option :value="'\r\n'">CRLF</option>
        </select>
        <select v-model="w.method" aria-label="校验算法"><option v-for="(t,i) in sums" :value="i" :key="t">{{t}}</option></select>
        <label v-if="w.tool!=='自动应答'">间隔 <input type="number" min="1" v-model.number="w.period"> ms</label>
      </div>
      <template v-if="w.tool==='手动发送'">
        <textarea class="mono" rows="3" v-model="w.message" @keydown.ctrl.enter="!blocked&&once(w.message)" :placeholder="w.txHex?'输入 HEX 数据，例如 01 02 FF':'输入 UTF-8 文本，Ctrl + Enter 发送'"></textarea>
        <small class="mono break" v-if="preview">发送预览 · HEX {{preview}}</small>
        <div class="row right">
          <button class="plain" @click="w.message=''">清空</button>
          <button v-if="w.jobs.has('串口')" class="danger" @click="halt(w,'串口')"><Square/>停止循环</button>
          <button v-else :disabled="!!blocked" @click="cycle(false)"><Play/>定时发送</button>
          <button class="primary" :disabled="!!blocked" @click="once(w.message)"><Send/>单次发送</button>
        </div>
      </template>
      <template v-else-if="w.tool==='快捷轮询'">
        <div class="row" v-for="(_,i) in w.commands" :key="i">
          <span class="mono">{{i+1}}</span><input v-model="w.commands[i]" class="mono flex" placeholder="输入快捷指令">
          <button :disabled="!!blocked" @click="once(w.commands[i])"><Send/>发送</button>
          <button title="移除" :disabled="w.commands.length===1" @click="w.commands.splice(i,1)"><X/></button>
        </div>
        <div class="row between">
          <button @click="w.commands.push('')"><Plus/>添加指令</button>
          <button v-if="w.jobs.has('串口')" class="danger" @click="halt(w,'串口')"><Square/>停止轮询</button>
          <button v-else class="primary" :disabled="!!blocked" @click="cycle(true)"><Play/>顺序轮询</button>
        </div>
      </template>
      <template v-else-if="w.tool==='文件与回放'">
        <div class="toolbar filters" v-if="limits">
          <label>文件限速 <input type="number" min="0" :max="limits.max||undefined" v-model.number="w.fileLimit" :disabled="w.jobs.has('文件')"> B/s</label>
          <small>0 为自动 · {{limits.source}} · {{limits.automatic?limits.automatic.toLocaleString()+' B/s':'不限速'}}</small>
          <small v-if="limits.max">自定义上限 {{limits.max.toLocaleString()}} B/s</small>
        </div>
        <div v-else class="notice">请先读取对端 UART 参数以确定文件限速。</div>
        <div class="row wrap">
          <label class="file"><Upload/>选择原始文件<input hidden ref="input" type="file" @change="choose($event)"></label>
          <span class="flex break">{{file?.name}} {{file?file.size+' B':'按原始字节发送，不附加校验'}}</span>
          <button :disabled="!!blocked||!file?.size||!limits||w.jobs.has('文件')" @click="run(sendFile)"><Send/>发送文件</button>
        </div>
        <div class="toolbar">
          <select v-model="w.traceDir" aria-label="记录方向"><option value="rx">RX</option><option value="tx">TX</option></select>
          <button @click="run(()=>save('C3Link-trace.json',saveTrace(w.capture.items(),w.traceDir)))"><Download/>导出回放记录</button>
          <label class="file"><Upload/>载入记录<input hidden type="file" accept=".json" @change="choose($event,true)"></label>
          <small>{{trace.length}} 条</small>
          <div class="spacer"></div>
          <button :disabled="!!blocked||!trace.length||w.jobs.has('文件')" @click="play"><Play/>按原时间回放</button>
        </div>
        <div class="row between"><small class="break">{{w.fileStatus}}</small>
          <button v-if="w.jobs.has('文件')" class="danger" @click="halt(w,'文件')"><Square/>停止</button>
        </div>
      </template>
      <template v-else-if="w.tool==='自动应答'">
        <div class="grid">
          <label>匹配接收内容<input v-model="w.reply.match" :disabled="w.reply.enabled"></label>
          <label>应答内容<input v-model="w.reply.answer" :disabled="w.reply.enabled"></label>
        </div>
        <div class="toolbar filters">
          <label>冷却时间 <input type="number" min="50" v-model.number="w.reply.delay" :disabled="w.reply.enabled"> ms</label>
          <small>追加与校验仅用于应答。开启后使用启动时的参数。</small>
          <div class="spacer"></div>
          <button v-if="w.reply.enabled" class="danger" @click="w.reply.enabled=false">关闭应答</button>
          <button v-else class="primary" :disabled="!!blocked" @click="reply">启用应答</button>
        </div>
      </template>
      <template v-else>
        <div class="toolbar filters">
          <select v-model="custom.type" aria-label="数据类型"><option v-for="(_,k) in widths" :key="k">{{k}}</option></select>
          <select v-model="custom.little" aria-label="字节序"><option :value="true">小端</option><option :value="false">大端</option></select>
          <label>帧长 <input type="number" v-model.number="custom.stride"> B</label>
          <label>偏移 <input type="number" v-model.number="custom.offset"> B</label>
          <button @click="parse">{{w.parsing?'重新开始':'开始解析'}}</button>
          <button v-if="w.parsing" @click="w.parsing=false">停止</button>
        </div>
        <div class="row between"><b class="rx mono">RX {{pts.at(-1)??'—'}}</b><small>{{total}} 个采样点 · 从启用时的首个接收字节对齐</small></div>
        <Chart :data="pts" :n="512" label="值" unit="点" :width="950"/>
      </template>
    </section>
  </div>
</template>
