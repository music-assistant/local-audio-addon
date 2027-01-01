<script setup lang="ts">
import { SliderRoot, SliderRange, SliderThumb, SliderTrack } from 'reka-ui'
defineProps<{ value: number, label: string }>()
const emit = defineEmits<{ preview: [value: number], end: [] }>()
</script>

<template>
  <SliderRoot :model-value="[value]" class="relative flex h-6 flex-1 touch-none items-center select-none"
    @pointerdown.capture="emit('preview', value)"
    @update:model-value="values => values && emit('preview', values[0])"
    @value-commit="emit('end')" @pointercancel="emit('end')" @focusout="emit('end')"
    @lostpointercapture="emit('end')">
    <SliderTrack class="relative h-1.5 flex-1 rounded-full bg-border">
      <SliderRange class="absolute h-full rounded-full bg-primary" />
    </SliderTrack>
    <SliderThumb :aria-label="label" class="block size-4 rounded-full border-2 border-primary bg-card" />
  </SliderRoot>
</template>
