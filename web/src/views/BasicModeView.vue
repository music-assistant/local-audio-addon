<script setup lang="ts">
import { computed } from 'vue'
import { Cable, GitFork, SlidersHorizontal, Mic } from '@lucide/vue'
import { useManager } from '../composables/useManagerStream'
import { readOnlyNotice } from '../lib/api'
import { memory } from '../lib/display'
import PlayerHeader from '../components/PlayerHeader.vue'
import Card from '../components/ui/Card.vue'
import Badge from '../components/ui/Badge.vue'
import Button from '../components/ui/Button.vue'

const { status, players, wizardOpen } = useManager()
const basic = computed(() => players.value.find(p => p.id === 'basic') ?? players.value[0])
const features = [
  { icon: GitFork, title: 'Split Multichannel Sound Cards', text: 'Route separate channel pairs to different rooms.' },
  { icon: SlidersHorizontal, title: 'Per-Player Formats & Delays', text: 'Match each output to its DAC and adjust timing.' },
  { icon: Mic, title: 'Line-In Sources', text: 'Share physical inputs with Music Assistant.' },
  { icon: Cable, title: '12V Amp Triggers', text: 'Switch amplifiers on and off with playback.' },
]
</script>

<template>
  <Card>
    <PlayerHeader v-if="basic" :player="basic">
      <Badge v-if="status">{{ memory(status.rss_bytes) }} manager RSS</Badge>
    </PlayerHeader>
    <p v-else class="empty">No Basic player is running.</p>
  </Card>
  <p v-if="status?.read_only" class="notice">{{ readOnlyNotice }}</p>
  <p v-else class="notice">You don't need to use this page for basic playback &mdash; your player is already configured via Home Assistant.</p>
  <h2>Explore Advanced Mode</h2>
  <div class="grid gap-4 sm:grid-cols-2">
    <Card v-for="feature in features" :key="feature.title">
      <span class="icon"><component :is="feature.icon" /></span>
      <h3>{{ feature.title }}</h3>
      <p class="text-muted-foreground">{{ feature.text }}</p>
    </Card>
  </div>
  <div class="row flex-wrap">
    <Button @click="wizardOpen = true">Guided setup</Button>
    <span class="text-muted-foreground">Test outputs or promote to Advanced Mode.</span>
  </div>
</template>
