<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { ApiError, request, type Device } from '@/lib/api'
import { useAudioAction } from '@/composables/useAudio'
import { useManager } from '@/composables/useManagerStream'
import Input from '../ui/Input.vue'
import Button from '../ui/Button.vue'
import Switch from '../ui/Switch.vue'

const props = defineProps<{ devices: Device[] }>()
const emit = defineEmits<{ created: [name: string], busy: [active: boolean], pending: [hasRows: boolean], promote: [] }>()
const { status } = useManager()
const { locked, busy, error, run } = useAudioAction(true)
const rows = ref<{ name: string, device: string, autostart: boolean }[]>([])
watch(() => rows.value.length > 0, pending => emit('pending', pending))
const outputs = computed(() => props.devices.filter(d => !d.hidden))
const valid = computed(() => rows.value.length > 0 && rows.value.every(row =>
  row.name.trim() && outputs.value.some(d => d.sink.name === row.device)))

async function create() {
  emit('busy', true)
  await run(async () => {
    while (rows.value.length && !locked.value) {
      const row = rows.value[0]
      try {
        await request('players', { ...row, auto_resume: false })
      } catch (e) {
        if (e instanceof ApiError && [404, 405, 409].includes(e.status)) {
          throw new Error('Player creation unavailable. Check Advanced Mode, player names and manager support.')
        }
        throw e
      }
      emit('created', row.name)
      rows.value.shift()
    }
  }, false)
  emit('busy', false)
}
</script>

<template>
  <div class="space-y-4">
    <Button v-if="status?.mode === 'basic'" :disabled="status.read_only" @click="emit('promote')">Promote to Advanced Mode</Button>
    <p v-if="!outputs.length">No visible outputs available.</p>
    <div v-for="(row, index) in rows" :key="index" class="space-y-2 rounded-lg border p-3">
      <Input v-model.trim="row.name" :disabled="locked || busy" aria-label="Player name" placeholder="Player name" />
      <select v-model="row.device" class="field" :disabled="locked || busy" aria-label="Player output">
        <option v-for="d in outputs" :key="d.key" :value="d.sink.name">{{ d.alias || d.description }} ({{ d.sink.name }})</option>
      </select>
      <div class="row">
        <Switch v-model="row.autostart" :disabled="locked || busy" aria-label="Autostart" />Autostart
        <Button variant="ghost" :disabled="busy" @click="rows.splice(index, 1)">Remove</Button>
      </div>
    </div>
    <div class="row flex-wrap">
      <Button variant="outline" :disabled="locked || busy || !outputs.length"
        @click="rows.push({ name: '', device: outputs[0].sink.name, autostart: true })">Add player</Button>
      <Button :disabled="locked || busy || !valid" @click="create">{{ busy ? 'Creating...' : 'Create players' }}</Button>
    </div>
    <p v-if="error" role="alert" class="notice">{{ error }}</p>
  </div>
</template>
