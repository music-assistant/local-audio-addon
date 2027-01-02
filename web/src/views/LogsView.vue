<script setup lang="ts">
import { computed, ref, shallowRef, watch, watchEffect } from 'vue'
import { Download, Trash2 } from '@lucide/vue'
import { apiUrl } from '../lib/api'
import { useLogs } from '../composables/useLogs'
import { useAudioAction } from '../composables/useAudio'
import DiagnosticsDialog from '../components/DiagnosticsDialog.vue'
import Button from '../components/ui/Button.vue'
import Card from '../components/ui/Card.vue'
import Input from '../components/ui/Input.vue'
import Switch from '../components/ui/Switch.vue'
import Tabs from '../components/ui/Tabs.vue'

const { entries, error, clear } = useLogs()
const { locked, busy, error: clearError, run } = useAudioAction()
const live = ref(true)
const autoScroll = ref(true)
const output = ref<HTMLPreElement>()
const visible = shallowRef(entries.value)
watchEffect(() => { if (live.value) visible.value = entries.value })
const search = ref('')
const level = ref('All levels')
const category = ref('All categories')
const categories = ['All categories', 'System', 'Player', 'Audio', 'API', 'Config', 'SDK', 'Trigger', 'MQTT']
const aliases: Record<string, string> = { startup: 'system', http: 'api', advanced: 'config' }
function matchesCategory(name: string) {
  const key = name.toLowerCase()
  return category.value === 'All categories' || (aliases[key] ?? key) === category.value.toLowerCase()
}
const lines = computed(() => visible.value
  .filter(e => (level.value === 'All levels' || e.level.toLowerCase() === level.value)
    && matchesCategory(e.category))
  .map(e => `${e.timestamp} [${e.level}] ${e.category}/${e.source}: ${e.message}`)
  .filter(line => line.toLowerCase().includes(search.value.toLowerCase()))
  .join('\n'))
watch([lines, autoScroll], () => {
  if (output.value && autoScroll.value) output.value.scrollTop = output.value.scrollHeight
}, { flush: 'post' })

async function clearLogs() {
  if (await run(clear, false)) visible.value = entries.value
}
</script>

<template>
  <Card title="Manager logs">
    <div class="row flex-wrap">
      <Input v-model="search" class="flex-1" type="search" aria-label="Search logs" placeholder="Search logs" />
      <label class="row"><Switch v-model="live" aria-label="Live logs" />{{ live ? 'Live' : 'Paused' }}</label>
      <label class="row"><Switch v-model="autoScroll" aria-label="Auto-scroll" />Auto-scroll</label>
    </div>
    <Tabs v-model="level" label="Level" :options="['All levels', 'debug', 'info', 'warn', 'error']" />
    <Tabs v-model="category" label="Category" :options="categories" />
    <div class="row flex-wrap">
      <Button variant="outline" :disabled="locked || busy" @click="clearLogs"><Trash2 />Clear</Button>
      <a class="row rounded-md border px-4 py-2 hover:bg-muted" :href="apiUrl('logs/download').href" download><Download />Download</a>
      <DiagnosticsDialog />
    </div>
    <p v-if="error || clearError" class="notice" role="alert">{{ clearError || error }}</p>
    <pre ref="output" class="max-h-[60dvh] overflow-auto rounded-lg bg-background p-4 leading-relaxed select-text">{{ lines || 'No matching logs.' }}</pre>
  </Card>
</template>
