<script setup lang="ts">
import { ref, watch } from 'vue'
import { ApiError, request } from '@/lib/api'
import { useAudioAction } from '@/composables/useAudio'
import { useManager } from '@/composables/useManagerStream'
import Button from '../ui/Button.vue'
import Badge from '../ui/Badge.vue'
import Dialog from '../ui/Dialog.vue'

interface Candidate {
  name: string
  already_present: boolean
  importable: boolean
  unsupported_option?: string
}
const { locked, busy, error, run } = useAudioAction(true)
const { status } = useManager()
const open = ref(false)
const loading = ref(false)
const entries = ref<Candidate[]>([])
const selected = ref<string[]>([])
const warning = ref('')
watch(open, async (active, _, cleanup) => {
  if (!active) return
  let stale = false
  cleanup(() => { stale = true })
  error.value = ''
  entries.value = []
  selected.value = []
  loading.value = true
  try {
    const { sinks } = await request<{ sinks: Candidate[] }>('sinks/import/scan')
    if (stale) return
    entries.value = sinks
    selected.value = sinks.filter(s => s.importable && !s.already_present).map(s => s.name)
  } catch (e) {
    if (!stale) error.value = e instanceof ApiError && e.status === 404
      ? 'default.pa was not found. Mount the legacy file or check the configured path, then reopen this dialog.'
      : String(e)
  } finally {
    if (!stale) loading.value = false
  }
})
async function apply() {
  const ok = await run(async () => {
    const result = await request<{ file_updated: boolean }>('sinks/import', { names: selected.value })
    warning.value = result.file_updated === false ? 'Imported, but default.pa could not be updated. Disable duplicate entries manually.' : ''
  })
  if (ok) open.value = false
}
</script>

<template>
  <Dialog v-model:open="open" title="Import legacy sinks">
    <template #trigger><Button variant="outline" :disabled="!status || status.read_only">Import default.pa</Button></template>
    <div class="space-y-4">
      <p v-if="loading">Scanning default.pa...</p>
      <p v-else-if="!entries.length && !error">No legacy sinks found.</p>
      <label v-for="s in entries" :key="s.name" class="row flex-wrap">
        <input v-model="selected" type="checkbox" :value="s.name"
          :disabled="locked || busy || s.already_present || !s.importable">
        <code>{{ s.name }}</code>
        <Badge v-if="s.already_present">Already present</Badge>
        <Badge v-if="!s.importable">Unsupported option: {{ s.unsupported_option }}</Badge>
        <Badge v-else-if="!s.already_present">Importable</Badge>
      </label>
      <p v-if="error" role="alert" class="notice">{{ error }}</p>
      <p v-if="entries.length">Imported entries will be commented out in default.pa.</p>
      <Button :disabled="locked || busy || !selected.length" @click="apply">Apply</Button>
    </div>
  </Dialog>
  <p v-if="warning" role="alert" class="notice">{{ warning }}</p>
</template>
