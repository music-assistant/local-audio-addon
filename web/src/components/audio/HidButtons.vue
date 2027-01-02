<script setup lang="ts">
import { ref, watch } from 'vue'
import { request } from '@/lib/api'
import { useAudioAction } from '@/composables/useAudio'
import { useManager } from '@/composables/useManagerStream'
import Badge from '../ui/Badge.vue'
import Switch from '../ui/Switch.vue'

interface HidStatus {
  enabled: boolean
  connected: boolean
  error: string
  last_input_path: string
}

const props = defineProps<{ path: string }>()
const { hardwareRevision } = useManager()
const { locked, busy, error, run } = useAudioAction()
const hid = ref<HidStatus>()
let revision = 0

watch(hardwareRevision, async () => {
  const attempt = ++revision
  try {
    const result = await request<HidStatus>(`${props.path}/hid-status`)
    if (attempt !== revision) return
    hid.value = result
    error.value = ''
  } catch (e) {
    if (attempt === revision) error.value = String(e)
  }
}, { immediate: true })

function toggle(enabled?: boolean) {
  if (!hid.value || enabled === undefined) return
  run(async () => {
    ++revision
    hid.value = await request<HidStatus>(`${props.path}/hid-buttons`, { enabled }, 'PUT')
    ++revision
  }, false)
}
</script>

<template>
  <div class="row flex-wrap">
    <label class="row">
      <Switch aria-label="Hardware Volume/Mute Buttons" :model-value="hid?.enabled ?? false"
        :disabled="!hid || locked || busy" @update:model-value="toggle" />
      Hardware Volume/Mute Buttons
    </label>
    <Badge v-if="hid && !hid.error" :label="!hid.enabled ? 'Disabled' : hid.connected ? 'Connected' : 'Waiting for Device'" />
    <code v-if="hid?.last_input_path">Last input: {{ hid.last_input_path }}</code>
  </div>
  <p v-if="hid?.error" role="alert" class="notice">{{ hid.error }}</p>
  <p v-if="error" role="alert" class="notice">{{ error }}</p>
</template>
