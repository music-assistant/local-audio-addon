<script setup lang="ts">
import { computed } from 'vue'

const props = defineProps<{ label?: string }>()
const color = computed(() => {
  switch (props.label) {
    case 'Playing':
    case 'Connected': return 'bg-emerald-500/15 text-emerald-400'
    case 'Ready':
    case 'Buffering': return 'bg-blue-500/15 text-blue-400'
    case 'Waiting for Device':
    case 'Connecting':
    case 'Reconnecting':
    case 'Needs Pairing': return 'bg-amber-500/15 text-amber-400'
    case 'Disconnected':
    case 'Error': return 'bg-red-500/15 text-red-400'
    default: return 'bg-muted text-muted-foreground'
  }
})
</script>

<template>
  <span class="inline-flex items-center gap-1.5 rounded-full px-2.5 py-1 text-xs font-medium" :class="color">
    <span v-if="label" class="size-1.5 rounded-full bg-current" />
    <slot>{{ label }}</slot>
  </span>
</template>

<style scoped>
[data-theme="light"] span[class*="text-emerald"] { color: var(--color-emerald-800); }
[data-theme="light"] span[class*="text-blue"] { color: var(--color-blue-800); }
[data-theme="light"] span[class*="text-amber"] { color: var(--color-amber-800); }
[data-theme="light"] span[class*="text-red"] { color: var(--color-red-800); }
</style>
