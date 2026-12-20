<script setup lang="ts">
import { ref,computed } from 'vue'
import { Activity, Play, Square, Radio, Cable, Download } from 'lucide-vue-next'
import { sessions, startTest, stopTest, type Test } from './engine'
import { stress, run, halt, save, canWrite, rate, type Workspace } from './work'
import type { StressRun } from './engine/stress'
import RadioState from './RadioState.vue'
const p=defineProps<{w:Workspace}>()
const w=p.w, s=w.s,t=w.stress
defineEmits<{enter:[]}>()
const mode=ref<Test['kind']>(s.test?.kind||'range')
const loading=ref(false)
const pct=(a:number,b:number)=>b?(100*a/b).toFixed(2)+' %':'—'
const secs=(n:number)=>(n/1000).toFixed(1)+' s'
const metrics=computed(()=>{
  const m=s.test
  if(!m)return []
  return [
    ['信号强度',m.rssi+' dBm'],['有效速率',rate(m.rate)],['测试时间',secs(m.elapsed)],
    ['发送包数',m.tx],['接收包数',m.rx],['丢包 / 丢包率',m.lost+' / '+pct(m.lost,m.tx)],
    ['平均 RTT',m.rtt+' ms'],['最大 RTT',m.maxRtt+' ms'],['重传 / 占比',m.retries+' / '+pct(m.retries,m.tx)],
    ['断线次数',m.disconnects],['重连用时',m.reconnect+' ms']
  ]
})
const current=computed(()=>{
  void w.tick
  return t.stats?.snapshot()
})
const receiving=computed(()=>current.value?.phase==='sending'||current.value?.phase==='draining')
const phaseNames={sending:'发送中',draining:'等待在途数据',complete:'接收结束',timeout:'已超时',interrupted:'已中断'}
function stats(m:ReturnType<StressRun['snapshot']>){
  return [
    ['发送包数',m.sent],['正确接收',m.valid],['在途包',m.inFlight],['超时未收',m.timedOut],
    ['损坏包',m.damaged],['重复包',m.duplicate],['乱序包',m.reordered],['内容错误次数',m.corrupt],
    ['接收有效速率',rate(m.bytesPerSecond)],['发送时间',secs(m.sendMs)],['测试时间',secs(m.elapsedMs)],
    ['跳过字节',m.skipped],['接收中断后恢复',m.disconnects],['最近中断间隔',m.reconnection+' ms'],
    ['接收状态',phaseNames[m.phase]],['中断未确认',m.interrupted],
    ...(m.writing||m.writeFailed?[['末包写入',m.writeFailed?'失败':'未确认']]:[])
  ]
}
async function start(){
  loading.value=true
  await run(()=>s.mode==='test'?stopTest(s):startTest(s,mode.value))
  loading.value=false
}
const radio=computed(()=>w.testTab==='无线链路')
const results=computed(()=>radio.value?metrics.value:current.value?stats(current.value):[])
function report(){
  const sample=radio.value?undefined:t.stats?.snapshot()
  void run(()=>save('C3Link-test-'+Date.now()+'.json',JSON.stringify({
    time:new Date(),port:s.path,simulation:s.sim,type:radio.value?s.test?.kind:sample?.can?'CAN':'serial',
    metrics:Object.fromEntries(sample?stats(sample):metrics.value),wireless:radio.value?s.test:undefined,
    receiver:sample?.receiver,stress:sample
  },null,2)))
}
</script>
<template>
  <div class="stack">
    <section class="panel">
      <div class="tabs">
        <button :class="{active:radio}" @click="w.testTab='无线链路'"><Radio/>无线链路</button>
        <button :class="{active:!radio}" @click="w.testTab='端到端'"><Cable/>端到端压测</button>
      </div>
      <template v-if="radio">
        <p>测试数据仅在两台收发器内部传输。进入配置并连接对端后启动，停止后返回配置模式。</p>
        <template v-if="s.mode!=='data'">
          <div v-if="s.testNeedsApply" class="notice">请退出配置，待两端参数生效后重新进入测速。</div>
          <div v-if="s.config" class="row wrap"><b>本端</b><RadioState :config="s.config" :status="s.status"/></div>
          <div v-if="s.peer" class="row wrap"><b>对端</b><RadioState :config="s.peer" :status="s.remote"/></div>
        </template>
        <div class="row wrap">
          <select class="flex" aria-label="测试类型" v-model="mode" :disabled="s.mode==='test'||loading">
            <option value="range">无线距离与链路质量</option><option value="speed">无线有效吞吐量</option>
          </select>
          <button v-if="s.mode==='data'" class="primary" :disabled="s.state!=='open'" @click="$emit('enter')">进入配置</button>
          <button v-else-if="s.mode==='test'" class="danger" :disabled="loading" @click="start"><Square/>停止测试</button>
          <button v-else class="primary" :disabled="!s.remote||loading||s.testNeedsApply||s.requiresConfig||s.status?.radio?.pending||s.remote?.radio?.pending" @click="start"><Play/>{{s.remote?'开始无线测试':'等待对端连接'}}</button>
        </div>
      </template>
      <template v-else>
        <div class="notice">发送随机内容和递增序号。请使用专用测试链路，确保接收端能收到原始数据。选择同一端口时需有回环。</div>
        <div class="grid three">
          <label>发送端<input readonly :value="s.path"></label>
          <label>接收端<select v-model="t.target" :disabled="receiving"><option v-for="d in sessions" :key="d.path" :value="d.path">{{d.path}}{{s===d?' · 回环':''}}</option></select></label>
          <label>测试类型<select v-model="t.can" :disabled="receiving"><option :value="false">UART / USB 字节流</option><option :value="true">CAN 周期报文</option></select></label>
          <label>间隔 <small>ms</small><input type="number" :min="t.can?1:0" v-model.number="t.period" :disabled="receiving"></label>
          <label v-if="t.can">标准 ID <small>HEX</small><input v-model="t.id" :disabled="receiving"></label>
          <label v-else>包长 <small>16 至 4096 B</small><input type="number" min="16" max="4096" v-model.number="t.length" :disabled="receiving"></label>
          <button v-if="w.jobs.has('压测')" class="danger end" @click="halt(w,'压测')"><Square/>停止压测</button>
          <button v-else class="primary end" :disabled="!canWrite(s)||receiving" @click="run(()=>stress(w))"><Play/>{{receiving?'等待在途数据':'开始压测'}}</button>
        </div>
        <small>启动会停止该端口的其他任务。停止后按在途包数和线速继续接收，最长 60 秒。相邻有效包间隔超过 1 秒、5 个发送周期和 5 个包的传输时间时记为一次中断。</small>
      </template>
    </section>
    <section class="panel">
      <div class="row between">
        <h2><Activity/>{{radio&&s.test?s.test.kind==='range'?'链路质量':'吞吐量':'测试结果'}}
          <span class="badge good" v-if="radio?s.mode==='test':receiving"><i/>{{!radio && current?.phase==='draining'?'接收中':'测试中'}}</span>
        </h2>
        <button @click="report" :disabled="!results.length"><Download/>导出报告</button>
      </div>
      <div class="metrics" v-if="results.length">
        <div v-for="row in results" :key="row[0]"><small>{{row[0]}}</small><strong class="mono">{{row[1]}}</strong></div>
      </div>
      <div v-else class="empty"><Activity/>启动测试后在此查看统计结果</div>
      <small v-if="!radio && current">{{current.receiver}} · 包长 {{current.packetBytes}} B · {{current.can?'CAN':current.seven?'7 位兼容数据':'8 位数据'}}
        <template v-if="current.drainLimitMs"> · 停发后接收 {{secs(current.drainMs)}} / 上限 {{secs(current.drainLimitMs)}}</template>
      </small>
    </section>
  </div>
</template>
