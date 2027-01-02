<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { useAudioAction } from '@/composables/useAudio'
import { request, type Device } from '@/lib/api'
import Dialog from '../ui/Dialog.vue'
import Input from '../ui/Input.vue'
import Button from '../ui/Button.vue'

const props = defineProps<{ devices: Device[], existing: string[] }>()
const { locked, busy, error, run } = useAudioAction(true)
const open = ref(false)
const type = ref('remap')
const name = ref('')
const description = ref('')
const master = ref('')
const channels = computed(() => props.devices.find(d => d.sink.name === master.value)?.sink.channel_map ?? [])
const left = ref('')
const right = ref('')
const slaves = ref<string[]>([])
watch(open, () => {
  error.value = name.value = description.value = ''
  master.value = props.devices[0]?.sink.name ?? ''
  slaves.value = []
})
watch([master, open], () => {
  left.value = channels.value[0] ?? ''
  right.value = channels.value[1] ?? ''
})
const duplicate = computed(() => props.existing.includes(name.value) || props.devices.some(d => d.sink.name === name.value))
const valid = computed(() => type.value === 'combine'
  ? name.value && slaves.value.length >= 2 && slaves.value.every(s => props.devices.some(d => d.sink.name === s))
  : channels.value.includes(left.value) && (!right.value || (right.value !== left.value && channels.value.includes(right.value))))

async function create() {
  if (!valid.value || duplicate.value) return
  const routing = type.value === 'combine' ? { slaves: slaves.value }
    : { master_sink: master.value, master_channel_map: [left.value, right.value].filter(Boolean) }
  const body = { name: name.value || undefined, description: description.value || undefined, ...routing }
  if (await run(() => request(`sinks/${type.value}`, body))) open.value = false
}
</script>

<template>
  <Dialog v-model:open="open" title="Create custom sink">
    <template #trigger><Button :disabled="locked || !devices.length">Create custom sink</Button></template>
    <form class="space-y-4" @submit.prevent="create">
      <select v-model="type" class="field" aria-label="Sink type">
        <option value="remap">Remap</option><option value="combine">Combine</option>
      </select>
      <Input v-model.trim="name" class="w-full" aria-label="Sink name" maxlength="100"
        pattern="[A-Za-z0-9_.\-]+" title="Letters, numbers, dots, underscores and hyphens"
        :placeholder="type === 'remap' ? 'Name (automatic)' : 'Name'" />
      <p v-if="duplicate" role="alert">This sink name is already in use.</p>
      <Input v-model="description" class="w-full" aria-label="Description" placeholder="Description (optional)" />
      <template v-if="type === 'remap'">
        <label class="block">Master sink
          <select v-model="master" class="field">
            <option v-for="d in devices" :key="d.key" :value="d.sink.name">{{ d.sink.name }}</option>
          </select>
        </label>
        <div class="grid grid-cols-2 gap-3">
          <label>Left / mono
            <select v-model="left" class="field"><option v-for="c in channels" :key="c">{{ c }}</option></select>
          </label>
          <label>Right
            <select v-model="right" class="field">
              <option value="">None (mono)</option>
              <option v-for="c in channels" :key="c" :disabled="c === left">{{ c }}</option>
            </select>
          </label>
        </div>
      </template>
      <fieldset v-else class="space-y-2">
        <legend>Choose at least two sinks</legend>
        <label v-for="d in devices" :key="d.key" class="row wrap-anywhere">
          <input v-model="slaves" type="checkbox" :value="d.sink.name">{{ d.sink.name }}
        </label>
      </fieldset>
      <p v-if="error" role="alert" class="notice">{{ error }}</p>
      <Button type="submit" :disabled="locked || busy || !valid || duplicate">Create</Button>
    </form>
  </Dialog>
</template>
