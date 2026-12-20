<script setup lang="ts">
import { invoke, isTauri } from '@tauri-apps/api/core'
import { ref, onMounted, onBeforeUnmount } from 'vue'
import { listen } from '@tauri-apps/api/event'
import { TerminalSquare, Power, Code2 } from 'lucide-vue-next'
import { run } from './work'
const active=ref('')
const pending=ref(false)
const native=isTauri()
let off:(()=>void)|undefined
onMounted(()=>{
  if(!native)return
  void run(async()=>{
    off=await listen<string>('bridge-state',e=>active.value=e.payload)
    active.value=await invoke<string>('bridge_status')
  })
})
onBeforeUnmount(()=>off?.())
async function toggle(){
  pending.value=true
  await run(async()=>{
    if(!active.value)active.value=await invoke<string>('bridge_start')
    else{await invoke('bridge_stop');active.value=''}
  })
  pending.value=false
}
</script>
<template>
  <div class="stack">
    <section class="panel">
      <div class="row between">
        <h2><TerminalSquare/>本地 HTTP 桥 <span class="badge" :class="{good:active}"><i/>{{active?'运行中':'已关闭'}}</span></h2>
        <button class="primary" :disabled="!native||pending" @click="toggle"><Power/>{{active?'关闭服务':'启动服务'}}</button>
      </div>
      <p v-if="!native">本地 HTTP 桥仅在桌面应用中提供。</p>
      <div class="notice">仅在需要时启用。运行期间，本机脚本可访问串口数据、控制设备和修改参数。</div>
      <p>示例使用已打开的模拟器 SIM-A。多设备操作请指定目标端口。查询设备内部信息前，请先进入配置。</p>
      <pre>GET  {{active||'http://127.0.0.1:8787'}}/api/methods
POST {{active||'http://127.0.0.1:8787'}}/api/call
Content-Type: application/json

{ "method": "state", "target": "SIM-A", "args": [] }</pre>
    </section>
    <section class="panel">
      <h2><Code2/>JavaScript 接口</h2>
      <pre>window.C3.methods()
window.C3.devices()
window.C3.cmd("state", [], "SIM-A")
window.C3.cmd("log", [], "SIM-A")
await window.C3.cmd("history", [4, 0, 0], "SIM-A")</pre>
      <small>state 返回当前工作台缓存。query 和 history 仅配置期间可用。</small>
      <small>history 参数依次为类型（1 事件、2 趋势、3 CAN、4 生命周期）、设备（0 本端、1 对端）、游标（首次传 0，返回的 next 非零时可继续）。</small>
    </section>
  </div>
</template>
