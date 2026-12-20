<script setup lang="ts">
import { computed, onMounted, onUnmounted } from 'vue'
import { Activity } from 'lucide-vue-next'
import { queryCan, type Session } from './engine'
import { canMetrics, hasReceipts } from './engine/can'

const { s } = defineProps<{ s: Session }>()
const view = computed(() => s.can)
const latest = computed(() => view.value.recent[0])
const endpoint = computed(() => s.config?.mode === 4 ? '远端' : '本机')
const number = (id: number) => '0x' + id.toString(16).toUpperCase()
const time = (at: number) => new Date(at).toLocaleTimeString('zh-CN', { hour12: false })
let timer: number
function refresh() {
  if (s.can.ready && !s.sim && !s.pausedBy && !s.requiresConfig && s.mode === 'data' && s.state === 'open')
    void queryCan(s).catch(() => { s.can.stale = true })
}
onMounted(() => {
  refresh()
  timer = window.setInterval(refresh, 1000)
})
onUnmounted(() => window.clearInterval(timer))
</script>

<template>
  <section v-if="s.config?.mode===6 || (s.config?.mode===4 && s.config.usbEnd)" class="panel results">
    <div class="row between wrap">
      <h2><Activity/>{{ s.sim ? '模拟回执' : endpoint + ' CAN 发送结果' }}</h2>
      <small v-if="latest" :class="latest.state" class="mono">
        #{{latest.seq}} · {{number(latest.id)}} · {{latest.text}}
      </small>
      <small v-else>{{s.sim ? '模拟数据' : view.ready ? '等待发送' : '无控制器回执'}}</small>
    </div>
    <div v-if="!view.ready && !s.sim" class="notice">
      {{hasReceipts(s) ? '请重新进入并退出配置以启用回执。' : '仅能确认端口写入。回执与统计需要固件 2.0.5 或更高版本，M04 需两端升级。'}}
    </div>
    <div v-if="view.counters[9] && !view.stale" class="row wrap small">
      <span>总线关闭 {{view.counters[9]}} 次 · 恢复 {{view.counters[13]}} 次</span>
      <span v-if="view.counters[9]>view.counters[13]" class="warn">有未确认恢复的记录</span>
    </div>
    <div class="totals" v-if="view.ready || view.written">
      <div>端口写入<b>{{view.written}}</b></div>
      <template v-if="view.ready || view.recent.length">
        <div>待回执<b>{{view.pending}}</b></div>
        <div>{{s.sim ? '模拟成功' : '发送成功'}}<b class="ok">{{view.ok}}</b></div>
        <div>失败或拒绝<b :class="{failed:view.failed}">{{view.failed}}</b></div>
        <div>未确认<b :class="{unknown:view.unknown}">{{view.unknown}}</b></div>
      </template>
    </div>
    <details v-if="view.recent.length">
      <summary>本次业务会话 · 最近 {{view.recent.length}} 条发送记录</summary>
      <div class="receipts mono">
        <div v-for="r in view.recent" :key="r.seq">
          <span>{{time(r.at)}}</span><span>#{{r.seq}}</span>
          <span>{{number(r.id)}} · {{r.ext?'扩展':'标准'}}{{r.rtr?'远程':'数据'}}</span>
          <strong :class="r.state">{{r.text}}</strong>
        </div>
      </div>
    </details>
    <details v-if="!s.sim && (view.ready || view.updated)" class="device">
      <summary>{{endpoint}}控制器统计 · {{view.stale ? '更新超时或已暂停' : view.updated ? time(view.updated) : '正在读取'}}
        <span v-if="view.updated">　接收 {{view.counters[3]}} 帧 · ACK 错误 {{view.counters[6]}} 次</span>
      </summary>
      <template v-if="view.updated">
        <div class="metrics">
          <div v-for="(label,i) in canMetrics" :key="label">
            {{label}}<b>{{view.counters[i]}} {{i<6||i===15?'帧':'次'}}</b>
          </div>
        </div>
        <small>统计自 CAN 所在端上电或清零起累计。重启后归零。</small>
      </template>
    </details>
    <small v-if="view.ready && !s.sim">成功表示控制器已完成发送。3 秒未收到回执会标为未确认，不自动补发。</small>
  </section>
</template>

<style scoped>
.results{gap:10px;padding:14px 18px;container-type:inline-size}
.totals,.metrics{display:grid;grid-template-columns:repeat(auto-fit,minmax(92px,1fr));gap:8px}
.totals>div,.metrics>div{background:var(--muted);border-radius:5px;padding:7px 11px;color:var(--sub);font-size:12px;overflow-wrap:anywhere}
b{display:block;font:600 18px var(--mono);color:var(--ink);margin-top:2px}
.metrics{grid-template-columns:repeat(8,minmax(0,1fr));margin:10px 0}
.metrics b{font-size:14px}
summary{cursor:pointer;color:var(--sub);font-size:13px}
summary:hover,.ok{color:var(--accent)}
.failed{color:var(--danger)}
.pending,.unknown{color:var(--warn)}
.receipts{max-height:180px;overflow:auto;margin-top:8px;font-size:12px}
.receipts>div{display:grid;grid-template-columns:76px 62px 1fr minmax(90px,auto);gap:6px;padding:6px;border-top:1px solid var(--line);overflow-wrap:anywhere}
@container(max-width:960px){.metrics{grid-template-columns:repeat(4,minmax(0,1fr))}}
@container(max-width:530px){.metrics,.receipts>div{grid-template-columns:repeat(2,minmax(0,1fr))}}
</style>
