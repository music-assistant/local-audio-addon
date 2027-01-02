<script setup lang="ts">
import { SelectRoot, SelectTrigger, SelectValue, SelectPortal, SelectContent, SelectViewport, SelectItem, SelectItemText } from 'reka-ui'
import { ChevronDown } from '@lucide/vue'
defineProps<{ options: string[] }>()
const selected = defineModel<string>()
defineOptions({ inheritAttrs: false })
</script>

<template>
  <SelectRoot v-model="selected">
    <SelectTrigger v-bind="$attrs" class="row h-9 rounded-md border px-3"><SelectValue /><ChevronDown /></SelectTrigger>
    <SelectPortal>
      <SelectContent class="z-50 rounded-md border bg-card p-1 shadow-md">
        <SelectViewport>
          <SelectItem v-for="option in options" :key="option" :value="option" class="rounded p-2 data-highlighted:bg-muted">
            <SelectItemText>{{ option }}</SelectItemText>
          </SelectItem>
        </SelectViewport>
      </SelectContent>
    </SelectPortal>
  </SelectRoot>
</template>
