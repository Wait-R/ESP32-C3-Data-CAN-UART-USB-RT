<script setup lang="ts">
import type { Session } from './engine'
import { modes, pad } from './work'
import { computed } from 'vue'
import { ArrowLeftRight, Radio, ShieldCheck } from 'lucide-vue-next'
const p=defineProps<{s?:Session}>()
const local=computed(()=>p.s?.config)
const single=computed(()=>(local.value?.mode||0)>4)
const labels=computed(()=>{
  const c=local.value
  if(!c)return p.s?[p.s.path,'收发器']:['本端收发器','对端收发器']
  const bus=c.mode%2?'UART':'CAN'
  if(c.mode<3)return [bus,bus]
  if(c.mode===7)return ['输入','原路返回']
  return c.usbEnd||single.value?['USB',bus]:[bus,'USB']
})
</script>
<template>
  <div class="topology">
    <div class="row between"><b>{{local?'M'+pad(local.mode)+' · '+modes[local.mode]:s?'业务路径未读取':'双向无线链路'}}</b>
      <span class="row mono small"><ShieldCheck v-if="local?.enc&&s?.status?.radioRunning!==false"/>{{single?'LOCAL':s&&!local?'—':'ESP-NOW'}}</span>
    </div>
    <svg viewBox="0 0 500 146" width="100%" aria-hidden="true">
      <defs>
        <linearGradient id="board" x2="0.4" y2="1"><stop stop-color="#2a6980"/><stop offset="1" stop-color="#104056"/></linearGradient>
        <linearGradient id="alloy" x2=".8" y2="1"><stop stop-color="#d0eceb"/><stop offset="1" stop-color="#7190a1"/></linearGradient>
        <g id="chip">
          <path d="M2 45L78 7 157 46v8L78 94 2 54Z" fill="#09202d" stroke="#4685a0" stroke-width="1.5"/>
          <path d="M2 45L78 7 157 46 78 86Z" fill="url(#board)" stroke="#74c8cd" stroke-width="1.5"/>
          <path d="M18 44l16 8 11-6 24 12 18-9 19 10m-77-21 15 7 14-7 28 14 31-15m-66 25 27 14 25-13 11 5" fill="none" stroke="#55bfb9" opacity=".85"/>
          <path d="M83 60l35-18 8 4-35 18zM47 40l30-16 6 3-30 16z" fill="none" stroke="#d3b77c" stroke-width="5" stroke-dasharray="2 3"/>
          <path d="M48 34l38-19 38 19v10L86 63 48 44Z" fill="#4e7489" stroke="#aec8d0"/>
          <path d="M48 34l38-19 38 19-38 19Z" fill="url(#alloy)" stroke="#d3ebec"/>
          <path d="M20 61l16-8 26 13v9l-16 8-26-13Z" fill="#91a9bc"/>
          <path d="M20 61l16-8 26 13-16 8Z" fill="url(#alloy)"/>
          <path d="M24 66l18 9v4l-18-9Z" fill="#092239"/>
          <path d="M116 30q-5-10 5-15l11-5" fill="none" stroke="#021829" stroke-width="3"/>
          <path d="M133 12v-14" stroke="#ccab70" stroke-width="8"/>
          <path d="M133 3v-43" stroke="#739bad" stroke-width="12" stroke-linecap="round"/>
          <path d="M134 3v-44" stroke="#0d293b" stroke-width="10" stroke-linecap="round"/>
          <ellipse cx="132" cy="49" rx="6" ry="3.5" fill="#5dffcf"/>
          <ellipse cx="132" cy="49" rx="11" ry="7" fill="#5dffcf" opacity=".25"/>
        </g>
      </defs>
      <g :transform="single?'translate(171 47)':'translate(10 47)'">
        <use href="#chip"/>
        <text transform="matrix(1 .5 -1 .5 68 31)" fill="#26516b" font-size="18" font-weight="900">C3</text>
      </g>
      <g v-if="!single">
        <use href="#chip" transform="translate(490 47) scale(-1 1)"/>
        <text transform="matrix(1 -.5 1 .5 407 88)" fill="#26516b" font-size="18" font-weight="900">C3</text>
      </g>
      <g fill="none" stroke="#45d8ca" stroke-width="2" stroke-linecap="round">
        <path v-if="!single" d="M163 16q12 10 0 20M170 10q19 16 0 32M177 4q26 22 0 44M337 16q-12 10 0 20M330 10q-19 16 0 32M323 4q-26 22 0 44"/>
        <path :d="single?'M75 88H158M75 100H158 M342 88H425M342 100H425':'M174 88H326M174 100H326'" stroke-dasharray="3 6"/>
        <path :d="single?'M150 82l10 6-10 6M83 94l-10 6 10 6M417 82l10 6-10 6M350 94l-10 6 10 6':'M318 82l10 6-10 6M182 94l-10 6 10 6'"/>
      </g>
    </svg>
    <div class="ends"><span>{{labels[0]}}</span><ArrowLeftRight v-if="single"/><Radio v-else/><span>{{labels[1]}}</span></div>
  </div>
</template>
