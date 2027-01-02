<script setup lang="ts">
import { computed, ref } from 'vue'
import { Plus, ScanSearch } from '@lucide/vue'
import { request, type TriggerDevice, type TriggerMutation } from '@/lib/api'
import Dialog from '../ui/Dialog.vue'
import Button from '../ui/Button.vue'
import Input from '../ui/Input.vue'
import Switch from '../ui/Switch.vue'

const props = defineProps<{ existing: string[], disabled: boolean, error: string, mutate: TriggerMutation }>()
const emit = defineEmits<{ clearError: [] }>()
const open = ref(false)
const discovering = ref(false)
const loading = ref(false)
const devices = ref<TriggerDevice[]>([])
const discoveryError = ref('')
const device = ref<TriggerDevice>()
const name = ref('')
const count = ref(1)
const pins = ref('')
const activeLow = ref(false)
const lines = computed(() => pins.value.split(',').map(s => s.trim()).map(s => /^\d+$/.test(s) ? Number(s) : NaN))
const valid = computed(() => {
  if (device.value?.type === 'ch340') return true
  if (device.value?.type === 'gpio') {
    const values = lines.value
    return values.length <= 16 && values.every(n => n <= 27) && new Set(values).size === values.length
  }
  if (device.value?.type === 'ftdi') return [4, 8].includes(count.value)
  return Number.isInteger(count.value) && count.value >= 1 && count.value <= 16
})

function configured(item: TriggerDevice) {
  if (item.type !== 'ch340') return props.existing.includes(item.id)
  const hash = item.id.slice(6)
  return props.existing.includes(`LCUS:${hash}`) || props.existing.includes(`MODBUS:${hash}`)
}

async function discover() {
  if (props.disabled || loading.value) return
  emit('clearError')
  open.value = discovering.value = loading.value = true
  discoveryError.value = ''
  try {
    devices.value = await request<TriggerDevice[]>('triggers/discover')
  } catch (e) {
    discoveryError.value = String(e)
  } finally {
    loading.value = false
  }
}

function configure(selected?: TriggerDevice) {
  emit('clearError')
  device.value = selected
  name.value = selected?.name ?? 'Virtual board'
  count.value = selected?.channel_count ?? 1
  pins.value = ''
  activeLow.value = discovering.value = false
  open.value = true
}

async function add() {
  if (props.disabled || !valid.value || !name.value.trim()) return
  const type = device.value?.type ?? 'virtual'
  const config = type === 'gpio' ? { lines: lines.value, active_low: activeLow.value }
    : type === 'ch340' ? {} : { channel_count: count.value }
  const body = { type, id: device.value?.id, name: name.value.trim(), ...config }
  if (await props.mutate('boards', body)) open.value = false
}
</script>

<template>
  <Button variant="outline" :disabled="disabled || loading" @click="discover"><ScanSearch />Discover Hardware</Button>
  <Button :disabled="disabled" @click="configure()"><Plus />Add Board</Button>
  <Dialog v-model:open="open" :title="discovering ? 'Discover Hardware' : 'Add Board'">
    <div v-if="discovering" class="space-y-3">
      <p v-if="loading" class="empty">Looking for USB and GPIO boards…</p>
      <p v-else-if="discoveryError" role="alert" class="notice">{{ discoveryError }}</p>
      <p v-else-if="!devices.length" class="empty">No hardware found.</p>
      <template v-else>
        <div v-for="item in devices" :key="item.id" class="row flex-wrap">
          <div class="mr-auto">
            <h3>{{ item.name }}</h3>
            <code>{{ item.id }}</code>
          </div>
          <Button variant="outline" :disabled="disabled || configured(item)" @click="configure(item)">
            {{ configured(item) ? 'Already added' : 'Add' }}
          </Button>
        </div>
      </template>
      <Button variant="ghost" :disabled="disabled" @click="configure()">Add virtual board</Button>
    </div>
    <form v-else class="space-y-4" @submit.prevent="add">
      <div class="row flex-wrap">
        <strong class="mr-auto uppercase">{{ device?.type ?? 'Virtual' }}</strong>
        <code v-if="device">{{ device.id }}</code>
        <Button variant="outline" :disabled="disabled || loading" @click="discover">Choose USB / GPIO</Button>
      </div>
      <p v-if="device?.is_port_based" class="notice">Keep this board connected to the same USB port. Its ID depends on the port.</p>
      <label class="block">Board name
        <Input v-model="name" class="w-full" aria-label="Board name" required maxlength="128" :disabled="disabled" />
      </label>
      <template v-if="device?.type === 'gpio'">
        <label class="block">BCM lines, in channel order
          <Input v-model="pins" class="w-full" aria-label="BCM lines" placeholder="17, 27, 22" :disabled="disabled" />
        </label>
        <p class="text-muted-foreground">Enter 1–16 distinct numbers from 0 to 27, separated by commas.</p>
        <label class="row"><Switch v-model="activeLow" aria-label="Active low" :disabled="disabled" />Active low</label>
      </template>
      <label v-else-if="device?.type === 'ftdi'" class="block">Channels
        <select v-model="count" class="field" :disabled="disabled">
          <option :value="4">4</option><option :value="8">8</option>
        </select>
      </label>
      <p v-else-if="device?.type === 'ch340'" class="notice">Adding this board will send relay queries to {{ device.name }} at 9600 baud. Only continue if this port is connected to a relay.</p>
      <p v-else-if="device">{{ count }} channels</p>
      <label v-else class="block">Virtual channels
        <input v-model.number="count" class="field" type="number" min="1" max="16" required :disabled="disabled">
      </label>
      <p v-if="error" role="alert" class="notice">{{ error }}</p>
      <Button type="submit" :disabled="disabled || !valid || !name.trim()">Add board</Button>
    </form>
  </Dialog>
</template>
