<script setup lang="ts">
import { computed, ref } from 'vue'
import { duration } from './work'
import type { Trend } from './engine/history'

const props = defineProps<{ rows: Trend[], metric: 'temp' | 'rssi' }>()
const temperature = computed(() => props.metric === 'temp')
const unit = computed(() => temperature.value ? '°C' : 'dBm')
const points = computed(() => props.rows.slice().reverse().map((row, i, rows) => {
  const prev = rows[i - 1]
  const gap = prev && (prev.boot !== row.boot || row.seconds < prev.seconds ||
    row.seconds - prev.seconds > row.span + 1 || (prev.seq === 0xffffffff ? 1 : prev.seq + 1) !== row.seq)
  const [low, high] = temperature.value ? [row.low, row.high] : [row.weakest, row.strongest]
  return { row, low, high, mid: row[props.metric], gap }
}))
const domain = computed(() => {
  const values = points.value.flatMap(p => [p.mid, p.low, p.high]).filter(v => v !== null)
  if (!values.length) return null
  const low = Math.floor(Math.min(...values) - 1)
  const step = Math.ceil((Math.max(...values) + 1 - low) / 4)
  return { low, step }
})
const x = (i: number) => points.value.length === 1 ? 244 : 42 + 404 * i / (points.value.length - 1)
const y = (v: number) => 138 - 30 * (v - domain.value!.low) / domain.value!.step
const line = computed(() => {
  let path = '', pen = false
  points.value.forEach(({ mid, gap }, i) => {
    if (mid !== null) path += (pen && !gap ? 'L' : 'M') + x(i) + ' ' + y(mid)
    pen = mid !== null
  })
  return path
})
const hover = ref(-1)
const selected = computed(() => points.value[hover.value])
function move(e: MouseEvent) {
  const box = (e.currentTarget as SVGElement).getBoundingClientRect()
  hover.value = Math.round(((e.clientX - box.x) / box.width * 460 - 42) / 404 * (points.value.length - 1))
}
const stamp = (row: Trend) => '#' + row.boot + ' +' + duration(row.seconds)
</script>
<template>
  <div class="chart" :class="temperature ? 'rx' : 'tx'">
    <h3><i/>{{ temperature ? '温度' : '无线信号' }} · {{ unit }} <small>均值连线，竖线为最小至最大值</small></h3>
    <svg v-if="domain" viewBox="0 0 460 168" width="100%" role="img" :aria-label="temperature?'温度历史曲线':'无线信号历史曲线'"
      @mousemove="move" @mouseleave="hover=-1">
      <g v-for="n in 5" :key="n">
        <path class="gridline" :d="'M42 '+(168-n*30)+'H446'"/>
        <text x="36" text-anchor="end" :y="172-n*30">{{ domain.low + (n-1)*domain.step }}</text>
      </g>
      <path :class="temperature?'rx':'tx'" :d="line"/>
      <g v-for="(p,i) in points" :key="p.row.seq">
        <line v-if="p.low!==null && p.high!==null" :x1="x(i)" :x2="x(i)" :y1="y(p.low)" :y2="y(p.high)"
          stroke="currentColor" stroke-width="3" opacity=".4"/>
        <circle v-if="p.mid!==null" :cx="x(i)" :cy="y(p.mid)" r="2.6" fill="currentColor"/>
        <path v-if="p.gap" :d="'M'+(x(i-1)+x(i))/2+' 15v126'" stroke="var(--sub)" stroke-dasharray="4 4"/>
      </g>
      <text :x="x(0)" y="161" :text-anchor="points.length===1?'middle':'start'">{{ stamp(points[0].row) }}</text>
      <text v-if="points.length>1" x="446" y="161" text-anchor="end">{{ stamp(points.at(-1)!.row) }}</text>
      <path v-if="selected" stroke="currentColor" stroke-dasharray="4 4" :d="'M'+x(hover)+' 14v126'"/>
    </svg>
    <div v-else class="empty">{{ temperature ? '此页没有有效温度' : '此页没有有效无线信号' }}</div>
    <div v-if="selected" class="tip mono" :style="hover<points.length/2?{right:'5%'}:{left:'12%'}">
      {{ stamp(selected.row) }}<br>
      {{ selected.mid===null?'无有效采样':selected.mid+' '+unit }}
      <div v-if="!temperature">在线率 {{ selected.row.online===null?'—':selected.row.online+'%' }}</div>
    </div>
  </div>
</template>
