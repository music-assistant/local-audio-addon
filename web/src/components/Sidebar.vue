<script setup lang="ts">
import { AudioLines, WandSparkles } from '@lucide/vue'
import { useManager } from '../composables/useManagerStream'
import { pages } from '../lib/navigation'
import { memory, uptime } from '../lib/display'
import Badge from './ui/Badge.vue'
import Button from './ui/Button.vue'
import Dialog from './ui/Dialog.vue'

defineEmits<{ navigate: [] }>()
const { status, connection, players } = useManager()
</script>

<template>
  <aside class="flex h-dvh w-64 shrink-0 flex-col overflow-auto border-r border-subtle bg-card p-4">
    <div class="row mb-8 px-1">
      <span class="grid size-10 place-items-center rounded-xl bg-primary text-black"><AudioLines /></span>
      <div><h2>Local Audio</h2><p class="text-xs text-muted-foreground">Music Assistant</p></div>
    </div>
    <nav aria-label="Main">
      <div v-for="group in ['Audio', 'System']" :key="group" class="mb-7 space-y-1">
        <h3 class="caption mb-2 px-3">{{ group }}</h3>
        <RouterLink v-for="page in pages.filter(item => item.group === group)" :key="page.path"
          :to="page.path" class="row rounded-lg px-3 py-3 font-medium hover:bg-muted"
          exact-active-class="bg-soft text-accent-text" @click="$emit('navigate')">
          <component :is="page.icon" />{{ page.title }}
        </RouterLink>
      </div>
      <h3 class="caption mb-2 px-3">Tools</h3>
      <Dialog title="Setup Wizard">
        <template #trigger>
          <Button variant="outline" class="w-full justify-start"><WandSparkles />Setup Wizard</Button>
        </template>
        Guided sound card setup is coming in the next milestone. Inspect your outputs in Sound Cards &amp; Splits.
      </Dialog>
    </nav>
    <footer class="mt-auto pt-6">
      <div class="space-y-3 rounded-xl border border-subtle bg-strip p-3 text-xs">
        <h3 class="row justify-between">Supervisor <Badge :label="connection" /></h3>
        <dl v-if="status" class="grid grid-cols-[1fr_auto] gap-2 text-muted-foreground">
          <dt>Manager RSS</dt><dd>{{ memory(status.rss_bytes) }}</dd>
          <dt>Uptime</dt><dd>{{ uptime(status.uptime_seconds) }}</dd>
          <dt>Active players</dt><dd>{{ players.filter(p => p.running).length }} / {{ status.players_count }}</dd>
        </dl>
      </div>
    </footer>
  </aside>
</template>
