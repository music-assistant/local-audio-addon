<script setup lang="ts">
import { computed, ref } from 'vue'
import { ApiError, readOnlyNotice, request } from '@/lib/api'
import { useManager } from '@/composables/useManagerStream'
import { useAudioAction, useSinks } from '@/composables/useAudio'
import { useHardware } from '@/composables/useHardware'
import HardwareList from '../audio/HardwareList.vue'
import SinkSection from '../audio/SinkSection.vue'
import Dialog from '../ui/Dialog.vue'
import Button from '../ui/Button.vue'
import PlayerBuilder from './PlayerBuilder.vue'

const steps = ['Welcome', 'Detect & test sound cards', 'Profiles & limits', 'Split or combine sinks', 'Create players', 'Review & finish']
const step = ref(1)
const { wizardOpen, status, players } = useManager()
const { cards, devices, loading, error, refresh } = useHardware(true)
const { data, error: sinkError } = useSinks()
const { locked, busy, error: promoteError, run } = useAudioAction()
const creating = ref(false)
const pending = ref(false)
const created = ref<string[]>([])
const names = computed(() => [...new Set([...players.value.map(p => p.name || p.id), ...created.value])])

function promote() {
  return run(async () => {
    try {
      await request('mode/promote', {})
      if (status.value) status.value = { ...status.value, mode: 'advanced' }
    } catch (e) {
      if (e instanceof ApiError && [404, 405, 409].includes(e.status)) {
        throw new Error('Promotion unavailable. Check manager support for Advanced Mode.')
      }
      throw e
    }
  })
}
</script>

<template>
  <Dialog v-model:open="wizardOpen" :prevent-close="creating" :title="`Step ${step} of 6: ${steps[step - 1]}`">
    <div class="space-y-4">
      <p v-if="status?.read_only" class="notice">{{ readOnlyNotice }}</p>
      <template v-if="step === 1">
        <p>Check your outputs, configure routing and create players. Changes are saved as you go.</p>
        <p v-if="status?.mode === 'advanced'">Advanced Mode is active.</p>
        <template v-else>
          <p>Basic Mode pairings in <code>/data/state</code> are preserved when you promote. Advanced Mode enables custom sinks and multiple players.</p>
          <Button :disabled="locked || busy" @click="promote">Promote to Advanced Mode</Button>
          <p v-if="promoteError" role="alert" class="notice">{{ promoteError }}</p>
        </template>
      </template>
      <p v-if="step > 1 && (error || sinkError)" role="alert" class="notice">
        {{ error || sinkError }} <Button variant="outline" @click="refresh">Retry</Button>
      </p>
      <template v-if="step === 2 || step === 3">
        <p v-if="loading">Detecting hardware...</p>
        <HardwareList v-else expanded :cards="cards" :devices="devices" :test-only="step === 2" />
      </template>
      <SinkSection v-if="step === 4 && !sinkError" guided :data="data" :devices="devices" @promote="step = 1" />
      <PlayerBuilder v-show="step === 5" :devices="devices" @created="created.push($event)"
        @busy="creating = $event" @pending="pending = $event" @promote="step = 1" />
      <p v-if="step === 5 && pending && !creating" role="status">Create or remove the remaining players before continuing.</p>
      <p v-if="step === 5 && created.length" role="status">Created: {{ created.join(', ') }}</p>
      <div v-if="step === 6" class="space-y-2 wrap-anywhere">
        <h3>Sound cards ({{ cards.length }})</h3>
        <p v-for="card in cards" :key="card.key">{{ card.display_name }}: {{ card.active_profile }}, max {{ card.max_volume }}%</p>
        <h3>Custom sinks ({{ data.sinks.length }})</h3>
        <p v-for="sink in data.sinks" :key="sink.name">{{ sink.name }} ({{ sink.type }})</p>
        <h3>Players ({{ names.length }})</h3>
        <p>{{ names.join(', ') }}</p>
      </div>
      <div class="row justify-between border-t pt-4">
        <Button variant="outline" :disabled="step === 1 || creating" @click="step--">Back</Button>
        <Button v-if="step < 6" :disabled="busy || creating || (step === 5 && pending)" @click="step++">Next</Button>
        <Button v-else @click="wizardOpen = false">Finish</Button>
      </div>
    </div>
  </Dialog>
</template>
