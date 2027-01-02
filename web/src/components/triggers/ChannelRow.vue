<script setup lang="ts">
import { computed } from 'vue'
import { Clock, Power } from '@lucide/vue'
import type { CustomSink, TriggerLiveChannel, TriggerMutation, TriggerSettings } from '@/lib/api'
import Badge from '../ui/Badge.vue'
import Button from '../ui/Button.vue'
import Switch from '../ui/Switch.vue'

const props = defineProps<{
  channel: TriggerLiveChannel, number: number, virtual: boolean, sinks: CustomSink[],
  disabled: boolean, offline: boolean, path: string, mutate: TriggerMutation
}>()
const settings = defineModel<TriggerSettings>({ required: true })
const names = computed(() => new Set([...props.sinks.map(s => s.name), ...settings.value.custom_sink_names]))
</script>

<template>
  <section class="space-y-3 border-t border-subtle pt-4">
    <div class="row flex-wrap">
      <h3>Channel {{ number }}</h3>
      <Badge :label="channel.power ? 'Connected' : undefined"><Power class="size-4" />{{ channel.power ? 'On' : 'Off' }}</Badge>
      <span v-if="channel.scheduled_off_time != null" class="row text-muted-foreground">
        <Clock class="size-4" />Off at {{ new Date(channel.scheduled_off_time * 1000).toLocaleTimeString() }}
      </span>
      <label class="row ml-auto" title="Keep this channel on until released">
        <Switch :aria-label="`Override channel ${number}`" :disabled="disabled || offline" :model-value="channel.override"
          @update:model-value="enabled => mutate(`${path}/override`, { enabled }, 'PUT')" />
        Override
      </label>
      <Button variant="outline" :disabled="disabled || offline || channel.override"
        @click="mutate(`${path}/test`, { on: !channel.power })">Test {{ channel.power ? 'off' : 'on' }}</Button>
    </div>
    <div class="grid gap-3 md:grid-cols-[1fr_9rem_9rem]">
      <fieldset class="min-w-0">
        <legend>Custom sinks</legend>
        <div class="mt-1 flex flex-wrap gap-2">
          <label v-for="name in names" :key="name"
            class="row gap-2 rounded-full border px-3 py-1 has-checked:border-primary has-checked:bg-soft">
            <input v-model="settings.custom_sink_names" type="checkbox" :value="name" :disabled="disabled">
            {{ name }}
          </label>
          <span v-if="!names.size" class="text-muted-foreground">No custom sinks configured.</span>
        </div>
      </fieldset>
      <label>On delay (s)
        <input v-model.number="settings.on_delay_seconds" type="number" class="field" required
          min="0" max="3600" step="0.1" :disabled="disabled">
      </label>
      <label>Off delay (s)
        <input v-model.number="settings.off_delay_seconds" type="number" class="field" required
          min="0" max="3600" step="1" :disabled="disabled">
      </label>
    </div>
    <div v-if="virtual" class="grid gap-3 sm:grid-cols-2">
      <label>On webhook URL
        <input v-model.trim="settings.webhook_on_url" class="field" type="url" pattern="https?://.+" autocomplete="off"
          placeholder="https://… (optional)" :disabled="disabled">
      </label>
      <label>Off webhook URL
        <input v-model.trim="settings.webhook_off_url" class="field" type="url" pattern="https?://.+" autocomplete="off"
          placeholder="https://… (optional)" :disabled="disabled">
      </label>
    </div>
  </section>
</template>
