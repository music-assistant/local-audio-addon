<script setup lang="ts">
import { onMounted, shallowRef, ref, watch } from 'vue'
import { request, type Player } from '@/lib/api'
import { format, playerState } from '@/lib/display'
import { useManager } from '@/composables/useManagerStream'

const props = defineProps<{ id: string }>()
const { players } = useManager()
const stats = shallowRef<Player>()
const error = ref('')
watch(() => players.value.find(player => player.id === props.id), player => {
  // Snapshots are complete. Replacing rather than merging clears stale format and pairing data.
  stats.value = player
  error.value = ''
})
onMounted(async () => {
  try {
    const initial = await request<Player>(`players/${encodeURIComponent(props.id)}/stats`)
    stats.value ??= initial
  } catch (e) { if (!stats.value) error.value = String(e) }
})
</script>

<template>
  <p v-if="error" role="alert" class="notice">{{ error }}</p>
  <p v-else-if="!stats" role="status">Loading player stats…</p>
  <template v-else>
    <dl class="mb-4 grid grid-cols-[auto_1fr] gap-3 wrap-anywhere [&>dt]:text-muted-foreground">
      <dt>Format</dt><dd>{{ format(stats) }}</dd>
      <dt>Buffer</dt><dd>{{ stats.buffer_ms == null ? 'sendspin-cli default' : `${stats.buffer_ms} ms` }}</dd>
      <dt>Output delay</dt><dd>{{ stats.output_delay_ms == null ? '—' : `${stats.output_delay_ms} ms` }}</dd>
      <dt>Client ID</dt><dd>{{ stats.client_id || '—' }}</dd>
      <dt>Server ID</dt><dd>{{ stats.server_id || '—' }}</dd>
      <dt>Connection</dt><dd>{{ stats.connected ? 'Connected' : 'Disconnected' }}</dd>
      <dt>State</dt><dd>{{ playerState(stats) }}</dd>
      <dt>Pairing trust</dt><dd>{{ stats.trust || '—' }}</dd>
      <dt>Paired servers</dt><dd>{{ stats.paired_servers ?? '—' }}</dd>
    </dl>
    <p class="notice">Extended Kalman sync data requires sendspin-cli update.</p>
  </template>
</template>
