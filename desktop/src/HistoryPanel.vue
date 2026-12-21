<script setup lang="ts">
import { computed, onBeforeUnmount, ref, shallowRef, watch } from 'vue'
import { Database, Download, RefreshCw } from 'lucide-vue-next'
import { bindingKey, history, type Session } from './engine'
import { historyBlock, historyViews, type HistorySnapshot, type HistoryKind, type HistoryRow, type HistoryEvent, type Trend } from './engine/history'
import { duration, pad, run, save, stamp } from './work'
import HistoryChart from './HistoryChart.vue'

const { s } = defineProps<{ s: Session }>()
const tabs = [
  [4, '生命周期'], [1, '事件黑匣子'], [2, '温度与无线链路'], [3, 'CAN 故障'],
] as const
const kind = ref<HistoryKind>(4)
const target = ref(0)
const device = computed(() => target.value ? s.remote : s.status)
const blocked = computed(() => historyBlock(s, target.value))
const current = shallowRef<HistorySnapshot>()
const rows = computed(() => current.value?.rows ?? [])
const flags = computed(() => current.value?.flags ?? 0)
const next = computed(() => current.value?.next ?? 0)
const updated = computed(() => current.value?.updated ?? 0)
const viewKey = () => target.value+'-'+kind.value
const busy = ref(false)
const error = ref('')
const pageSize = 32
const page = ref(0)
const view = computed(() => rows.value.slice(page.value * pageSize, (page.value + 1) * pageSize))
const events = computed(() => view.value.filter((r): r is HistoryEvent => r.kind===1 || r.kind===3))
const trends = computed(() => view.value.filter((r): r is Trend => r.kind===2))
const life = computed(() => {
  const row = rows.value[0]
  return row?.kind===4 ? row : null
})
const ratio = computed(() => {
  const r = life.value
  if (!r || !BigInt(r.expectedSeconds)) return '—'
  return Number(BigInt(r.onlineSeconds) * 1000n / BigInt(r.expectedSeconds)) / 10 + '%'
})
const summary = computed(() => {
  const percent = trends.value.flatMap(r => r.online === null ? [] : [r.online])
  const weak = trends.value.flatMap(r => r.weakest === null ? [] : [r.weakest])
  return [
    ['最低在线率', percent.length ? Math.min(...percent)+'%' : '—'],
    ['最弱信号', weak.length ? Math.min(...weak)+' dBm' : '—'],
    ['重传', trends.value.reduce((n,r)=>n+r.retries,0)],
    ['断线', trends.value.reduce((n,r)=>n+r.disconnects,0)],
  ]
})
const context = (r: HistoryEvent) =>
  ['链路同步','无线开启','过温','只监听','配置中','NTC 异常'].filter((_,i)=>r.flags & 1<<i).join(' · ') || '—'
const number = (n: string | number) => BigInt(n).toLocaleString('zh-CN')
const temperature = (n: number | null) => n===null ? '—' : n.toFixed(1)+' °C'
const signal = (n: number | null) => n===null ? '—' : n+' dBm'

// The session queue serializes each command. Stop between pages when the endpoint,
// tab or configuration session changes, even if an old response arrives late.
let revision = 0
async function load(more = false) {
  const source = device.value
  const identity = bindingKey(s)
  if (!source || !identity || blocked.value || busy.value || (more && !next.value)) return
  busy.value = true
  error.value = ''
  const id = ++revision
  let cursor = more ? next.value : 0
  const batch: HistoryRow[] = []
  let status = 0
  try {
    do {
      const reply = await history(s, kind.value, target.value, cursor)
      if (id !== revision) return
      status = reply.flags
      batch.push(...reply.rows)
      cursor = reply.next
    } while (cursor && batch.length < pageSize && batch.length % 8 === 0)
    const snapshot = { mac: source.mac, fw: source.fw, updated: Date.now(),
      next: cursor, flags: status, rows: more ? rows.value.concat(batch) : batch }
    current.value = snapshot
    historyViews(s, identity).set(viewKey(), snapshot)
    page.value = more ? Math.max(0, Math.ceil(snapshot.rows.length/pageSize)-1) : 0
  } catch (e) {
    if (id === revision) error.value = e instanceof Error ? e.message : String(e)
  } finally {
    if (id === revision) busy.value = false
  }
}
watch([kind, target, () => device.value?.mac, () => bindingKey(s), blocked], () => {
  ++revision
  busy.value = false
  const cached = historyViews(s, bindingKey(s)).get(viewKey())
  if (cached !== current.value) page.value = 0
  current.value = cached
  error.value = ''
  if (!blocked.value && !cached) void load()
}, { immediate: true })
onBeforeUnmount(() => { ++revision })

function exportHistory() {
  const snapshot = current.value
  if (!snapshot) return
  const data = { version:1, kind:kind.value, target:target.value, mac:snapshot.mac,
    fw:snapshot.fw, simulated:s.sim, readAt:new Date(snapshot.updated).toISOString(),
    offline:!!blocked.value, flags:snapshot.flags, next:snapshot.next, rows:snapshot.rows }
  void run(() => save(s.path+'-'+data.mac.replaceAll(':','')+'-history-'+data.kind+'.json', JSON.stringify(data,null,2)))
}
</script>
<template>
  <section class="panel">
    <div class="row wrap">
      <h2><Database/>历史诊断</h2>
      <select v-model="target" aria-label="历史记录来源">
        <option :value="0">本端</option>
        <option :value="1">对端</option>
      </select>
      <small class="mono">{{current?.mac || device?.mac}}</small>
      <small v-if="s.sim">历史示例</small>
      <div class="spacer"/>
      <button :disabled="!!blocked || busy" @click="load()"><RefreshCw :class="{spin:busy}"/>读取最新</button>
      <button :disabled="!rows.length || busy" @click="exportHistory"><Download/>导出已读 JSON</button>
    </div>
    <div class="tabs">
      <button v-for="[id,title] in tabs" :key="id" :class="{active:kind===id}" @click="kind=id">{{ title }}</button>
    </div>
    <p v-if="blocked && updated" class="notice">离线快照 · {{blocked}}。已读内容可导出，恢复连接后可继续翻页或读取最新。</p>
    <p v-else-if="blocked">{{blocked}}</p>
    <div v-if="error" role="alert" class="notice">{{error}}{{updated?'，仍显示上次读取结果':''}}</div>
    <template v-if="updated">
      <div v-if="!(flags&1)" class="notice">历史分区不可用，生命周期仅统计本次启动。请检查分区表和固件。</div>
      <div v-else-if="flags&2" class="notice">设备报告历史写入异常，记录可能不完整。</div>
      <div v-if="life" class="life">
        <dl>
          <dt>启动次数</dt><dd>{{number(life.boots)}}</dd>
          <dt>运行时间</dt><dd>{{number(life.seconds)}} s</dd>
          <dt>历史最高温</dt><dd>{{temperature(life.peak)}}</dd>
          <dt>过温保护</dt><dd>{{number(life.protections)}}</dd>
          <dt>NTC 异常</dt><dd>{{number(life.ntcFaults)}}</dd>
          <dt>丢失日志</dt><dd>{{number(life.lostRecords)}}</dd>
        </dl>
        <dl>
          <dt>业务接收</dt><dd>{{number(life.rxBytes)}} B</dd>
          <dt>业务发送</dt><dd>{{number(life.txBytes)}} B</dd>
          <dt>丢弃</dt><dd>{{number(life.drops)}}</dd>
          <dt>接口错误</dt><dd>{{number(life.errors)}}</dd>
          <dt>重传</dt><dd>{{number(life.retries)}}</dd>
          <dt>断线</dt><dd>{{number(life.disconnects)}}</dd>
        </dl>
        <dl>
          <dt>CAN 接收</dt><dd>{{number(life.canRx)}} 帧</dd>
          <dt>发送成功</dt><dd>{{number(life.canTx)}} 帧</dd>
          <dt>发送失败</dt><dd>{{number(life.canFailed)}} 帧</dd>
          <dt>接收丢弃</dt><dd>{{number(life.canRxLost)}} 帧</dd>
          <dt>发送丢弃</dt><dd>{{number(life.canTxLost)}} 帧</dd>
          <dt>Bus-Off</dt><dd>{{number(life.busOff)}}</dd>
        </dl>
      </div>
      <div v-if="life" class="row wrap">
        <b>无线在线率 {{ratio}}</b>
        <small>在线 {{number(life.onlineSeconds)}} s / 应在线 {{number(life.expectedSeconds)}} s</small>
      </div>
      <template v-if="trends.length">
        <div class="row wrap">
          <small>本页统计</small>
          <span v-for="[name,value] in summary" :key="name" class="badge">{{name}} <b class="mono">{{value}}</b></span>
        </div>
        <div class="plots">
          <HistoryChart :rows="trends" metric="temp"/>
          <HistoryChart :rows="trends" metric="rssi"/>
        </div>
        <small>按采样窗口从旧至新排列。# 为启动编号，时间为启动后时长。重启、缺失和无效采样处断开。</small>
        <div class="history-table">
          <table>
            <thead><tr><th>启动 · 窗口结束</th><th>时长</th><th>平均温度</th><th>最低 / 最高 °C</th><th>平均信号</th><th>最弱 / 最强 dBm</th><th>在线率</th><th>重传</th><th>断线</th></tr></thead>
            <tbody class="mono"><tr v-for="r in trends" :key="r.seq">
              <td>#{{r.boot}} +{{duration(r.seconds)}}</td><td>{{r.span}} s</td><td>{{temperature(r.temp)}}</td>
              <td>{{r.low??'—'}} / {{r.high??'—'}}</td><td>{{signal(r.rssi)}}</td><td>{{r.weakest??'—'}} / {{r.strongest??'—'}}</td>
              <td>{{r.online===null?'—':r.online+'%'}}</td><td>{{r.retries}}</td><td>{{r.disconnects}}</td>
            </tr></tbody>
          </table>
        </div>
      </template>
      <div v-if="events.length" class="history-table">
        <table>
          <thead><tr><th>启动 · 运行时长</th><th>{{kind===3?'总线事件':'事件'}}</th><th>次数</th><th>路径</th><th v-if="kind===3">CAN 速率</th><th>温度</th><th>信号</th><th>无线档位</th><th>状态</th></tr></thead>
          <tbody><tr v-for="r in events" :key="r.seq">
            <td class="mono">#{{r.boot}} +{{duration(r.seconds)}}</td><td>{{r.label}}</td><td>{{r.count}}</td>
            <td>M{{pad(r.mode)}}</td><td v-if="kind===3">{{r.can/1000}} kbps</td>
            <td>{{temperature(r.temp)}}</td><td>{{signal(r.rssi)}}</td>
            <td>{{['—','高速','均衡','远距离'][r.rate]??'—'}}</td><td>{{context(r)}}</td>
          </tr></tbody>
        </table>
      </div>
      <p v-if="!rows.length">{{kind===2?'暂无历史趋势，每 5 分钟汇总一次，进入配置时可提前汇总。':'暂无记录'}}</p>
      <div class="row wrap">
        <small>读取于 {{stamp(updated)}} <template v-if="!life"> · 已读 {{rows.length}} 条 · 第 {{page+1}} 页</template></small>
        <div class="spacer"/>
        <button v-if="page" :disabled="busy" @click="page--">较新一页</button>
        <button v-if="(page+1)*pageSize<rows.length" :disabled="busy" @click="page++">较早一页</button>
        <button v-else-if="next" :disabled="!!blocked || busy" @click="load(true)">加载更早记录</button>
      </div>
    </template>
    <small v-else-if="busy">正在读取设备记录…</small>
  </section>
</template>
<style scoped>
.life,.plots { display:grid;grid-template-columns:repeat(auto-fit,minmax(min(240px,100%),1fr));gap:12px }
.life dl { background:var(--muted);padding:14px;border-radius:7px }
.life dd { overflow-wrap:anywhere;min-width:0 }
.plots { grid-template-columns:repeat(auto-fit,minmax(min(360px,100%),1fr)) }
.history-table { overflow:auto;max-height:265px;border:1px solid var(--line);border-radius:7px }
</style>
