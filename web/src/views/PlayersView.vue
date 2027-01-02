<script setup lang="ts">
import { onUnmounted } from 'vue'
import { Activity, ArrowRight, Cpu, Speaker, Volume2, ChartNoAxesColumn } from '@lucide/vue'
import { useManager } from '../composables/useManagerStream'
import { useHardware } from '../composables/useHardware'
import PlayerHeader from '../components/PlayerHeader.vue'
import Card from '../components/ui/Card.vue'
import Dialog from '../components/ui/Dialog.vue'
import Button from '../components/ui/Button.vue'
import Slider from '../components/ui/Slider.vue'

const { players, previews, status } = useManager()
const { devices, loading, error, refresh } = useHardware()
onUnmounted(() => previews.value.clear())
</script>

<template>
  <Card title="Live Signal Chain">
    <template #icon><Activity class="text-primary" /></template>
    <p v-if="error" role="alert" class="notice">{{ error }} <Button variant="outline" @click="refresh">Retry</Button></p>
    <div class="grid grid-cols-[1fr_auto_1fr] items-center gap-3">
      <div class="space-y-2">
        <p class="caption">Hardware</p>
        <div v-for="device in devices" :key="device.key" class="row rounded-lg bg-muted p-3">
          <Cpu class="max-sm:hidden" />{{ device.alias || device.description }}
        </div>
        <p v-if="!devices.length">{{ loading ? 'Loading...' : 'No outputs' }}</p>
      </div>
      <ArrowRight class="text-primary" />
      <div class="space-y-2">
        <p class="caption">Active players</p>
        <div v-for="player in players.filter(p => p.running)" :key="player.id" class="row rounded-lg bg-soft p-3">
          <Speaker class="text-primary max-sm:hidden" />{{ player.name || player.id }}
        </div>
        <p v-if="!players.some(p => p.running)">No active players</p>
      </div>
    </div>
  </Card>
  <h2>Players</h2>
  <div class="grid-cards">
    <Card v-for="player in players" :key="player.id">
      <PlayerHeader :player="player" />
      <div v-if="player.player_volume != null">
        <div class="row">
          <Volume2 />
          <Slider :value="player.player_volume" :label="`${player.name} volume preview`"
            @preview="previews.set(player.id, $event)" @end="previews.delete(player.id)" />
          <span>{{ player.player_muted ? 'Muted' : `${player.player_volume}%` }}</span>
        </div>
        <p class="text-xs text-muted-foreground">Preview only. Change volume in Music Assistant.</p>
      </div>
      <Dialog :title="`${player.name} / Stats for Nerds`">
        <template #trigger><Button variant="outline"><ChartNoAxesColumn />Stats for Nerds</Button></template>
        <pre>{{ JSON.stringify(status?.players.find(p => p.id === player.id), null, 2) }}</pre>
      </Dialog>
    </Card>
    <p v-if="!players.length" class="empty">No players configured.</p>
  </div>
  <Card>
    <details>
      <summary class="font-semibold">Line-In Sources</summary>
      <p class="empty">No sources yet. Line-in setup is coming soon.</p>
    </details>
  </Card>
</template>
