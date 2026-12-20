<script setup lang="ts">
import { computed } from 'vue'
import type { Config, Status } from './engine'
import { radios } from './work'
const props = defineProps<{ config?: Config | null; status?: Status | null }>()
const radio = computed(() => props.status?.radio)
const saved = computed(() => radio.value?.saved ?? props.config?.radio)
</script>

<template>
  <div class="row wrap small" v-if="saved">
    <span>预设 {{radios[saved]}}</span>
    <template v-if="radio">
      <span>目标 {{radio.target ? radios[radio.target] : '—'}}</span>
      <b>实际 {{!radio.powered ? '关闭' : radio.active ? radios[radio.active] : '未知'}}</b>
      <span v-if="radio.retrying" class="warn">无线重试中</span>
      <span v-if="radio.wiredFault" class="warn">有线故障</span>
      <span v-if="radio.fallback" class="warn">已回退均衡</span>
      <span v-if="radio.mismatch" class="warn">两端路径不匹配，请核对模式和 USB 方向</span>
      <span v-if="radio.pending" class="warn">变更待确认</span>
      <span v-if="radio.retained" class="warn">保留记录，等待对端补确认</span>
    </template>
    <span v-else>实际档位未上报</span>
  </div>
</template>
