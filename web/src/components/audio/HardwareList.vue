<script setup lang="ts">
import { computed } from 'vue'
import type { Device, SoundCard } from '@/lib/api'
import Badge from '../ui/Badge.vue'
import Card from '../ui/Card.vue'
import AudioOutput from './AudioOutput.vue'
import CardSettings from './CardSettings.vue'

const props = defineProps<{ cards: SoundCard[], devices: Device[], testOnly?: boolean, expanded?: boolean }>()
const buses: Record<string, string> = { usb: 'USB', pci: 'PCI', hdmi: 'HDMI', bluetooth: 'Bluetooth', virtual: 'Virtual' }
const outputs = computed(() => {
  const groups = new Map<string, Device[]>()
  for (const device of props.devices) {
    const card = props.cards.find(c => c.key === device.key)
      ?? props.cards.find(c => device.key.startsWith(`${c.key}_sink_`))
    const key = card?.key ?? ''
    if (!groups.has(key)) groups.set(key, [])
    groups.get(key)!.push(device)
  }
  return groups
})
</script>

<template>
  <p v-if="!cards.length" class="empty">No sound cards detected.</p>
  <Card v-for="card in cards" :key="card.key">
    <details :open="expanded" class="space-y-4">
      <summary class="font-semibold">
        {{ card.display_name }}
        <Badge>{{ buses[card.bus_type] ?? card.bus_type }}</Badge>
        <Badge v-if="card.active_profile === 'off'" label="Waiting for Device">Profile off</Badge>
        <code v-else class="ml-2 text-muted-foreground">{{ card.active_profile }}</code>
      </summary>
      <CardSettings v-if="!testOnly" :card="card" />
      <AudioOutput v-for="device in outputs.get(card.key)" :key="device.key" :device="device"
        :test-only="testOnly" class="border-t pt-4" />
    </details>
  </Card>
  <Card v-for="device in outputs.get('')" :key="device.key">
    <Badge>{{ buses[device.bus_type] ?? device.bus_type }}</Badge>
    <AudioOutput :device="device" :test-only="testOnly" />
  </Card>
  <p v-if="!devices.length" class="empty">No outputs detected.</p>
</template>
