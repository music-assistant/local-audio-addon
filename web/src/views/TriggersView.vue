<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { RefreshCw } from '@lucide/vue'
import { request, type TriggerState } from '@/lib/api'
import { useManager } from '@/composables/useManagerStream'
import { useAudioAction, useSinks } from '@/composables/useAudio'
import Button from '@/components/ui/Button.vue'
import Switch from '@/components/ui/Switch.vue'
import AddBoard from '@/components/triggers/AddBoard.vue'
import BoardCard from '@/components/triggers/BoardCard.vue'

const { status } = useManager()
const advanced = computed(() => status.value?.mode === 'advanced')
const ready = computed(() => advanced.value && status.value?.triggers_ready !== false)
const { data, error: sinkError } = useSinks()
const { locked, busy, error, run } = useAudioAction(true)
const disabled = computed(() => locked.value || busy.value)
const state = ref<TriggerState>()
const retry = ref(0)

watch([ready, retry], async ([active], _, cleanup) => {
  state.value = undefined
  error.value = ''
  if (!active) return
  let stale = false
  cleanup(() => { stale = true })
  try {
    const result = await request<TriggerState>('triggers')
    if (!stale) state.value = result
  } catch (e) {
    if (!stale) error.value = String(e)
  }
}, { immediate: true })

// Status omits secrets. Patch only live fields, never replace editable configuration.
watch(() => status.value?.triggers, live => {
  if (!live || !state.value) return
  state.value.enabled = live.enabled
  for (const board of state.value.boards) {
    const update = live.boards.find(b => b.id === board.id)
    if (!update) continue
    board.connected = update.connected
    board.channels.forEach((channel, i) => {
      const current = update.channels[i]
      if (!current) return
      channel.power = current.power
      channel.override = current.override
      channel.scheduled_off_time = current.scheduled_off_time
    })
  }
})

function mutate(path: string, body?: object, method?: 'POST' | 'PUT' | 'DELETE') {
  return run(async () => {
    const result = await request<TriggerState>(`triggers/${path}`, body, method)
    if (advanced.value) state.value = result
  }, false)
}
</script>

<template>
  <p v-if="status && !advanced" class="notice">Switch to Advanced Mode to configure 12V triggers.</p>
  <p v-else-if="status?.trigger_error" role="alert" class="notice">{{ status.trigger_error }}</p>
  <template v-else-if="state">
    <div class="row flex-wrap">
      <label class="row mr-auto font-semibold">
        <Switch aria-label="Enable triggers" :model-value="state.enabled" :disabled="disabled"
          @update:model-value="enabled => mutate('enabled', { enabled }, 'PUT')" />
        Enable triggers
      </label>
      <AddBoard :existing="state.boards.map(b => b.id)" :disabled="disabled" :error="error"
        :mutate="mutate" @clear-error="error = ''" />
    </div>
    <p class="text-muted-foreground">A channel turns on when any assigned sink plays. The off delay starts when all assigned sinks stop.</p>
    <p v-if="sinkError" role="alert" class="notice">{{ sinkError }}</p>
    <p v-if="error" role="alert" class="notice">{{ error }}</p>
    <p v-if="!state.boards.length" class="empty">Discover a USB or GPIO board, or add a virtual board for webhooks.</p>
    <BoardCard v-for="board in state.boards" :key="board.id" :board="board" :sinks="data.sinks"
      :disabled="disabled" :enabled="state.enabled" :mutate="mutate" />
  </template>
  <div v-else-if="error" class="row">
    <p role="alert" class="notice">{{ error }}</p>
    <Button variant="outline" @click="retry++"><RefreshCw />Retry</Button>
  </div>
  <p v-else class="empty">Loading triggers…</p>
</template>
