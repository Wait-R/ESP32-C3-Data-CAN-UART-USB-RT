<script setup lang="ts">
import { ref,computed,watch,onMounted,onBeforeUnmount,nextTick } from 'vue'
import { LayoutDashboard, SlidersHorizontal, Cable, Network, FlaskConical, History, TerminalSquare, PlugZap, Monitor, Sun, Moon, Plus, X, Radio, Cpu, ArrowDownLeft, ArrowUpRight, Square, TriangleAlert, PanelLeft, CheckCircle2, KeyRound, WifiOff } from 'lucide-vue-next'
import { init, sessions, enter, leave, close, query, type Session } from './engine'
import { work, run, toast, modes, observe, halt, pad, rate } from './work'
import Home from './Home.vue'
import Connect from './Connect.vue'
import Topology from './Topology.vue'
import Settings from './Settings.vue'
import Serial from './Serial.vue'
import Can from './Can.vue'
import Tests from './Tests.vue'
import Events from './Events.vue'
import Bridge from './Bridge.vue'

const pages=[
  {id:'home',title:'设备概览',icon:LayoutDashboard},{id:'config',title:'设备配置',icon:SlidersHorizontal},
  {id:'serial',title:'串口助手',icon:Cable},{id:'can',title:'CAN 助手',icon:Network},
  {id:'test',title:'性能测试',icon:FlaskConical},{id:'log',title:'事件记录',icon:History},
  {id:'api',title:'脚本接口',icon:TerminalSquare}
]
const page=ref('home')
const themes=[{id:'system',icon:Monitor,label:'跟随系统'},{id:'light',icon:Sun,label:'浅色'},{id:'dark',icon:Moon,label:'深色'}]
const theme=ref(localStorage.getItem('c3.theme')||'system')
watch(theme,t=>{document.documentElement.dataset.theme=t;localStorage.setItem('c3.theme',t)},{immediate:true})
const current=ref('')
const s=computed(()=>sessions.find(d=>d.path===current.value))
const w=computed(()=>s.value && work(s.value))
const busy=ref(false)
const password=ref('')
const modal=ref<HTMLDialogElement>()
const prompt=ref<'add'|'enter'|'close'>('add')
const target=ref<Session>()
const slim=ref(false)
const waiting=computed(()=>!s.value && page.value!=='api')
const area=ref<HTMLElement>()
function go(id:string){
  if(!pages.some(p=>p.id===id))return
  page.value=id
  area.value?.scrollTo(0,0)
}
function connected(path:string){
  modal.value?.close()
  current.value=path
  if(page.value==='api')go('home')
}
watch(()=>sessions.map(d=>d.path),paths=>{
  if(!paths.includes(current.value)) current.value=paths[0]||''
  if(target.value&&!paths.includes(target.value.path))modal.value?.close()
})
async function ask(type:typeof prompt.value,device?:Session){
  target.value=device
  toast.value.message=''
  prompt.value=type
  password.value=''
  await nextTick()
  modal.value?.showModal()
}
async function accept(){
  const d=target.value
  if(!d || busy.value)return
  busy.value=true
  halt(work(d))
  const ok=await run(()=>prompt.value==='close'?close(d):enter(d,password.value))
  busy.value=false
  password.value=''
  if(ok || d.mode==='config')modal.value?.close()
}
async function exit(d:Session){
  busy.value=true
  await run(()=>leave(d))
  busy.value=false
}
function routeChange(e:Event){go((e as CustomEvent).detail)}
function themeChange(e:Event){
  const id=(e as CustomEvent).detail
  if(themes.some(t=>t.id===id))theme.value=id
}
const cleanup=observe()
onMounted(()=>{
  window.addEventListener('c3-route',routeChange)
  window.addEventListener('c3-theme',themeChange)
  void run(init)
})
onBeforeUnmount(()=>{
  cleanup()
  window.removeEventListener('c3-route',routeChange)
  window.removeEventListener('c3-theme',themeChange)
})
</script>
<template>
  <aside :class="{slim}">
    <div class="brand"><div><Radio/></div><strong>C3<span>Link</span></strong></div>
    <nav>
      <template v-for="(p,i) in pages" :key="p.id">
        <div v-if="[0,2,5].includes(i)" class="section-name">{{i===0?'设备管理':i===2?'调试与测量':'系统'}}</div>
        <button :title="p.title" :class="{active:p.id===page}" @click="go(p.id)"><component :is="p.icon"/><span>{{p.title}}</span></button>
      </template>
    </nav>
    <div class="theme">
      <button v-for="t in themes" :key="t.id" :title="t.label" :aria-label="t.label" :class="{active:t.id===theme}" @click="theme=t.id"><component :is="t.icon"/></button>
    </div>
    <small class="version">C3Link <span class="mono">v2.0.4</span></small>
  </aside>
  <main>
    <header>
      <button class="plain icon" title="收起或展开导航" @click="slim=!slim"><PanelLeft/></button>
      <h1>{{pages.find(p=>p.id===page)?.title}}</h1>
      <div class="spacer"></div>
      <template v-if="s&&w">
        <button v-if="w.jobs.size||w.reply.enabled" class="danger" @click="halt(w)"><Square/>停止任务 {{w.jobs.size+Number(w.reply.enabled)}}</button>
        <span class="badge" :class="s.state!=='open'?'bad':s.mode!=='data'||s.requiresConfig||s.pausedBy?'warning':'good'"><i/>{{s.state==='lost'?'等待重连':s.state!=='open'?'连接中':s.pausedBy?'业务暂停':s.mode==='data'?s.requiresConfig?'仅读取':'业务模式':s.mode==='test'?'无线测试':'配置中 · 业务暂停'}}</span>
        <button v-if="s.state==='open'&&s.mode==='data'" :disabled="busy||!!s.pausedBy" @click="ask('enter',s)"><SlidersHorizontal/>进入配置</button>
        <button v-else-if="s.state==='open'&&s.mode==='config'" class="primary" :disabled="busy" @click="exit(s)">退出配置</button>
        <button v-else-if="s.mode==='test'" @click="go('test')">查看测试</button>
      </template>
      <button v-if="sessions.length||page==='api'" @click="ask('add')" class="primary"><Plus/>添加设备</button>
    </header>
    <div v-if="sessions.length" class="tabs sessions">
      <div class="row" v-for="d in sessions" :key="d.path" :class="{active:s===d}">
        <button @click="current=d.path"><component :is="d.state==='lost'?WifiOff:d.sim?Cpu:PlugZap"/>{{d.path}}<small v-if="d.config">{{d.config.name}}</small><i v-if="work(d).jobs.size||work(d).reply.enabled"></i></button>
        <button :title="'关闭 '+d.path" class="icon" @click="ask('close',d)"><X/></button>
      </div>
    </div>
    <article ref="area">
      <div v-if="waiting" class="start">
        <div class="intro">
          <section class="hero">
            <div class="row mono"><Radio/>ESP32-C3 <b>·</b> ESP-NOW</div>
            <h1>无线收发器工作台</h1>
            <p>{{page==='home'?'连接一台收发器，即可管理两端。':page==='serial'?'打开任意串口，或选择模拟器调试收发。':'请先连接设备，再使用'+pages.find(p=>p.id===page)?.title+'。'}}</p>
            <Topology/>
          </section>
          <div class="panel">
            <h2><PlugZap/>首次使用</h2>
            <ol>
              <li>装好天线，给两台未配对的收发器供电。</li>
              <li>短按一台的按键。附近有多个候选时，两台都需短按。</li>
              <li>绿灯常亮后，两端 UART1 可按 115200 · 8N1 通信。</li>
            </ol>
          </div>
        </div>
        <Connect @connected="connected"/>
      </div>
      <Bridge v-show="page==='api'"/>
      <template v-if="s&&w&&page!=='api'">
        <div v-if="s.sim" class="sim-note"><Cpu/>模拟器 · 仅用于功能验证，链路指标为模拟值</div>
        <div v-if="s.state==='lost'" class="notice"><WifiOff/>端口连接已中断，自动任务已停止。如未识别到原设备，请关闭后重新打开。</div>
        <div v-if="s.pausedBy" class="notice">{{s.pausedBy}} 正在管理关联设备，业务暂停。</div>
        <div v-else-if="s.state==='open'&&s.requiresConfig&&s.mode==='data'" class="notice">当前路径需要重新确认。端口仅接收，请进入配置核对路径，退出后再发送。</div>
        <div v-if="s.mode==='test'&&page!=='test'" class="notice">设备正在执行无线测试。<button @click="go('test')">返回测试</button></div>
        <div :key="s.path">
          <Home v-if="page==='home'" :w="w" @go="go"/>
          <template v-if="page==='config'">
            <section v-if="s.mode==='data'" class="panel gate">
              <SlidersHorizontal/>
              <h2>配置 {{s.path}}</h2>
              <p>进入时暂停两端业务，立即丢弃积压数据。<br>配置应用后自动保存，退出后恢复业务。</p>
              <button class="primary" :disabled="s.state!=='open'||busy||!!s.pausedBy" @click="ask('enter',s)">进入配置</button>
            </section>
            <Settings v-if="s.mode==='config'&&s.config" :w="w"/>
            <section v-else-if="s.mode==='config'" class="panel gate">
              <p>设备已进入配置，尚未读取参数。</p>
              <button @click="run(()=>query(s!))">重新读取</button>
            </section>
          </template>
          <Serial v-if="page==='serial'" :w="w"/>
          <Can v-if="page==='can'" :w="w"/>
          <Tests v-if="page==='test'" :w="w" @enter="ask('enter',s)"/>
          <Events v-if="page==='log'" :w="w"/>
        </div>
      </template>
    </article>
    <footer>
      <template v-if="w&&s">
        <b>{{s.path}}</b><span>{{s.options.baud}} · {{s.options.bits}}{{s.options.parity[0].toUpperCase()}}{{s.options.stop}}</span>
        <span>{{s.config?'M'+pad(s.config.mode)+' '+modes[s.config.mode]:'未读取设备配置'}}</span>
        <span v-if="s.status&&!s.sim">{{s.status.viaUSB?'USB':'UART1'}}</span>
        <div class="spacer"></div>
        <span class="rx"><ArrowDownLeft/>RX {{rate(w.rx.at(-1)||0)}} · {{s.rx}} B</span>
        <span class="tx"><ArrowUpRight/>TX {{rate(w.tx.at(-1)||0)}} · {{s.tx}} B</span>
      </template>
      <template v-else><span><PlugZap/>尚未连接</span><div class="spacer"></div>USB · UART · CAN</template>
    </footer>
  </main>
  <dialog ref="modal" @close="password=''" @cancel="busy&&$event.preventDefault()">
    <button class="plain close icon" title="取消" :disabled="busy" @click="modal?.close()"><X/></button>
    <Connect v-if="prompt==='add'" @connected="connected"/>
    <form v-else-if="target" class="panel" @submit.prevent="accept">
      <h2>{{prompt==='enter'?'进入设备配置':'关闭连接'}} · {{target.path}}</h2>
      <template v-if="prompt==='enter'">
        <div class="notice"><TriangleAlert/>将停止发送任务，两端业务暂停并清空缓存。仅对 C3Link 发送配置请求。</div>
        <label><span class="row"><KeyRound/>配置密码</span><input type="password" v-model="password" autocomplete="off" placeholder="未启用密码时留空"></label>
      </template>
      <p v-else>停止当前端口的任务并清除工作台记录。设备上的配置与历史记录将保留。</p>
      <div class="row right">
        <button type="button" :disabled="busy" @click="modal?.close()">取消</button>
        <button class="primary" :disabled="busy">{{busy?'处理中…':prompt==='enter'?'暂停并进入':'关闭连接'}}</button>
      </div>
    </form>
    <div v-if="toast.message&&toast.error" class="warn" role="alert">{{toast.message}}</div>
  </dialog>
  <div v-if="toast.message&&!modal?.open" class="toast" :class="{error:toast.error}" @click="toast.message=''" role="status"><component :is="toast.error?TriangleAlert:CheckCircle2"/>{{toast.message}}</div>
</template>
