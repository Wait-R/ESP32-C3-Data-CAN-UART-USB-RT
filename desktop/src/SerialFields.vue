<script setup lang="ts">
import type { SerialOptions } from './engine'
import { baudRates } from './work'
defineProps<{ value:SerialOptions }>()
</script>
<template>
  <div class="serial-fields">
    <label>波特率 <small>bit/s</small><input v-model.number="value.baud" type="number" list="baud" min="1"></label>
    <label>数据位<select v-model="value.bits"><option :value="7">7</option><option :value="8">8</option></select></label>
    <label>校验位<select v-model="value.parity"><option value="none">无 N</option><option value="even">偶 E</option><option value="odd">奇 O</option></select></label>
    <label>停止位<select v-model="value.stop"><option :value="1">1</option><option :value="2">2</option></select></label>
    <datalist id="baud"><option v-for="baud in baudRates" :key="baud" :value="baud"/></datalist>
  </div>
</template>
