<script setup lang="ts">
import { computed, onMounted, ref, watch } from 'vue'
import { Radio, RotateCcw, Settings2 } from '@lucide/vue'
import { request, type MqttStatus } from '../lib/api'
import { useAudioAction } from '../composables/useAudio'
import { useManager } from '../composables/useManagerStream'
import DiagnosticsDialog from '../components/DiagnosticsDialog.vue'
import Badge from '../components/ui/Badge.vue'
import Button from '../components/ui/Button.vue'
import Card from '../components/ui/Card.vue'
import Dialog from '../components/ui/Dialog.vue'
import Input from '../components/ui/Input.vue'
import Slider from '../components/ui/Slider.vue'
import Switch from '../components/ui/Switch.vue'

interface Settings {
  buffer_ms: number | null
  reset_sinks: boolean
  base_player_port: number
  base_source_port: number
}
interface Mqtt {
  enabled: boolean
  host: string
  port: number
  username: string
  password_set: boolean
  use_tls: boolean
  discovery_prefix: string
  base_topic: string
}
const mqttLabels = { disabled: 'Disabled', connecting: 'Connecting', connected: 'Connected', error: 'Error' }

const { status } = useManager()
const { locked, busy, error, run } = useAudioAction()
const disabled = computed(() => locked.value || busy.value)
const settings = ref<Settings>()
const mqtt = ref<Mqtt>()
const mqttStatus = ref<MqttStatus>()
watch(() => status.value?.mqtt, live => {
  if (live) mqttStatus.value = live
}, { immediate: true })

async function refreshMqttStatus() {
  const previous = status.value?.mqtt
  const result = await request<MqttStatus>('mqtt/status')
  if (previous === status.value?.mqtt) mqttStatus.value = result
}

const password = ref('')
const resetOpen = ref(false)
const archive = ref(true)
const saved = ref('')
const players = computed(() => status.value?.players_count ?? 0)
const bufferKiB = computed(() =>
  ((settings.value?.buffer_ms ?? 0) / 1000 * players.value * 48000 * 2 * 4 / 1024).toFixed(1))

async function load() {
  error.value = ''
  try {
    [settings.value, mqtt.value] = await Promise.all([
      request<Settings>('settings'), request<Mqtt>('mqtt'), refreshMqttStatus(),
    ])
  } catch (e) { error.value = String(e) }
}
onMounted(load)

function saveSettings() {
  saved.value = ''
  run(async () => {
    if (!settings.value) return
    if (settings.value.base_player_port === settings.value.base_source_port)
      throw new Error('Player and source ports must be different.')
    settings.value = await request<Settings>('settings', settings.value, 'PUT')
    saved.value = 'Settings saved.'
  }, false)
}
function saveMqtt() {
  saved.value = ''
  run(async () => {
    if (!mqtt.value) return
    const { password_set, ...fields } = mqtt.value
    const body = password.value ? { ...fields, password: password.value } : fields
    mqtt.value = await request<Mqtt>('mqtt', body, 'PUT')
    password.value = ''
    await refreshMqttStatus()
    saved.value = 'MQTT configuration saved.'
  }, false)
}
function reset() {
  if (status.value?.mode !== 'advanced') return
  saved.value = ''
  run(async () => {
    await request('mode/reset', { archive: archive.value })
    if (status.value) status.value = { ...status.value, mode: 'basic' }
    resetOpen.value = false
    password.value = ''
    settings.value = mqtt.value = undefined
    await load()
    saved.value = 'Reset to Basic Mode complete.'
  })
}
</script>

<template>
  <Card v-if="settings" title="Global settings">
    <template #icon><Settings2 class="text-primary" /></template>
    <form class="space-y-4" @submit.prevent="saveSettings" @input="saved = ''">
      <label class="row">
        <Switch :model-value="settings.buffer_ms != null" :disabled="disabled" aria-label="Override global buffer"
          @update:model-value="settings.buffer_ms = $event ? 500 : null" />
        Override global buffer
      </label>
      <div v-if="settings.buffer_ms != null" class="row flex-wrap">
        <Slider label="Global buffer" :value="settings.buffer_ms" :min="10" :max="2000" :disabled="disabled"
          @preview="settings.buffer_ms = $event" />
        <output class="tabular-nums">{{ settings.buffer_ms }} ms</output>
      </div>
      <p v-if="settings.buffer_ms != null" class="text-muted-foreground tabular-nums">
        Pi 4 estimated buffer RAM: {{ bufferKiB }} KiB if all {{ players }} {{ players === 1 ? 'player uses' : 'players use' }}
        this buffer at 48 kHz, stereo, 32-bit PCM.
      </p>
      <p v-else>Use the sendspin-cli default or inherited Basic Mode buffer.</p>
      <p class="text-muted-foreground">Saving a buffer change restarts affected Advanced Mode players. Per-player overrides take priority.</p>
      <label class="row"><Switch v-model="settings.reset_sinks" aria-label="Sink Reset" :disabled="disabled" />Sink Reset (#281)</label>
      <div class="grid gap-3 sm:grid-cols-2">
        <label>Base player port<input v-model.number="settings.base_player_port" class="field" type="number" min="1024" max="65535" required :disabled="disabled"></label>
        <label>Base source port<input v-model.number="settings.base_source_port" class="field" type="number" min="1024" max="65535" required :disabled="disabled"></label>
      </div>
      <Button type="submit" :disabled="disabled">Save settings</Button>
    </form>
  </Card>
  <Card v-if="mqtt" title="Home Assistant MQTT Discovery">
    <template #icon><Radio class="text-primary" /></template>
    <form class="space-y-4" @submit.prevent="saveMqtt" @input="saved = ''">
      <div class="row flex-wrap">
        <label class="row"><Switch v-model="mqtt.enabled" aria-label="Enable MQTT" :disabled="disabled" />Enable MQTT</label>
        <label class="row"><Switch v-model="mqtt.use_tls" :disabled="disabled" />Use TLS</label>
      </div>
      <div v-if="mqttStatus" role="status" class="row flex-wrap">
        <Badge :label="mqttLabels[mqttStatus.status]" />
        <code v-if="mqttStatus.broker">{{ mqttStatus.broker }}</code>
        <span v-if="mqttStatus.status === 'error' && mqttStatus.error" class="notice">{{ mqttStatus.error }}</span>
      </div>
      <div class="grid gap-3 sm:grid-cols-2">
        <label>Host<Input v-model="mqtt.host" class="w-full" :required="mqtt.enabled" :disabled="disabled" /></label>
        <label>Port<input v-model.number="mqtt.port" class="field" type="number" min="1" max="65535" required :disabled="disabled"></label>
        <label>Username<Input v-model="mqtt.username" class="w-full" autocomplete="username" :disabled="disabled" /></label>
        <label>Password<Input v-model="password" class="w-full" type="password" autocomplete="new-password"
          :placeholder="mqtt.password_set ? 'Leave blank to keep saved password' : 'Not set'" :disabled="disabled" /></label>
        <label>Discovery prefix<Input v-model="mqtt.discovery_prefix" class="w-full" required :disabled="disabled" /></label>
        <label>Base topic<Input v-model="mqtt.base_topic" class="w-full" required :disabled="disabled" /></label>
      </div>
      <Button type="submit" :disabled="disabled">Save MQTT</Button>
    </form>
  </Card>
  <p v-if="saved" role="status" class="notice">{{ saved }}</p>
  <p v-if="error && !resetOpen" role="alert" class="notice">
    {{ error }} <Button v-if="!settings" variant="outline" @click="load">Retry</Button>
  </p>
  <div class="row flex-wrap">
    <DiagnosticsDialog />
    <Dialog v-model:open="resetOpen" title="Reset to Basic Mode?" :prevent-close="busy">
      <template #trigger>
        <Button variant="outline" :disabled="disabled || status?.mode !== 'advanced'" @click="archive = true; error = ''">
          <RotateCcw />Reset to Basic Mode
        </Button>
      </template>
      <div class="space-y-4">
        <p>This stops all advanced players and sources. What should happen to the advanced configuration?</p>
        <label class="row"><input v-model="archive" name="reset" type="radio" :value="true" :disabled="disabled">Archive configuration</label>
        <label class="row"><input v-model="archive" name="reset" type="radio" :value="false" :disabled="disabled">Wipe configuration permanently</label>
        <p v-if="error" role="alert" class="notice">{{ error }}</p>
        <div class="row justify-end">
          <Button variant="outline" :disabled="busy" @click="resetOpen = false">Cancel</Button>
          <Button :disabled="disabled || status?.mode !== 'advanced'" @click="reset">Confirm reset</Button>
        </div>
      </div>
    </Dialog>
  </div>
</template>
