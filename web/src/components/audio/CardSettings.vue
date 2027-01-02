<script setup lang="ts">
import { request, type SoundCard } from '@/lib/api'
import { useAudioAction } from '@/composables/useAudio'
import Switch from '../ui/Switch.vue'
import VolumeControl from './VolumeControl.vue'

const props = defineProps<{ card: SoundCard }>()
const { locked, busy, error, run } = useAudioAction()
const path = `cards/${encodeURIComponent(props.card.key)}`
function save(action: string, body: object) {
  return run(() => request(`${path}/${action}`, body, 'PUT'))
}
</script>

<template>
  <label class="block">Profile
    <select class="field" :disabled="locked || busy" :value="card.active_profile"
      @change="save('profile', { profile_name: ($event.target as HTMLSelectElement).value })">
      <option v-for="p in card.profiles" :key="p.name" :value="p.name" :disabled="!p.available">
        {{ p.description || p.name }} {{ p.available ? '' : '(unavailable)' }}
      </option>
    </select>
  </label>
  <div class="row flex-wrap">
    <label class="grow">Boot mute
      <select class="field" :disabled="locked || busy" :value="card.boot_muted"
        @change="save('boot-mute', { boot_muted: ($event.target as HTMLSelectElement).value })">
        <option>unset</option><option>muted</option><option>unmuted</option>
      </select>
    </label>
    <Switch aria-label="Mute now" :model-value="card.muted" :disabled="locked || busy"
      @update:model-value="save('mute', { muted: $event })" />Mute now
  </div>
  <p v-if="error" role="alert" class="notice">{{ error }}</p>
  <VolumeControl limit :path="`${path}/max-volume`" :value="card.max_volume" />
</template>
