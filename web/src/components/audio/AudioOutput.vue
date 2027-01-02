<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { request, type Device } from '@/lib/api'
import { useAudioAction } from '@/composables/useAudio'
import Badge from '../ui/Badge.vue'
import Button from '../ui/Button.vue'
import Input from '../ui/Input.vue'
import Switch from '../ui/Switch.vue'
import HidButtons from './HidButtons.vue'
import TestTone from './TestTone.vue'

const props = defineProps<{ device: Device, testOnly?: boolean }>()
const { locked, busy, error, run } = useAudioAction()
const path = computed(() => `devices/${encodeURIComponent(props.device.key)}`)
const alias = ref(props.device.alias)
watch(() => props.device.alias, value => { alias.value = value })
function save(body: object) {
  return run(() => request(path.value, body, 'PUT'))
}
</script>

<template>
  <section class="space-y-3">
    <h3>{{ device.alias || device.description }}</h3>
    <code>{{ device.sink.name }}</code>
    <div class="row flex-wrap">
      <Badge>{{ device.capabilities.channels }} channels</Badge>
      <Badge>{{ device.capabilities.bit_depths.join(' / ') }} bit</Badge>
      <Badge>{{ device.capabilities.rates.map(rate => rate / 1000).join(' / ') }} kHz</Badge>
      <Badge>{{ device.capabilities.inferred ? 'Inferred' : 'Probed' }}</Badge>
    </div>
    <div v-if="!testOnly" class="row flex-wrap">
      <Input v-model="alias" aria-label="Output alias" :placeholder="device.description" :disabled="locked || busy" />
      <Button variant="outline" :disabled="locked || busy || alias === device.alias" @click="save({ alias })">Save alias</Button>
      <Switch aria-label="Hidden" :model-value="device.hidden" :disabled="locked || busy"
        @update:model-value="save({ hidden: $event })" />Hidden
    </div>
    <p v-if="error" role="alert" class="notice">{{ error }}</p>
    <HidButtons v-if="!testOnly && device.bus_type === 'usb'" :path="path" />
    <TestTone :path="path" :channels="device.sink.channel_map" />
  </section>
</template>
