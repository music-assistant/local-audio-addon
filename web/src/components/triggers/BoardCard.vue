<script setup lang="ts">
import { ref } from 'vue'
import { Cable, ChevronDown, RefreshCw, Trash2 } from '@lucide/vue'
import type { CustomSink, TriggerBoard, TriggerMutation } from '@/lib/api'
import Badge from '../ui/Badge.vue'
import Button from '../ui/Button.vue'
import Card from '../ui/Card.vue'
import Dialog from '../ui/Dialog.vue'
import Input from '../ui/Input.vue'
import ChannelRow from './ChannelRow.vue'

const props = defineProps<{
  board: TriggerBoard, sinks: CustomSink[], disabled: boolean, enabled: boolean, mutate: TriggerMutation
}>()
const path = `boards/${encodeURIComponent(props.board.id)}`
const confirm = ref(false)
const behaviors = { AllOff: 'All off', AllOn: 'All on', NoChange: 'No change' }

function settings() {
  const { name, startup_behavior, shutdown_behavior, channels, type } = props.board
  return {
    name, startup_behavior, shutdown_behavior,
    channels: channels.map(c => ({
      custom_sink_names: [...c.custom_sink_names],
      on_delay_seconds: c.on_delay_seconds,
      off_delay_seconds: c.off_delay_seconds,
      ...(type === 'virtual' ? { webhook_on_url: c.webhook_on_url, webhook_off_url: c.webhook_off_url } : {}),
    })),
  }
}
const draft = ref(settings())
async function save() {
  if (await props.mutate(path, draft.value, 'PUT')) draft.value = settings()
}
</script>

<template>
  <Card>
    <details class="group">
      <summary class="row flex-wrap">
        <span class="icon"><Cable /></span>
        <div class="mr-auto">
          <h2>{{ board.name }}</h2>
          <code>{{ board.id }}</code> · {{ board.channel_count }} channels
        </div>
        <Badge :label="board.connected ? 'Connected' : 'Disconnected'" />
        <ChevronDown class="group-open:rotate-180" />
      </summary>
      <form class="mt-4 space-y-4" @submit.prevent="save">
        <div class="row flex-wrap">
          <p class="mr-auto text-muted-foreground">
            <span class="uppercase">{{ board.type }}</span>
            <span v-if="board.is_port_based"> · ID tied to USB port</span>
          </p>
          <Button variant="outline" :disabled="disabled || !enabled" @click="mutate(`${path}/reconnect`, {})"><RefreshCw />Reconnect</Button>
          <Button variant="ghost" :disabled="disabled" @click="confirm = true"><Trash2 />Delete</Button>
        </div>
        <div class="grid gap-3 sm:grid-cols-3">
          <label>Board name
            <Input v-model="draft.name" required maxlength="128" class="w-full" :disabled="disabled" />
          </label>
          <label>On startup
            <select v-model="draft.startup_behavior" class="field" :disabled="disabled">
              <option v-for="(label, value) in behaviors" :key="value" :value="value">{{ label }}</option>
            </select>
          </label>
          <label>On shutdown
            <select v-model="draft.shutdown_behavior" class="field" :disabled="disabled">
              <option v-for="(label, value) in behaviors" :key="value" :value="value">{{ label }}</option>
            </select>
          </label>
        </div>
        <ChannelRow v-for="(channel, i) in board.channels" :key="i" v-model="draft.channels[i]"
          :channel="channel" :number="i + 1" :virtual="board.type === 'virtual'" :sinks="sinks"
          :disabled="disabled" :offline="!enabled || !board.connected" :path="`${path}/${i + 1}`" :mutate="mutate" />
        <div class="row">
          <Button type="submit" :disabled="disabled || !draft.name.trim()">Save board</Button>
          <Button variant="ghost" :disabled="disabled" @click="draft = settings()">Discard changes</Button>
        </div>
      </form>
    </details>
    <Dialog v-model:open="confirm" title="Delete trigger board?">
      <p class="mb-4">Remove {{ board.name }} and its channel settings?</p>
      <Button :disabled="disabled" @click="confirm = false; mutate(path, undefined, 'DELETE')">Confirm delete</Button>
      <Button variant="ghost" @click="confirm = false">Cancel</Button>
    </Dialog>
  </Card>
</template>
