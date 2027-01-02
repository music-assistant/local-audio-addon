<script setup lang="ts">
import { onMounted, ref } from 'vue'
import { request, type Player } from '@/lib/api'
import { format, playerState } from '@/lib/display'

interface Stats extends Player {
  buffer_ms?: number | null
  client_id?: string
  server_id?: string
  trust?: string
  paired_servers?: number | null
}
const props = defineProps<{ id: string }>()
const stats = ref<Stats>()
const error = ref('')
onMounted(async () => {
  try {
    stats.value = await request<Stats>(`players/${encodeURIComponent(props.id)}/stats`)
  } catch (e) { error.value = String(e) }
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
