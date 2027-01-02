<script setup lang="ts">
const value = defineModel<string>()
</script>

<template>
  <input v-model="value" class="h-9 min-w-0 rounded-md border bg-transparent px-3 shadow-sm placeholder:text-muted-foreground">
</template>
