<script setup lang="ts">
import { ref, computed, watch } from 'vue'
import { Save, Upload, Download, RefreshCw, Radio, Cpu, KeyRound, Lightbulb, RadioTower, ArrowLeftRight } from 'lucide-vue-next'
import { apply, bindingKey, query, pair, unpair, setPassword, reset, ledTest, defaultConfig, type Config } from './engine'
import {pack, unpack} from './engine/codec'
import { radios, canRates, modes, pad, save, run, pickFile, type Workspace } from './work'
import SerialFields from './SerialFields.vue'
const p=defineProps<{w:Workspace}>()
const s=p.w.s
if(!p.w.draft)p.w.draft={identity:bindingKey(s),stale:false,local:{...s.config!},peer:{...s.peer||defaultConfig()},peerMac:s.remote?.mac,
  base:{...s.config!},peerBase:{...s.peer||defaultConfig()},conflicts:[]}
const draft=p.w.draft
const {local,peer}=draft
const password=ref('')
const color=ref('#00d8aa')
const busy=ref(false)
const result=ref('')
const arm=ref('')
const wireless=computed(()=>local.mode<=4)
const remote=computed(()=>wireless.value&&!!s.peer)
const sides=computed(()=>[
  {id:'本端',mac:s.status?.mac,c:local,status:s.status},
  ...remote.value?[{id:'对端',mac:s.remote?.mac,c:peer,status:s.remote}]:[]
])
// A draft can survive tab changes. Merge snapshots field by field, even on remount.
function merge(side:string,form:Config,base:Config,device:Config){
  const clashes:string[]=[]
  for(const key of Object.keys(device) as (keyof Config)[]){
    if(form[key]===base[key]) Object.assign(form,{[key]:device[key]})
    if(form[key]===device[key]) Object.assign(base,{[key]:device[key]})
    else if(device[key]!==base[key]) clashes.push(side+' '+key)
  }
  return clashes
}
function syncDraft(){
  if(!s.config)return
  if(draft.identity!==bindingKey(s)){
    draft.stale=true
    draft.identity=bindingKey(s)
    Object.assign(local,s.config)
    Object.assign(draft.base,s.config)
    Object.assign(peer,s.peer||defaultConfig())
    Object.assign(draft.peerBase,peer)
    draft.peerMac=s.remote?.mac
    arm.value=''
  }
  const conflicts=merge('本端',local,draft.base,s.config)
  if(s.peer && s.remote?.mac){
    if(draft.peerMac!==s.remote.mac){
      Object.assign(peer,s.peer)
      Object.assign(draft.peerBase,s.peer)
      draft.peerMac=s.remote.mac
    }
    if(remote.value) conflicts.push(...merge('对端',peer,draft.peerBase,s.peer))
  }
  draft.conflicts=conflicts
}
watch([()=>bindingKey(s),()=>s.config,()=>s.peer,()=>s.remote?.mac,remote],syncDraft,{immediate:true})
watch([local,peer],()=>{result.value=''}, {flush:'sync'})
const bus=computed(()=>local.mode%2?'UART1':'CAN')
const ports=computed(()=>{
  const b=bus.value
  if(local.mode===7)return ['UART1 / USB','原路返回']
  if(local.mode<=2)return [b,b]
  return local.usbEnd||!wireless.value ? ['USB',b]:[b,'USB']
})
const has=(side:string,port:string)=>wireless.value?ports.value[side==='本端'?0:1]===port:local.mode===7||ports.value.includes(port)
const safe=(cfg:Config)=>unpack(pack(cfg))
function files(){
  const a=safe(local)
  if(!wireless.value&&s.config)a.enc=s.config.enc
  const b=remote.value?safe({...peer,mode:a.mode,usbEnd:!a.usbEnd,enc:a.enc,reliable:a.reliable,radio:a.radio}):undefined
  return {schema:'C3Link',version:2,local:a,peer:b}
}
async function load(event:Event){
  const f=pickFile(event)
  if(!f)return
  await run(async()=>{
    if(f.size>65536)throw Error('配置文件过大')
    const data=JSON.parse(await f.text())
    if(data?.schema!=='C3Link'||data.version!==2||!data.local)throw Error('需要 C3Link v2 配置文件')
    const a=safe(data.local), b=data.peer?safe(data.peer):undefined
    Object.assign(local,a)
    if(b)Object.assign(peer,b)
    result.value='已导入预览，尚未写入。'+(b&&!s.peer?'对端不可用，将仅修改本端。':s.peer&&!b&&a.mode<=4?'对端将同步路径和无线设置，沿用当前接口参数。':'请核对两端设备和参数。')
  })
}
async function action(fn:()=>Promise<unknown>,message=''){
  if(busy.value)return
  busy.value=true
  arm.value=''
  result.value=''
  const ok=await run(fn,message)
  if(ok)result.value=message
  busy.value=false
  return ok
}
async function reload(){
  await action(async()=>{
    await query(s)
    Object.assign(local,s.config)
    if(s.peer)Object.assign(peer,s.peer)
    draft.identity=bindingKey(s)
    draft.stale=false
    syncDraft()
  },'已从设备读取配置')
}
function submit(){
  void action(async()=>{
    syncDraft()
    if(draft.stale)throw Error('绑定已改变，请重新读取后核对')
    if(draft.conflicts.length)throw Error('设备参数已变化，请重新读取后核对')
    const params=files()
    await apply(s,params.local,params.peer)
  },remote.value?'本端保存成功 · 对端保存成功':'本端保存成功 · 对端未修改')
}
function exportConfig(){
  void run(()=>save('C3Link-'+s.path+'-M'+pad(local.mode)+'.json',JSON.stringify(files(),null,2)))
}
function light(){
  const value=parseInt(color.value.slice(1),16)
  void action(()=>ledTest(s,value>>>16,(value>>>8)&255,value&255),'已发送本端灯光测试')
}
function confirmAction(name:string,fn:()=>Promise<unknown>){
  if(name!==arm.value){arm.value=name;return}
  void action(fn,name+'指令已执行')
}
const confirmText=(name:string)=>arm.value===name?'再次点击确认'+name:name
</script>
<template>
  <div class="stack settings">
    <div class="toolbar sticky">
      <button @click="reload" :disabled="busy" title="覆盖当前草稿"><RefreshCw/>重新读取</button>
      <label class="file"><Upload/>导入 JSON<input hidden type="file" accept=".json" @change="load"></label>
      <button @click="exportConfig"><Download/>导出 JSON</button>
      <div class="spacer"></div>
      <button class="primary" :disabled="busy||draft.stale||draft.conflicts.length>0||s.state!=='open'" @click="submit"><Save/>{{remote?'应用并保存两端':'应用并保存本端'}}</button>
    </div>
    <div v-if="draft.stale" role="alert" class="notice">绑定关系已改变，旧草稿已清除。请点击“重新读取”并核对两端设备。</div>
    <div v-if="draft.conflicts.length" role="alert" class="notice">设备和草稿同时修改了 {{draft.conflicts.join('、')}}。请导出草稿留存或点击“重新读取”获取设备参数，再核对后保存。</div>
    <div v-if="result" class="note success">{{result}}</div>
    <div v-if="s.requiresConfig" class="notice">请先重新读取配置，核对设备上已保存的参数。</div>
    <div v-else-if="s.testNeedsApply" class="notice">请退出配置，等待两端恢复后重新进入，再执行无线测试。</div>
    <section class="panel">
      <h2><ArrowLeftRight/>业务路径</h2>
      <div class="row wrap">
        <label class="flex">工作模式<select v-model="local.mode">
          <option v-for="(mode,i) in modes.slice(1)" :key="i" :value="i+1">M{{pad(i+1)}} · {{mode}}</option>
        </select></label>
        <label v-if="[3,4].includes(local.mode)" class="flex">USB 位置<select v-model="local.usbEnd"><option :value="true">本端</option><option :value="false">对端</option></select></label>
        <div class="path"><b>{{ports[0]}}</b><ArrowLeftRight/>{{wireless?'ESP-NOW':'本机'}}<ArrowLeftRight/><b>{{ports[1]}}</b></div>
      </div>
      <div class="notice" v-if="[5,6].includes(local.mode)">本地模式仅保存本机设置。固件 2.0.2 起，本地模式会关闭无线。两台设备都处于本地模式时，切回无线需分别直连两台设备配置。</div>
      <div class="notice" v-if="wireless&&!s.peer">对端不可用。仅可修改本端，配对或连接恢复后请重新核对两端设置。</div>
      <div v-if="wireless" class="grid three">
        <label>无线预设<select v-model="local.radio"><option v-for="(v,k) in radios" :key="k" :value="k">{{v}}</option></select></label>
        <label>传输策略<select v-model="local.reliable"><option :value="true">可靠 · 缓存补发</option><option :value="false">实时 · 丢弃过期数据</option></select></label>
        <label>无线数据加密<select v-model="local.enc" :disabled="!!s.status?.peer&&!s.peer"><option :value="true">开启</option><option :value="false">关闭</option></select></label>
      </div>
    </section>
    <div class="grid" :class="{solo:!remote}">
      <section class="panel" v-for="side in sides" :key="side.id">
        <h2><Cpu/>{{side.id}}参数 <small class="mono grow-right">{{side.mac}}</small></h2>
        <label>设备名称 <small>最多 24 字节</small><input v-model="side.c.name" maxlength="24"></label>
        <template v-if="has(side.id,'UART1')">
          <h3>UART1</h3>
          <SerialFields :value="side.c"/>
        </template>
        <template v-if="has(side.id,'CAN')">
          <div class="grid">
            <label>CAN 速率<select v-model="side.c.can"><option v-for="n in canRates" :value="n*1000" :key="n">{{n}} kbit/s</option></select></label>
            <label>总线工作方式<select v-model="side.c.listen"><option :value="false">正常收发</option><option :value="true">只监听</option></select></label>
          </div>
        </template>
        <label v-if="has(side.id,'USB')&&![4,6].includes(local.mode)">USB 方式<select v-model="side.c.usb"><option value="raw">透明字节流</option><option value="packet">C3Link 协议</option></select></label>
        <div v-else-if="has(side.id,'USB')" class="note">USB 使用 C3Link 经典 CAN 报文封装</div>
        <div class="grid">
          <label>RGB 亮度 <small>%</small><input type="number" v-model.number="side.c.led" min="0" max="100"></label>
          <label>分压电阻 <small>Ω</small><input type="number" v-model.number="side.c.resistor" min="3300" max="100000"></label>
        </div>
        <div class="grid three">
          <label>恢复 <small>°C</small><input type="number" v-model.number="side.c.resume"></label>
          <label>告警 <small>°C</small><input type="number" v-model.number="side.c.warn"></label>
          <label>停机 <small>°C</small><input type="number" v-model.number="side.c.protect"></label>
        </div>
        <small>当前 {{side.status?.temp??'—'}} °C · 历史最高 {{side.status?.peak??'—'}} °C</small>
      </section>
    </div>
    <section class="panel">
      <h2><Radio/>本端管理 <small>下方操作立即执行，独立于配置草稿</small></h2>
      <div class="row wrap">
        <span class="row"><RadioTower/>{{s.status?.radioRunning===false?'无线已关闭 · ':''}}{{s.status?.pairing?'配对中…':s.status?.peer||'未配对'}}</span>
        <button :disabled="busy||s.status?.pairing" @click="action(()=>pair(s),'已发起配对，请查看绑定状态')">发起配对</button>
        <button v-if="s.status?.peer" class="danger" :disabled="busy" @click="confirmAction('解除绑定',()=>unpair(s))">{{confirmText('解除绑定')}}</button>
        <div class="spacer"></div>
        <input class="color" aria-label="灯光颜色" type="color" v-model="color">
        <button :disabled="busy" @click="light"><Lightbulb/>测试灯光</button>
      </div>
      <div class="row wrap">
        <KeyRound/><span>密码{{s.status?.password?'已启用':'已关闭'}}</span>
        <input type="password" class="flex" v-model="password" placeholder="新密码，最多 32 字节" autocomplete="new-password">
        <button :disabled="busy||!password" @click="action(()=>setPassword(s,password),'密码已更新').then(ok=>{if(ok)password=''})">设置密码</button>
        <button v-if="s.status?.password" class="danger" :disabled="busy" @click="confirmAction('关闭密码',()=>setPassword(s,''))">{{confirmText('关闭密码')}}</button>
      </div>
      <div class="row wrap">
        <button :disabled="busy" @click="confirmAction('重启',()=>reset(s,false))">{{confirmText('重启')}}</button>
        <button :disabled="busy" class="danger" @click="confirmAction('恢复出厂',()=>reset(s,true))">{{confirmText('恢复出厂')}}</button>
        <small>恢复出厂会清除用户参数、密码和绑定信息。</small>
      </div>
    </section>
  </div>
</template>
