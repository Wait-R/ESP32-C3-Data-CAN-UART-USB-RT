<script setup lang="ts">
import { computed, ref } from 'vue'
const p=defineProps<{data:number[],other?:number[],width?:number,n?:number,label?:string,unit?:string}>()
const width=computed(()=>p.width||680)
const size=computed(()=>p.n||60)
const all=computed(()=>[...p.data,...p.other||[]].filter(Number.isFinite))
const low=computed(()=>Math.min(...all.value,0))
const high=computed(()=>Math.max(...all.value,low.value+1))
const x=(i:number)=>66+(width.value-80)*i/(size.value-1)
const y=(v:number)=>14+120*(high.value-v)/(high.value-low.value)
function line(series:number[]){
  let result='',pen=false
  series.forEach((value,i)=>{
    if(!Number.isFinite(value)){pen=false; return}
    result+=(pen?'L':'M')+x(i+size.value-series.length)+' '+y(value)
    pen=true
  })
  return result
}
const hover=ref(-1)
function move(e:MouseEvent){
  const b=(e.currentTarget as SVGElement).getBoundingClientRect()
  hover.value=Math.round(((e.clientX-b.x)/b.width*width.value-66)/(width.value-80)*(size.value-1))
}
function fmt(v:number){
  if(!Number.isFinite(v))return '—'
  return Math.abs(v)>99999 || (Math.abs(v)<0.001 && v!==0) ? v.toExponential(1) : Number(v.toFixed(3)).toString()
}
</script>
<template>
  <div class="chart">
    <svg :viewBox="'0 0 '+width+' 160'" width="100%" @mousemove="move" @mouseleave="hover=-1">
      <g v-for="n in 5" :key="n">
        <path class="gridline" :d="'M66 '+(14+(n-1)*30)+'H'+(width-14)"/>
        <text x="56" text-anchor="end" :y="18+(n-1)*30">{{fmt(high-(high-low)*(n-1)/4)}}</text>
      </g>
      <g v-for="n in 7" :key="n">
        <path class="gridline" :d="'M'+x((size-1)*(n-1)/6)+' 14v120'"/>
        <text :x="x((size-1)*(n-1)/6)" y="154" text-anchor="middle">{{ n===7 ? '当前' : '−'+Math.round(size*(7-n)/6)+(unit||'s') }}</text>
      </g>
      <path v-if="other" class="tx" :d="line(other)"/>
      <path class="rx" :d="line(data)"/>
      <path v-if="hover>=0 && hover<size" stroke="currentColor" stroke-dasharray="4 4" :d="'M'+x(hover)+' 14v120'"/>
    </svg>
    <div v-if="hover>=size-data.length && hover<size" class="tip" :style="hover<size/2?{right:'10%'}:{left:'14%'}">
      <span class="rx">{{label||'RX'}} {{fmt(data[hover-size+data.length])}}</span>
      <span v-if="other" class="tx"> TX {{fmt(other[hover-size+other.length])}}</span>
    </div>
  </div>
</template>
