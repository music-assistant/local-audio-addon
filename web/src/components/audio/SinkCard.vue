<script setup lang="ts">
import { ref } from 'vue'
import { request, type CustomSink } from '@/lib/api'
import { useAudioAction } from '@/composables/useAudio'
import Card from '../ui/Card.vue'
import Badge from '../ui/Badge.vue'
import Button from '../ui/Button.vue'
import Dialog from '../ui/Dialog.vue'
import TestTone from './TestTone.vue'
import VolumeControl from './VolumeControl.vue'

const props = defineProps<{ sink: CustomSink }>()
const path = `sinks/${encodeURIComponent(props.sink.name)}`
const confirm = ref(false)
const { locked, busy, error, run } = useAudioAction(true)
async function remove() {
  if (await run(() => request(path, undefined, 'DELETE'))) confirm.value = false
}
</script>

<template>
  <Card :title="sink.description || sink.name">
    <div class="row flex-wrap">
      <code>{{ sink.name }}</code>
      <Badge class="capitalize">{{ sink.type }}</Badge>
      <Badge :label="sink.loaded ? 'Connected' : 'Disconnected'">{{ sink.loaded ? 'Loaded' : 'Unloaded' }}</Badge>
      <Badge v-if="sink.type === 'remap'">remix={{ sink.remix ? 'yes' : 'no' }}</Badge>
    </div>
    <p v-if="sink.type === 'remap'">Master: {{ sink.master_sink }} ({{ sink.master_channel_map?.join(', ') }})</p>
    <p v-else>Slaves: {{ sink.slaves?.join(', ') }}</p>
    <VolumeControl :path="`${path}/volume`" :value="sink.live_volume ?? sink.volume" />
    <TestTone v-if="sink.type === 'remap'" advanced :channels="sink.channel_map" :path="path" />
    <div class="row">
      <Button variant="outline" :disabled="locked || busy" @click="run(() => request(`${path}/reload`, {}))">Reload</Button>
      <Dialog v-model:open="confirm" title="Delete custom sink?">
        <template #trigger><Button variant="ghost" :disabled="locked || busy" @click="error = ''">Delete</Button></template>
        <p class="mb-4">Remove <code>{{ sink.name }}</code> and its saved routing?</p>
        <p v-if="error" role="alert" class="notice">{{ error }}</p>
        <Button :disabled="locked || busy" @click="remove">Confirm delete</Button>
        <Button variant="ghost" @click="confirm = false">Cancel</Button>
      </Dialog>
    </div>
    <p v-if="error && !confirm" role="alert" class="notice">{{ error }}</p>
  </Card>
</template>
