<script setup lang="ts">
import { ref } from 'vue'
import { AudioWaveform, LoaderCircle } from '@lucide/vue'
import { useAudioAction } from '@/composables/useAudio'
import { request } from '@/lib/api'
import Button from '../ui/Button.vue'

const props = defineProps<{ path: string, channels: string[], advanced?: boolean }>()
const { locked, busy, error, run } = useAudioAction(props.advanced)
const playing = ref('')
async function play(channel: string) {
  playing.value = channel
  await run(() => request(`${props.path}/test-tone`, { channel }), false)
}
</script>

<template>
  <div class="row flex-wrap">
    <div v-for="channel in channels" :key="channel" class="grid gap-1 text-center">
      <span class="text-xs text-muted-foreground">{{ channel }}</span>
      <Button variant="outline" :aria-label="`Test Tone: ${channel}`" :disabled="locked || busy" @click="play(channel)">
        <LoaderCircle v-if="busy && playing === channel" class="animate-spin" />
        <AudioWaveform v-else />Test Tone
      </Button>
    </div>
  </div>
  <p v-if="error" role="alert" class="notice">{{ error }}</p>
  <p v-else-if="playing && !busy" role="status">Test tone started on {{ playing }}.</p>
</template>
