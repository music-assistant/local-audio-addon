<script setup lang="ts">
import { Speaker } from '@lucide/vue'
import { format, playerState } from '../lib/display'
import type { Player } from '../lib/api'
import Badge from './ui/Badge.vue'
defineProps<{ player: Player }>()
</script>

<template>
  <div class="row flex-wrap">
    <span class="icon"><Speaker /></span>
    <div class="min-w-0 flex-1">
      <h2>{{ player.name || player.id }}</h2>
      <code class="text-muted-foreground">{{ player.output || 'Default output' }}</code>
    </div>
    <Badge :label="playerState(player)" />
  </div>
  <div v-if="playerState(player) === 'Playing' && player.title" class="border-l-2 border-primary pl-3">
    <div class="caption">Now playing</div>
    <h3>{{ player.title }}</h3>
    <p class="text-muted-foreground">{{ [player.artist, player.album].filter(Boolean).join(' / ') }}</p>
  </div>
  <div class="flex flex-wrap gap-2">
    <Badge>{{ format(player) }}</Badge>
    <Badge v-if="player.output_delay_ms != null">{{ player.output_delay_ms }} ms delay</Badge>
    <Badge v-if="player.port">Port {{ player.port }}</Badge>
    <slot />
  </div>
</template>
