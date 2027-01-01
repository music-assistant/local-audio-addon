<script setup lang="ts">
import { cva } from 'class-variance-authority'
import type { ClassValue } from 'clsx'
import { cn } from '@/lib/utils'

defineProps<{ variant?: 'default' | 'outline' | 'ghost', class?: ClassValue }>()
const button = cva('inline-flex items-center justify-center gap-2 rounded-md px-4 h-9 font-medium text-sm transition-colors disabled:opacity-50 disabled:pointer-events-none', {
  variants: {
    variant: {
      default: 'bg-primary text-black hover:bg-primary/85',
      outline: 'border bg-card hover:bg-muted',
      ghost: 'hover:bg-muted',
    },
  },
  defaultVariants: { variant: 'default' },
})
</script>

<template>
  <button type="button" :class="cn(button({ variant }), $props.class)"><slot /></button>
</template>
