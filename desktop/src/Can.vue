<script setup lang="ts">
import { computed } from 'vue'
import { Send, Plus, Play, X, Square } from 'lucide-vue-next'
import { sendCan } from './engine'
import { parseFrame } from './data'
import { run, repeat, halt, ensure, canBlock, newFrame, type Workspace } from './work'
import CaptureView from './CaptureView.vue'
import CanResults from './CanResults.vue'
const p=defineProps<{w:Workspace}>()
const w=p.w
const s=w.s
const blocked=computed(()=>canBlock(s))
type Frame=ReturnType<typeof newFrame>
function stopAll(){
  for(const frame of w.frames)halt(w,frame.key)
}
function start(frame:Frame){
  void run(()=>{
    const packet=parseFrame(frame)
    ensure(frame.period,1,3600000,'周期')
    ensure(frame.count,0,100000000,'次数')
    const {period,count}=frame
    frame.sent=0
    repeat(w,frame.key,async()=>{
      await sendCan(s,packet)
      frame.sent++
      return count&&frame.sent>=count?null:period
    })
  })
}
async function once(f:Frame){
  await run(async()=>{
    await sendCan(s,parseFrame(f)); f.sent++
  },'报文已写入端口')
}
</script>
<template>
  <div class="stack">
    <div v-if="!s.config&&!s.sim&&s.state==='open'&&s.mode==='data'" class="notice wrap">
      <label><input type="checkbox" v-model="w.passiveCan" @change="w.passiveDecoder.reset()">被动接收 C3Link CAN 报文</label>
      未读取本端配置。{{w.passiveCan?'仅显示校验通过的 CAN 报文，串口助手保留原始数据。':'当前仅记录原始串口数据。'}}
      发送前请进入配置，确认本端 USB 转 CAN 路径后退出。
    </div>
    <div v-else-if="blocked" class="notice">{{blocked}}</div>
    <CanResults :s="s"/>
    <CaptureView :w="w" can/>
    <section class="panel">
      <div class="row between">
        <h2>快捷报文 <small>经典 CAN · 次数 0 为持续发送</small></h2>
        <div class="row">
          <button @click="w.frames.push(newFrame())"><Plus/>添加报文</button>
          <button class="danger" @click="stopAll"><Square/>停止全部</button>
        </div>
      </div>
      <div class="can-row" v-for="(f,i) in w.frames" :key="f.key">
        <fieldset :disabled="w.jobs.has(f.key)">
          <label>ID · HEX<input v-model.trim="f.id" class="mono"></label>
          <label>格式<select v-model="f.ext"><option :value="false">标准帧</option><option :value="true">扩展帧</option></select></label>
          <label>类型<select v-model="f.rtr"><option :value="false">数据帧</option><option :value="true">远程帧</option></select></label>
          <label>DLC<input type="number" min="0" max="8" v-model.number="f.dlc"></label>
          <label>数据 · HEX<input class="mono" v-model="f.value" :disabled="f.rtr"></label>
        </fieldset>
        <div class="toolbar filters">
          <label>周期 <input type="number" v-model.number="f.period" min="1" :disabled="w.jobs.has(f.key)"> ms</label>
          <label>次数 <input type="number" v-model.number="f.count" min="0" :disabled="w.jobs.has(f.key)"></label>
          <small>已写入 {{f.sent}} 帧</small><div class="spacer"></div>
          <button v-if="w.jobs.has(f.key)" @click="halt(w,f.key)" class="danger"><Square/>停止</button>
          <button v-else @click="start(f)" :disabled="!!blocked"><Play/>定时</button>
          <button class="primary" @click="once(f)" :disabled="!!blocked||w.jobs.has(f.key)"><Send/>发送</button>
          <button @click="w.frames.splice(i,1)" title="移除" :disabled="w.frames.length<2||w.jobs.has(f.key)"><X/></button>
        </div>
      </div>
      <small>快捷报文按端口写入计数。指定设备是否收到，请核对对端接收记录。</small>
    </section>
  </div>
</template>
