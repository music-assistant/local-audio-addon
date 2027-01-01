<script setup lang="ts">
import { reactive, ref } from 'vue'
import { AudioWaveform, RefreshCw } from '@lucide/vue'
import { request, type Device } from '../lib/api'
import { useManager } from '../composables/useManagerStream'
import { useHardware } from '../composables/useHardware'
import Card from '../components/ui/Card.vue'
import Badge from '../components/ui/Badge.vue'
import Button from '../components/ui/Button.vue'
import Select from '../components/ui/Select.vue'

const { status } = useManager()
const { cards, devices, loading, error, refresh } = useHardware(true)
const channels = reactive<Record<string, string>>({})
const busy = ref(false)
const feedback = ref('')

async function testTone(device: Device) {
  busy.value = true
  feedback.value = ''
  const channel = channels[device.key] ?? device.sink.channel_map[0]
  try {
    await request(`devices/${encodeURIComponent(device.key)}/test-tone`, { channel })
    feedback.value = `Test tone started on ${device.alias || device.description} (${channel}).`
  } catch (e) {
    feedback.value = String(e)
  } finally {
    busy.value = false
  }
}
</script>

<template>
  <div class="row justify-between">
    <h2>Sound cards</h2>
    <Button variant="outline" @click="refresh"><RefreshCw />Refresh</Button>
  </div>
  <p v-if="error" role="alert" class="notice">{{ error }}</p>
  <p v-else-if="loading" class="empty">Detecting hardware...</p>
  <p v-else-if="!cards.length" class="empty">No sound cards detected.</p>
  <div class="grid-cards">
    <Card v-for="card in cards" :key="card.key" :title="card.display_name">
      <code>{{ card.key }}</code>
      <p>Active profile: <code>{{ card.active_profile }}</code></p>
      <details>
        <summary>Profiles ({{ card.profiles.length }})</summary>
        <p v-for="profile in card.profiles" :key="profile.name" class="mt-2 text-muted-foreground">
          {{ profile.description || profile.name }} {{ profile.available ? '' : '(unavailable)' }}
        </p>
      </details>
    </Card>
  </div>
  <h2>Audio outputs</h2>
  <p v-if="feedback" role="status" class="notice">{{ feedback }}</p>
  <p v-if="!loading && !error && !devices.length" class="empty">No outputs detected.</p>
  <div class="grid-cards">
    <Card v-for="device in devices" :key="device.key" :title="device.alias || device.description">
      <p v-if="device.alias">{{ device.description }}</p>
      <code>{{ device.sink.name }}</code>
      <div class="row flex-wrap">
        <Badge>{{ device.capabilities.channels }} channels</Badge>
        <Badge>{{ device.capabilities.bit_depths.join(' / ') }} bit</Badge>
        <Badge>{{ device.capabilities.inferred ? 'Estimated' : 'Probed' }}</Badge>
      </div>
      <p>{{ device.capabilities.rates.map(rate => rate / 1000).join(' / ') }} kHz</p>
      <div v-if="device.sink.channel_map.length" class="row flex-wrap">
        <Select :model-value="channels[device.key] ?? device.sink.channel_map[0]"
          :options="device.sink.channel_map" aria-label="Test channel"
          @update:model-value="channels[device.key] = $event!" />
        <Button :disabled="busy || !status || status.read_only" @click="testTone(device)">
          <AudioWaveform />Test Tone
        </Button>
      </div>
    </Card>
  </div>
</template>
