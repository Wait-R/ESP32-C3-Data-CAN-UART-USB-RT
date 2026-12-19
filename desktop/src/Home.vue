<script setup lang="ts">
import type {Workspace} from './work'
import {stamp,rate,duration,canWrite} from './work'
import {computed} from 'vue'
import {Activity,ArrowDownLeft,ArrowUpRight,RadioTower,History,SlidersHorizontal,Cable,Network,FlaskConical} from 'lucide-vue-next'
import Topology from './Topology.vue'
import Chart from './Chart.vue'
import RadioState from './RadioState.vue'
const p=defineProps<{w:Workspace}>()
const s=computed(()=>p.w.s)
const emit=defineEmits<{go:[string]}>()
const sides=computed(()=>[{name:'本端',status:s.value.status,config:s.value.config},{name:'对端',status:s.value.remote,config:s.value.peer}])
</script>
<template>
  <section class="overview">
    <div class="stack">
      <Topology :s="s"/>
      <section class="panel">
        <div class="row between"><h2><Activity/>端口流量</h2><small>最近 60 秒 · B/s</small></div>
        <div class="metrics">
          <div v-for="key in (['rx','tx'] as const)" :key="key">
            <small :class="key"><component :is="key==='rx'?ArrowDownLeft:ArrowUpRight"/>{{key==='rx'?'接收 RX':'发送 TX'}}</small>
            <strong class="mono">{{rate(w[key].at(-1)||0)}}</strong>
            <span class="mono small">{{s[key].toLocaleString()}} B</span>
          </div>
        </div>
        <Chart :data="w.rx" :other="w.tx"/>
      </section>
    </div>
    <div class="stack">
      <section class="panel">
        <div class="row between"><h2><RadioTower/>设备快照</h2><small v-if="w.updated">{{stamp(w.updated)}}</small></div>
        <div v-if="!s.status" class="empty">
          <RadioTower/>
          <b>尚未读取设备信息</b>
          <p>业务期间仅统计端口流量。请在配置模式下查看设备温度、无线信号和异常记录。</p>
        </div>
        <template v-else>
          <div class="snapshot" v-for="side in sides" :key="side.name">
            <span class="row between"><b>{{side.name}}</b><span class="mono small">{{side.status?.mac||'未读取'}}</span></span>
            <dl v-if="side.status">
              <dt>无线状态</dt><dd>{{side.status.radioRunning===false?'无线已关闭':side.status.pairing?'配对中':side.status.linked?side.status.rssi+' dBm':side.status.peer?'离线':'未配对'}}</dd>
              <template v-if="side.status.radioRunning===false && side.status.peer">
                <dt>已绑定对端</dt><dd class="mono">{{side.status.peer}}</dd>
              </template>
              <dt>温度 / 最高</dt><dd :class="{warn:side.status.alarm||side.status.hot}">{{side.status.temp??'—'}} / {{side.status.peak??'—'}} °C {{side.status.hot?'过温停机':side.status.alarm?'告警':''}}</dd>
              <dt>固件 / 运行时长</dt><dd>v{{side.status.fw}} · {{duration(side.status.uptime)}}</dd>
              <dt>断线 / 重传 / 丢弃</dt><dd>{{side.status.disconnects}} / {{side.status.retries}} / {{side.status.drops}}</dd>
            </dl>
            <RadioState :config="side.config" :status="side.status"/>
          </div>
          <p class="note" v-if="s.mode==='data'"><History/>快照已停止刷新，当前设备状态可能已变化。</p>
        </template>
        <button class="wide" @click="emit('go','config')"><SlidersHorizontal/>设备配置</button>
      </section>
      <section class="panel">
        <h2>调试工具</h2>
        <div class="grid tools">
          <button @click="emit('go','serial')"><Cable/>串口助手</button>
          <button @click="emit('go','can')"><Network/>CAN 助手</button>
          <button @click="emit('go','test')"><FlaskConical/>性能测试</button>
          <button @click="emit('go','log')"><History/>事件记录</button>
        </div>
        <small v-if="!canWrite(s)">业务工具需在串口打开且退出配置后使用。</small>
      </section>
    </div>
  </section>
</template>
