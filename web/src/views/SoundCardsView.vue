<script setup lang="ts">
import { RefreshCw } from '@lucide/vue'
import { useManager } from '@/composables/useManagerStream'
import { useHardware } from '@/composables/useHardware'
import { useSinks } from '@/composables/useAudio'
import HardwareList from '@/components/audio/HardwareList.vue'
import SinkSection from '@/components/audio/SinkSection.vue'
import Button from '@/components/ui/Button.vue'

const { wizardOpen } = useManager()
const { cards, devices, loading, error, refresh } = useHardware(true)
const { data, error: sinkError } = useSinks()
</script>

<template>
  <div class="row flex-wrap">
    <h2 class="mr-auto">Sound cards</h2>
    <Button variant="outline" @click="refresh"><RefreshCw />Refresh</Button>
    <Button @click="wizardOpen = true">Guided setup</Button>
  </div>
  <p v-if="error" role="alert" class="notice">{{ error }}</p>
  <p v-else-if="loading" class="empty">Detecting hardware...</p>
  <HardwareList v-else :cards="cards" :devices="devices" />
  <h2>Custom sinks</h2>
  <p v-if="sinkError" role="alert" class="notice">{{ sinkError }}</p>
  <SinkSection v-else :data="data" :devices="devices" />
</template>
