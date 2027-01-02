<script setup lang="ts">
import { ref, watch } from 'vue'
import { Download, FileSearch } from '@lucide/vue'
import { apiUrl } from '@/lib/api'
import { useManager } from '@/composables/useManagerStream'
import Button from './ui/Button.vue'
import Dialog from './ui/Dialog.vue'

const { status } = useManager()
const open = ref(false)
const phases = ref<string[]>([])
const download = ref('')
const failed = ref(false)

watch(open, (visible, _, cleanup) => {
  if (!visible) return
  phases.value = []
  download.value = ''
  failed.value = false
  let source: EventSource
  try {
    source = new EventSource(apiUrl('diagnostics/stream'))
  } catch {
    failed.value = true
    return
  }
  const fail = () => {
    source.close()
    failed.value = true
  }
  source.onerror = fail
  source.addEventListener('progress', event => {
    try {
      const { phase, name } = JSON.parse(event.data)
      if (phase !== phases.value.length + 1 || phase > 10 || typeof name !== 'string') return fail()
      phases.value.push(name)
    } catch { fail() }
  })
  source.addEventListener('complete', event => {
    source.close()
    if (phases.value.length !== 10) return fail()
    try {
      const { id } = JSON.parse(event.data)
      download.value = apiUrl(`diagnostics/download${id ? `?id=${encodeURIComponent(id)}` : ''}`).href
    } catch { fail() }
  })
  cleanup(() => source.close())
})
</script>

<template>
  <Dialog v-model:open="open" title="Diagnostics export">
    <template #trigger><Button variant="outline" :disabled="!status || status.read_only"><FileSearch />Export diagnostics</Button></template>
    <div class="space-y-4">
      <p class="notice">IPv4 addresses and credentials are redacted. Review the JSON before sharing it.</p>
      <p role="status">{{ download ? 'Complete' : 'Collecting diagnostics' }} · {{ phases.length }} / 10</p>
      <progress class="w-full accent-primary" max="10" :value="phases.length" aria-label="Diagnostics progress" />
      <ol class="list-inside list-decimal space-y-1">
        <li v-for="(name, index) in phases" :key="index">{{ name }}</li>
      </ol>
      <p v-if="failed" role="alert" class="notice">Collection failed. Close and reopen to try again.</p>
      <a v-else-if="download" :href="download" download class="inline-flex items-center gap-2 rounded-md bg-primary px-4 py-2 text-black">
        <Download />Download diagnostics
      </a>
    </div>
  </Dialog>
</template>
