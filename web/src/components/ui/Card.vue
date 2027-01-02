<script setup lang="ts">
defineProps<{ title?: string }>()
</script>

<template>
  <section class="min-w-0 rounded-xl border border-subtle bg-card shadow-sm">
    <h2 v-if="title" class="row rounded-t-xl border-b border-subtle bg-strip px-5 py-3 text-base">
      <slot name="icon" />{{ title }}
    </h2>
    <div class="space-y-4 p-5 wrap-anywhere"><slot /></div>
  </section>
</template>
