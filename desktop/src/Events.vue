<script setup lang="ts">
import {ref, computed} from 'vue'
import { Trash2, Download, History, Cpu } from 'lucide-vue-next'
import HistoryPanel from './HistoryPanel.vue'
import {clearStats} from './engine'
import {run, save, stamp, type Workspace} from './work'
const p=defineProps<{w:Workspace}>()
const s=p.w.s
const confirm=ref(false)
const sides=computed(()=>[{name:'本端',d:s.status},{name:'对端',d:s.remote}])
function download(){
  void run(()=>save(s.path+'-events.json',JSON.stringify({host:s.events,local:s.status,peer:s.remote,updated:p.w.updated},null,2)))
}
function clear(){
  if(!confirm.value){confirm.value=true;return}
  confirm.value=false
  void run(()=>clearStats(s),'本端统计已清除')
}
</script>
<template>
  <div class="stack">
    <HistoryPanel :s="s"/>
    <div class="row wrap">
      <small>清除普通统计和近期事件会保留历史诊断</small>
      <small>{{w.updated?'快照时间 '+stamp(w.updated):'进入配置后可读取设备统计'}}</small>
      <div class="spacer"></div>
      <button @click="download"><Download/>导出记录</button>
      <button class="danger" :disabled="s.mode!=='config'" @click="clear"><Trash2/>{{confirm?'确认清除普通统计与近期事件':'清除本端统计'}}</button>
    </div>
    <div class="grid">
      <section class="panel" v-for="side in sides" :key="side.name">
        <h2><Cpu/>{{side.name}} <small class="mono">{{side.d?.mac}}</small></h2>
        <template v-if="side.d">
          <dl>
            <dt>接收 / 发送</dt><dd>{{side.d.rx}} / {{side.d.tx}} B</dd>
            <dt>断线 / 重传</dt><dd>{{side.d.disconnects}} / {{side.d.retries}}</dd>
            <dt>丢弃 / 错误</dt><dd>{{side.d.drops}} / {{side.d.errors}}</dd>
          </dl>
          <small>设备事件 · 发生时的运行时长</small>
          <div v-for="(item,i) in side.d.history" :key="i" class="mono">{{item}}</div>
          <p v-if="!side.d.history.length">暂无记录</p>
        </template>
        <div v-else class="empty">尚无设备快照</div>
      </section>
    </div>
    <section class="panel">
      <h2><History/>本机事件 <small>{{s.path}}</small></h2>
      <div v-for="(e,i) in s.events" :key="i" class="row">
        <small class="mono">{{stamp(e.time)}}</small>{{e.text}}
      </div>
      <p v-if="!s.events.length">暂无本机事件</p>
    </section>
  </div>
</template>
