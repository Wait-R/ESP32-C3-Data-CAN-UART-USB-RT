<script setup lang="ts">
import { watch, ref, computed, shallowRef, nextTick } from 'vue'
import { Pause, Play, Trash2, Download } from 'lucide-vue-next'
import { hex, concat, type RecordItem, type Dir } from './data'
import { time, pad, save, run, type Workspace } from './work'
const props=defineProps<{w:Workspace,can?:boolean}>()
const w=props.w
const capture=props.can?w.canCapture:w.capture
const paused=ref(false)
const auto=ref(true)
const stamp=ref(true)
const wrap=ref(true)
const filter=ref('')
const dir=ref<'all'|Dir>('all')
const el=ref<HTMLElement>()
const page=ref(0)
const count=ref(0)
const dropped=ref(0)
const rows=shallowRef<RecordItem[]>([])
const frozen=shallowRef<RecordItem[]>([])
let lastId=-1
const hexId=(f:NonNullable<RecordItem['frame']>)=>f.id.toString(16).toUpperCase().padStart(f.ext?8:3,'0')
function render(r:RecordItem){
  if(r.frame)return (r.frame.rtr?'远程请求':hex(r.frame.data))
  return w.rxHex?hex(r.bytes):r.text||''
}
function update(force=false) {
  const last=capture.items(1)[0]?.id??0
  if(!force&&(paused.value||last===lastId))return
  lastId=last
  dropped.value=capture.dropped
  const needle=filter.value.trim().toLowerCase()
  const list=paused.value?frozen.value:capture.items()
  const items:RecordItem[]=[]
  for(let i=list.length-1;i>=0;i--){
    const r=list[i]
    if(dir.value!=='all'&&dir.value!==r.dir)continue
    if(needle && !(r.frame?hexId(r.frame)+' '+render(r):render(r)).toLowerCase().includes(needle))continue
    items.push(r)
    if(items.length>(page.value+1)*150)break
  }
  count.value=items.length
  rows.value=items.slice(page.value*150,page.value*150+150).reverse()
  if(auto.value&&!paused.value)void nextTick(()=>{if(el.value)el.value.scrollTop=el.value.scrollHeight})
}
watch(()=>w.tick,()=>update(),{immediate:true})
watch([dir,filter,()=>w.rxHex],()=>{page.value=0;update(true)})
watch(auto,()=>update(true))
watch(paused,b=>{frozen.value=b?capture.items():[];page.value=0;update(true)})
function clear(){
  w.capture.clear()
  w.canCapture.clear()
  w.passiveDecoder.reset()
  frozen.value=[]
  page.value=0
  update(true)
}
function download(binary=false){
  void run(()=>{
    const all=capture.items()
    const id=w.s.path+'-'+Date.now()
    if(binary){
      const packets=all.filter(r=>r.dir==='rx').map(r=>r.bytes)
      if(!packets.length)throw Error('没有可保存的 RX 数据')
      return save(id+'.bin',concat(...packets))
    }
    if(!all.length)throw Error('没有可保存的记录')
    const text=all.map(r=>[r.id,new Date(r.time).toISOString(),r.dir.toUpperCase(),
      ...r.frame?[hexId(r.frame),r.frame.ext?'EXT':'STD',r.frame.rtr?'RTR':'DATA',r.frame.dlc]:[],render(r)].join('\t')).join('\r\n')
    return save(id+'.txt',text)
  })
}
function jump(n:number){
  if(!paused.value)paused.value=true
  void nextTick(()=>{page.value+=n;update(true)})
}
</script>
<template>
  <section class="panel capture">
    <div class="toolbar">
      <h2>{{can?'CAN 报文':'收发记录'}}</h2>
      <span v-if="paused" class="warn">显示已暂停，仍在采集</span>
      <div class="spacer"/>
      <button @click="paused=!paused"><component :is="paused?Play:Pause"/>{{paused?'继续':'暂停'}}</button>
      <button @click="download()"><Download/>保存记录</button>
      <button v-if="!can" @click="download(true)">RX 原始文件</button>
      <button title="清空本端口所有收发记录" aria-label="清空收发记录" @click="clear"><Trash2/></button>
    </div>
    <div class="toolbar filters">
      <input type="search" v-model="filter" placeholder="搜索当前记录" class="flex">
      <select v-model="dir" aria-label="显示方向"><option value="all">双向</option><option value="rx">RX</option><option value="tx">TX</option></select>
      <label v-if="!can"><input type="checkbox" v-model="w.rxHex">HEX</label>
      <label v-if="!can"><input type="checkbox" v-model="stamp">时间戳</label>
      <label v-if="!can"><input type="checkbox" v-model="wrap">换行</label>
      <label><input type="checkbox" v-model="auto">自动滚动</label>
    </div>
    <div ref="el" class="console mono">
      <div v-if="!rows.length" class="empty">{{filter?'没有匹配的记录':'等待收发数据'}}</div>
      <table v-else-if="can">
        <thead><tr><th>序号</th><th>时间戳</th><th>方向</th><th>ID · HEX</th><th>格式</th><th>类型</th><th>DLC</th><th>数据 · HEX</th></tr></thead>
        <tbody><tr v-for="r in rows" :key="r.id" :class="r.dir">
          <td>{{r.id}}</td><td>{{time(r.time,true)}}</td><td>{{r.dir.toUpperCase()}}</td>
          <td>{{hexId(r.frame!)}}</td><td>{{r.frame!.ext?'扩展':'标准'}}</td><td>{{r.frame!.rtr?'远程':'数据'}}</td><td>{{r.frame!.dlc}}</td><td>{{render(r)}}</td>
        </tr></tbody>
      </table>
      <template v-else><div v-for="r in rows" :key="r.id" :class="['line',r.dir]">
        <small>{{stamp?time(r.time,true):pad(r.id,3)}}</small><b>{{r.dir.toUpperCase()}}</b>
        <span :class="{wrap}">{{render(r)}}</span>
      </div></template>
    </div>
    <div class="row">
      <small>{{can?'CAN':'串口'}}缓存 {{capture.count.toLocaleString()}} 条 · {{(capture.size/1024).toFixed(1)}} KiB</small>
      <small class="warn" v-if="dropped">已淘汰 {{dropped}} 条</small>
      <div class="spacer"></div>
      <button class="plain" :disabled="count<=(page+1)*150" @click="jump(1)">较早</button>
      <small>{{page+1}}</small>
      <button class="plain" :disabled="!page" @click="jump(-1)">较新</button>
    </div>
  </section>
</template>
