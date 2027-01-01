<script setup lang="ts">
import { SwitchRoot, SwitchThumb } from 'reka-ui'
const checked = defineModel<boolean>()
</script>

<template>
  <SwitchRoot v-model="checked" class="flex h-5 w-9 items-center rounded-full bg-border p-0.5 data-[state=checked]:bg-primary">
    <SwitchThumb class="size-4 rounded-full bg-white shadow transition-transform data-[state=checked]:translate-x-4" />
  </SwitchRoot>
</template>
