<script setup lang="ts">
import { computed, onBeforeUnmount, ref, watch } from 'vue'
import { useAudioAction } from '@/composables/useAudio'
import { request } from '@/lib/api'
import Slider from '../ui/Slider.vue'

const props = defineProps<{ value: number, path: string, limit?: boolean }>()
const { locked, busy, error, run } = useAudioAction(!props.limit)
const preview = ref<number>()
const saved = ref<number>()
const level = computed(() => preview.value ?? saved.value ?? props.value)
watch(() => props.value, () => { saved.value = undefined })
const enforced = ref<boolean>()
const label = props.limit ? 'Max volume' : 'Volume'
let timer: ReturnType<typeof setTimeout> | undefined

function change(value: number) {
  if (locked.value || value === level.value) return
  preview.value = value
  enforced.value = undefined
  clearTimeout(timer)
  timer = setTimeout(save, 150)
}

async function save() {
  timer = undefined
  if (busy.value || preview.value === undefined) return
  const value = preview.value
  const body = props.limit ? { max_volume: value } : { volume: value }
  await run(async () => {
    const result = await request<{ enforced?: boolean }>(props.path, body, 'PUT')
    saved.value = value
    if (preview.value === value) enforced.value = result.enforced
  })
  if (preview.value === value) preview.value = undefined
  else if (!timer) void save()
}
watch(locked, disabled => { if (disabled) preview.value = undefined })
onBeforeUnmount(() => {
  clearTimeout(timer)
  if (timer) void save()
})
</script>

<template>
  <div class="row">
    {{ label }}
    <Slider :value="level" :label="label" :disabled="locked" @preview="change" />
    {{ level }}%
  </div>
  <p v-if="error" role="alert" class="notice">{{ error }}</p>
  <p v-else-if="enforced !== undefined" role="status">{{ enforced ? 'Enforced' : 'Saved only' }}</p>
</template>
