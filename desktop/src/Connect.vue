<script setup lang="ts">
import { ref, reactive, computed, watch } from 'vue'
import { Cable, Cpu, PlugZap, RefreshCw, RadioTower, SlidersHorizontal, ChevronRight, Usb, Check } from 'lucide-vue-next'
import { ports, sessions, open, refresh, type Port, type SerialOptions } from './engine'
import { run, ensure } from './work'
import SerialFields from './SerialFields.vue'
const emit=defineEmits<{connected:[string]}>()
const path=ref('')
const options=reactive<SerialOptions>({baud:115200,bits:8,parity:'none',stop:1})
const busy=ref(false)
const refreshing=ref(false)
const recent=ref(localStorage.getItem('c3.port')||'')
const advanced=ref(false)
const available=computed(()=>ports.value.filter(p=>!sessions.some(s=>s.path===p.path)))
const real=computed(()=>available.value.filter(p=>!p.path.startsWith('SIM-')))
const sims=computed(()=>available.value.filter(p=>p.path.startsWith('SIM-')))
const usb=(n:number)=>n.toString(16).padStart(4,'0').toUpperCase()
function label(p:Port){
  return p.vid===0x303a?'Espressif · 可能是 C3Link':p.product || '通用串口'
}
let manual=false
function choose(port:string){
  manual=true
  path.value=port
}
watch(available, list=>{
  // The simulator list arrives first. Reconsider automatic defaults when
  // Windows finishes enumerating ports, but preserve an explicit selection.
  const current=list.find(p=>p.path===path.value)
  if(current&&manual)return
  if(!current)manual=false
  const preferred=list.find(p=>p.path===recent.value)
  const physical=real.value.find(p=>p.path===path.value)||real.value[0]
  path.value=preferred?.path||physical?.path||sims.value[0]?.path||''
},{immediate:true})
watch(path, port=>{
  try {Object.assign(options,JSON.parse(localStorage.getItem('c3.serial.'+port)||'null')||{baud:115200,bits:8,parity:'none',stop:1})}catch{}
},{immediate:true})
async function connect(){
  busy.value=true
  const port=path.value,opts={...options}
  await run(async()=>{
    ensure(opts.baud,1,4000000,'主机波特率')
    await open(port,opts)
    localStorage.setItem('c3.port',port)
    localStorage.setItem('c3.serial.'+port,JSON.stringify(opts))
    emit('connected',port)
  })
  busy.value=false
}
async function scan(){
  refreshing.value=true
  await run(refresh)
  refreshing.value=false
}
</script>
<template>
  <section class="panel connection">
    <div class="row between">
      <h2><Cable/>连接端口</h2>
      <button class="plain" :disabled="refreshing" @click="scan"><RefreshCw :class="{spin:refreshing}"/>刷新</button>
    </div>
    <div class="eyebrow">本机串口 <b>{{real.length}}</b></div>
    <div v-if="!real.length" class="no-device"><Usb/>{{ports.length===sims.length?'等待 USB 或串口设备接入':'暂无空闲串口'}}</div>
    <div class="port-list">
      <button class="port" v-for="p in real" :key="p.path" :class="{selected:p.path===path}" @click="choose(p.path)">
        <Usb/><span><b>{{p.path}}</b> {{label(p)}}<small v-if="p.vid!==undefined && p.pid!==undefined">VID {{usb(p.vid)}} · PID {{usb(p.pid)}} {{p.serial}}</small></span>
        <small v-if="p.path===recent">上次连接</small><Check v-if="p.path===path"/>
      </button>
    </div>
    <div class="eyebrow">模拟器 <b>{{sims.length}}</b></div>
    <div class="row">
      <button v-for="p in sims" class="port flex" :key="p.path" :class="{selected:p.path===path}" @click="choose(p.path)">
        <Cpu/><span><b>{{p.path}}</b><small>{{p.path===recent?'上次连接':'虚拟收发器'}}</small></span>
        <Check v-if="p.path===path"/>
      </button>
      <small v-if="!sims.length">暂无空闲模拟器</small>
    </div>
    <button class="params" @click="choose(path);advanced=!advanced"><SlidersHorizontal/>主机串口参数
      <strong class="mono grow-right">{{options.baud}} · {{options.bits}}{{options.parity[0].toUpperCase()}}{{options.stop}}</strong>
      <ChevronRight :style="{transform: advanced?'rotate(90deg)':''}"/>
    </button>
    <SerialFields v-if="advanced" :value="options"/>
    <button class="primary wide" :disabled="busy || !path" @click="connect"><PlugZap/>{{busy?'连接中…':'打开 '+path}}</button>
    <div class="note"><RadioTower/>打开后仅接收数据。配置 C3Link 需手动进入配置模式。</div>
  </section>
</template>
