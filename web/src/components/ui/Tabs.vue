<script setup lang="ts">
import { TabsRoot, TabsList, TabsTrigger } from 'reka-ui'
defineProps<{ label: string, options: string[] }>()
const selected = defineModel<string>()
</script>

<template>
  <TabsRoot v-model="selected">
    <TabsList :aria-label="label" class="flex flex-wrap gap-1">
      <TabsTrigger v-for="option in options" :key="option" :value="option"
        class="rounded-full bg-muted px-3 py-1.5 text-xs capitalize data-[state=active]:bg-soft data-[state=active]:text-accent-text">
        {{ option }}
      </TabsTrigger>
    </TabsList>
  </TabsRoot>
</template>
