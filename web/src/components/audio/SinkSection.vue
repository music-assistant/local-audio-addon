<script setup lang="ts">
import type { Device, SinkList } from '@/lib/api'
import { request } from '@/lib/api'
import { useAudioAction } from '@/composables/useAudio'
import { useManager } from '@/composables/useManagerStream'
import Button from '../ui/Button.vue'
import CreateSink from './CreateSink.vue'
import ImportSinks from './ImportSinks.vue'
import SinkCard from './SinkCard.vue'

defineProps<{ data: SinkList, devices: Device[], guided?: boolean }>()
const emit = defineEmits<{ promote: [] }>()
const { status, wizardOpen } = useManager()
const { locked, busy, error, run } = useAudioAction(true)
function split(master_sink: string, pairs: string[]) {
  return run(() => request('sinks/remap-batch', { master_sink, pairs }))
}
</script>

<template>
  <div v-if="status?.mode === 'basic'" class="notice">
    Custom sinks require Advanced Mode.
    <Button variant="outline" :disabled="status.read_only" @click="guided ? emit('promote') : wizardOpen = true">
      Promote to Advanced Mode
    </Button>
  </div>
  <div v-for="(pairs, master) in data.available_pairs" :key="master" class="row flex-wrap">
    <code>{{ master }}</code>
    <Button :disabled="locked || busy || !pairs.length" @click="split(master, pairs)">Quick stereo split</Button>
    <span>{{ pairs.join(', ') || 'No unused pairs' }}</span>
  </div>
  <p v-if="error" role="alert" class="notice">{{ error }}</p>
  <div class="row flex-wrap">
    <CreateSink :devices="devices" :existing="data.sinks.map(s => s.name)" />
    <ImportSinks v-if="!guided" />
  </div>
  <p v-if="!data.sinks.length" class="empty">No custom sinks configured.</p>
  <div :class="guided ? 'space-y-4' : 'grid-cards'">
    <SinkCard v-for="sink in data.sinks" :key="sink.name" :sink="sink" />
  </div>
</template>
