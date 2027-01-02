<script setup lang="ts">
import { DialogRoot, DialogTrigger, DialogPortal, DialogOverlay, DialogContent, DialogTitle, DialogClose } from 'reka-ui'
import { X } from '@lucide/vue'
import Button from './Button.vue'
defineProps<{ title: string, preventClose?: boolean }>()
const open = defineModel<boolean>('open')
</script>

<template>
  <DialogRoot :open="open" @update:open="value => { if (value || !preventClose) open = value }">
    <DialogTrigger v-if="$slots.trigger" as-child><slot name="trigger" /></DialogTrigger>
    <DialogPortal>
      <DialogOverlay class="fixed inset-0 z-40 bg-black/60" />
      <DialogContent :aria-describedby="undefined" class="fixed top-1/2 left-1/2 z-50 max-h-[85dvh] w-[94vw] max-w-xl -translate-1/2 overflow-auto rounded-xl border bg-card p-5 shadow-xl">
        <DialogTitle class="mb-4 pr-10">{{ title }}</DialogTitle>
        <DialogClose as-child>
          <Button variant="ghost" class="absolute top-3 right-3 px-2" aria-label="Close" :disabled="preventClose"><X /></Button>
        </DialogClose>
        <slot />
      </DialogContent>
    </DialogPortal>
  </DialogRoot>
</template>
