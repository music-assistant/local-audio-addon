import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { nextTick, ref, type Component } from 'vue'
import { managerKey } from './composables/useManagerStream'
import { apiUrl, type MqttStatus, type Player } from './lib/api'
import LogsView from './views/LogsView.vue'
import PlayersView from './views/PlayersView.vue'
import SettingsView from './views/SettingsView.vue'

const settings = { buffer_ms: 500, reset_sinks: false, base_player_port: 8928, base_source_port: 8950 }
const mqtt = {
  enabled: false, host: 'broker', port: 1883, username: 'user', password_set: true,
  use_tls: false, discovery_prefix: 'homeassistant', base_topic: 'audio',
}
const player = { id: 'desk', name: 'Desk', running: true, connected: true, streaming: false }
const log = { timestamp: '12:00', level: 'info', category: 'http', source: 'manager', message: 'Listening' }

let socket: Socket
class Socket {
  constructor() { socket = this }
  onmessage?: (event: { data: string }) => void
  sendFrame(frame: unknown) { this.onmessage?.({ data: JSON.stringify(frame) }) }
  close() {}
}
let source: Stream
class Stream extends EventTarget {
  constructor(public url: URL) { super(); source = this }
  close = vi.fn()
  send(type: string, data: object) {
    this.dispatchEvent(new MessageEvent(type, { data: JSON.stringify(data) }))
  }
}

enableAutoUnmount(afterEach)
beforeEach(() => {
  vi.stubGlobal('WebSocket', Socket)
  vi.stubGlobal('EventSource', Stream)
  const responses: Record<string, unknown> = {
    logs: [log], settings, mqtt, 'mqtt/status': { status: 'disabled' }, devices: [],
    'players/desk/stats': {
      ...player, codec: 'flac', bit_depth: 24, sample_rate: 48000, channels: 2, buffer_ms: 120,
      output_delay_ms: 0, client_id: 'desk-client', server_id: 'home', trust: 'paired', paired_servers: 1,
    },
  }
  vi.stubGlobal('fetch', vi.fn(async (url: URL, init?: RequestInit) => {
    const path = url.pathname.split('/api/')[1]
    if (!init) return Response.json(responses[path])
    if (path === 'settings') return Response.json(JSON.parse(String(init.body)))
    if (path === 'mqtt') {
      responses['mqtt/status'] = { status: 'connecting' }
      return Response.json({ ...mqtt, enabled: true })
    }
    return Response.json({})
  }))
})
afterEach(() => {
  vi.restoreAllMocks()
  vi.unstubAllGlobals()
})

async function render(component: Component, read_only = false, players = ref<Player[]>([player])) {
  const manager = {
    status: ref({ mode: 'advanced', read_only, players_count: 2 }), hardwareRevision: ref(0),
    players, previews: ref(new Map()),
  }
  const wrapper = mount(component, { attachTo: document.body, global: { provide: { [managerKey]: manager } } })
  await flushPromises()
  return wrapper
}
function button(label: string) {
  const match = Array.from(document.querySelectorAll('button')).find(b => b.textContent?.trim() === label)
  if (!match) throw new Error(`Missing button: ${label}`)
  return match
}
async function click(label: string) {
  button(label).click()
  await flushPromises()
}
function sent(path: string, body: object, method = 'PUT') {
  const call = vi.mocked(fetch).mock.calls.filter(([url, init]) =>
    String(url) === apiUrl(path).href && init?.method === method).at(-1)
  expect(JSON.parse(String(call?.[1]?.body))).toEqual(body)
}

it('filters live logs by level and manager category, scrolls and clears without restoring history', async () => {
  const wrapper = await render(LogsView)
  const output = wrapper.get('pre').element
  vi.spyOn(output, 'scrollHeight', 'get').mockReturnValue(120)
  socket.sendFrame([log])
  socket.sendFrame({ ...log, level: 'warn', category: 'sdk', message: 'Delayed' })
  await nextTick()
  expect(output.scrollTop).toBe(120)
  await wrapper.get('[aria-label="Auto-scroll"]').trigger('click')
  output.scrollTop = 0
  await click('warn')
  expect(output.textContent).toContain('Delayed')
  expect(output.textContent).not.toContain('Listening')
  await click('API')
  expect(output.textContent).toContain('No matching')
  await click('All levels')
  expect(output.textContent).toContain('Listening')
  expect(output.scrollTop).toBe(0)
  expect(wrapper.get('a[download]').attributes('href')).toBe(apiUrl('logs/download').href)
  await click('Clear')
  expect(fetch).toHaveBeenCalledWith(apiUrl('logs'), expect.objectContaining({ method: 'DELETE' }))
  socket.sendFrame({ ...log, message: 'Restarted' })
  await nextTick()
  expect(output.textContent).toContain('Restarted')
  expect(output.textContent).not.toContain('Listening')
})

it('ignores pre-clear history and socket snapshots arriving late', async () => {
  let resolve!: (value: Response) => void
  vi.mocked(fetch).mockReturnValueOnce(new Promise(done => { resolve = done }))
  const wrapper = await render(LogsView)
  await click('Clear')
  resolve(Response.json([log]))
  socket.sendFrame([log])
  await flushPromises()
  expect(wrapper.get('pre').text()).toContain('No matching')
})

it.each([LogsView, SettingsView])('disables diagnostics in read-only mode', async component => {
  await render(component, true)
  if (component === LogsView) expect(button('Clear').disabled).toBe(true)
  expect(button('Export diagnostics').disabled).toBe(true)
})

it('shows ten SSE phases, then downloads the matching redacted snapshot', async () => {
  await render(LogsView)
  await click('Export diagnostics')
  expect(source.url.href).toBe(apiUrl('diagnostics/stream').href)
  const dialog = document.querySelector('[role=dialog]')!
  expect(dialog.textContent).toContain('IPv4 addresses and credentials are redacted')
  for (let phase = 1; phase <= 10; phase++) {
    source.send('progress', { phase, name: `Stage ${phase}` })
    await nextTick()
    expect(dialog.textContent).toContain(`${phase} / 10`)
  }
  expect(dialog.querySelector('a')).toBeNull()
  source.send('complete', { id: 'a+b/c' })
  await nextTick()
  expect(source.close).toHaveBeenCalled()
  expect(dialog.querySelector('a')?.href).toBe(apiUrl('diagnostics/download?id=a%2Bb%2Fc').href)
})

it('rejects early completion without offering an incomplete download', async () => {
  await render(SettingsView)
  await click('Export diagnostics')
  source.send('complete', {})
  await nextTick()
  const dialog = document.querySelector('[role=dialog]')!
  expect(dialog.textContent).toContain('Collection failed')
  expect(dialog.querySelector('a')).toBeNull()
})

it('closes an incomplete diagnostics stream when leaving Settings', async () => {
  const wrapper = await render(SettingsView)
  await click('Export diagnostics')
  wrapper.unmount()
  expect(source.close).toHaveBeenCalled()
})

it('fetches player stats only on demand and explains unavailable sync data', async () => {
  await render(PlayersView, true)
  expect(fetch).not.toHaveBeenCalledWith(apiUrl('players/desk/stats'), undefined)
  await click('Stats for Nerds')
  expect(fetch).toHaveBeenCalledWith(apiUrl('players/desk/stats'), undefined)
  const dialog = document.querySelector('[role=dialog]')!
  for (const text of ['FLAC', '48 kHz', '24-bit', '2 ch', '120 ms', '0 ms', 'desk-client', 'home',
    'Connected', 'paired', 'requires sendspin-cli update']) expect(dialog.textContent).toContain(text)
})

it('updates open stats from live snapshots and ignores a late initial response', async () => {
  const players = ref<Player[]>([player])
  await render(PlayersView, true, players)
  let resolve!: (response: Response) => void
  vi.mocked(fetch).mockReturnValueOnce(new Promise(done => { resolve = done }))
  await click('Stats for Nerds')
  const dialog = document.querySelector('[role=dialog]')!
  players.value = [{ ...player, streaming: true, codec: 'opus', sample_rate: 44100, buffer_ms: 350 }]
  await nextTick()
  resolve(Response.json({ ...player, codec: 'flac' }))
  await flushPromises()
  expect(dialog.textContent).toContain('OPUS / 44.1 kHz')
  expect(dialog.textContent).toContain('350 ms')
  expect(dialog.textContent).toContain('Playing')
  players.value = [{ ...player, running: false, connected: false }]
  await nextTick()
  expect(dialog.textContent).toContain('Disconnected')
  expect(dialog.textContent).toContain('Stopped')
  expect(dialog.textContent).toContain('No active format')
  expect(dialog.textContent).not.toContain('OPUS')
})

it('estimates Pi 4 RAM live, validates ports and saves the global buffer and sink reset', async () => {
  const wrapper = await render(SettingsView)
  expect(wrapper.text()).toContain('375.0 KiB')
  await wrapper.get('[role=slider]').trigger('keydown', { key: 'Home' })
  expect(wrapper.text()).toContain('10 ms')
  expect(wrapper.text()).toContain('7.5 KiB')
  await wrapper.get('[role=slider]').trigger('keydown', { key: 'End' })
  expect(wrapper.text()).toContain('1500.0 KiB')
  await wrapper.get('[aria-label="Sink Reset"]').trigger('click')
  const port = wrapper.get('input[type=number]')
  await port.setValue('8950')
  await click('Save settings')
  expect(wrapper.text()).toContain('ports must be different')
  await port.setValue('8990')
  await click('Save settings')
  sent('settings', { ...settings, buffer_ms: 2000, reset_sinks: true, base_player_port: 8990 })
  await wrapper.get('[aria-label="Override global buffer"]').trigger('click')
  expect(wrapper.text()).toContain('sendspin-cli default')
  await click('Save settings')
  sent('settings', { ...settings, buffer_ms: null, reset_sinks: true, base_player_port: 8990 })
})

it('updates the MQTT badge from manager snapshots and clears resolved errors', async () => {
  const status = ref<{ mqtt?: MqttStatus }>({})
  const wrapper = mount(SettingsView, { global: { provide: { [managerKey]: { status } } } })
  await flushPromises()
  const badge = wrapper.get('[role=status]')
  expect(badge.text()).toBe('Disabled')
  status.value = { mqtt: { status: 'error', broker: 'broker:1883', error: 'Connection refused' } }
  await nextTick()
  expect(badge.text()).toContain('Error')
  expect(badge.text()).toContain('broker:1883')
  expect(badge.text()).toContain('Connection refused')
  status.value = { mqtt: { status: 'connected' } }
  await nextTick()
  expect(badge.text()).toBe('Connected')
})

it('preserves stored MQTT credentials unless replaced and updates status', async () => {
  const wrapper = await render(SettingsView)
  const password = wrapper.get('input[type=password]')
  expect(password.attributes('placeholder')).toContain('Leave blank')
  await wrapper.get('[aria-label="Enable MQTT"]').trigger('click')
  await click('Save MQTT')
  const { password_set, ...fields } = mqtt
  sent('mqtt', { ...fields, enabled: true })
  expect(wrapper.text()).toContain('Connecting')
  await password.setValue('replacement')
  await click('Save MQTT')
  sent('mqtt', { ...fields, enabled: true, password: 'replacement' })
  expect((password.element as HTMLInputElement).value).toBe('')
})

it.each([true, false])('confirms Basic Mode reset with archive=%s', async archive => {
  await render(SettingsView)
  await click('Reset to Basic Mode')
  expect(vi.mocked(fetch).mock.calls.every(([, init]) => !init)).toBe(true)
  if (!archive) document.querySelectorAll<HTMLInputElement>('input[type=radio]')[1].click()
  await click('Confirm reset')
  sent('mode/reset', { archive }, 'POST')
  expect(button('Reset to Basic Mode').disabled).toBe(true)
})

it('blocks settings and MQTT changes even on direct form submission in read-only mode', async () => {
  const wrapper = await render(SettingsView, true)
  for (const label of ['Save settings', 'Save MQTT', 'Reset to Basic Mode']) expect(button(label).disabled).toBe(true)
  for (const field of wrapper.findAll('input, [role=switch]')) expect(field.attributes('disabled')).toBeDefined()
  await wrapper.get('[role=slider]').trigger('keydown', { key: 'End' })
  expect(wrapper.text()).toContain('375.0 KiB')
  for (const form of wrapper.findAll('form')) await form.trigger('submit')
  expect(vi.mocked(fetch).mock.calls.every(([, init]) => !init)).toBe(true)
})
