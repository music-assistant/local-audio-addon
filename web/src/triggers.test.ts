import { afterEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { ref } from 'vue'
import { managerKey } from './composables/useManagerStream'
import { apiUrl, type TriggerBoard, type TriggerState, type TriggerLiveChannel } from './lib/api'
import TriggersView from './views/TriggersView.vue'

const board: TriggerBoard = {
  id: 'VIRTUAL:00000001', type: 'virtual', name: 'Studio', channel_count: 1,
  connected: true, is_port_based: false, startup_behavior: 'AllOff', shutdown_behavior: 'NoChange',
  channels: [{
    custom_sink_names: ['left'], on_delay_seconds: 0, off_delay_seconds: 60,
    webhook_on_url: 'https://example.org/on', webhook_off_url: '',
    power: false, scheduled_off_time: null, override: false,
  }],
}
const gpio = { id: 'GPIO:00000002', type: 'gpio', name: 'Header', channel_count: 0, is_port_based: false }

enableAutoUnmount(afterEach)
afterEach(() => vi.unstubAllGlobals())

async function render(read_only = false, mode = 'advanced', triggers_ready = true) {
  vi.stubGlobal('fetch', vi.fn(async (url: URL) => {
    if (url.pathname.endsWith('/sinks')) return Response.json({ sinks: [{ name: 'left' }, { name: 'right' }] })
    if (url.pathname.endsWith('/discover')) return Response.json([gpio])
    return Response.json({ enabled: true, boards: [board] })
  }))
  const status = ref<{ mode: string, read_only: boolean, triggers_ready: boolean, trigger_error?: string, triggers?: TriggerState<TriggerLiveChannel> }>(
    { mode, read_only, triggers_ready },
  )
  const wrapper = mount(TriggersView, {
    attachTo: document.body, global: { provide: { [managerKey]: { status, hardwareRevision: ref(0) } } },
  })
  await flushPromises()
  return { wrapper, status }
}

it('loads saved boards only after trigger startup completes', async () => {
  const { wrapper, status } = await render(false, 'advanced', false)
  expect(wrapper.text()).toContain('Loading triggers')
  status.value.triggers_ready = true
  await flushPromises()
  expect(wrapper.text()).toContain('Studio')
})

it('shows trigger configuration failures instead of waiting for readiness forever', async () => {
  const { wrapper, status } = await render(false, 'advanced', false)
  status.value.trigger_error = 'Cannot load triggers.yaml'
  await flushPromises()
  expect(wrapper.get('[role=alert]').text()).toBe(status.value.trigger_error)
  expect(wrapper.text()).not.toContain('Loading triggers')
})

function button(text: string) {
  const match = Array.from(document.querySelectorAll('button')).find(b => b.textContent?.trim() === text)
  if (!match) throw new Error(`Missing button: ${text}`)
  return match
}
async function click(text: string) {
  button(text).click()
  await flushPromises()
}
function sent(path: string, body: object, method = 'POST') {
  const [url, init] = vi.mocked(fetch).mock.calls.at(-1)!
  expect(url).toEqual(apiUrl(`triggers/${path}`))
  expect(init?.method).toBe(method)
  expect(JSON.parse(String(init?.body))).toEqual(body)
}

it('keeps the board draft and private URLs across live updates, saving only settings', async () => {
  const { wrapper, status } = await render()
  await wrapper.get('summary').trigger('click')
  await wrapper.get('input[value=right]').setValue(true)
  await wrapper.get('input[type=number]').setValue('0.2')
  await wrapper.get('select').setValue('AllOn')
  status.value.triggers = { enabled: true, boards: [{
    ...board, channels: [{ power: true, scheduled_off_time: 100, override: false }],
  }] }
  await flushPromises()
  expect(wrapper.text()).toContain(`Off at ${new Date(100000).toLocaleTimeString()}`)
  expect(button('Test off').disabled).toBe(false)
  await click('Save board')
  sent('boards/VIRTUAL%3A00000001', {
    name: 'Studio', startup_behavior: 'AllOn', shutdown_behavior: 'NoChange',
    channels: [{
      custom_sink_names: ['left', 'right'], on_delay_seconds: 0.2, off_delay_seconds: 60,
      webhook_on_url: 'https://example.org/on', webhook_off_url: '',
    }],
  }, 'PUT')
})

it('uses one-based channel controls and displays errors without changing switch state', async () => {
  const { wrapper } = await render()
  await click('Test on')
  sent('boards/VIRTUAL%3A00000001/1/test', { on: true })
  await wrapper.get('[aria-label="Override channel 1"]').trigger('click')
  await flushPromises()
  sent('boards/VIRTUAL%3A00000001/1/override', { enabled: true }, 'PUT')
  vi.mocked(fetch).mockResolvedValueOnce(Response.json({ error: 'Busy' }, { status: 409 }))
  const toggle = wrapper.get('[aria-label="Enable triggers"]')
  await toggle.trigger('click')
  await flushPromises()
  sent('enabled', { enabled: false }, 'PUT')
  expect(toggle.attributes('aria-checked')).toBe('true')
  expect(wrapper.get('[role=alert]').text()).toContain('Busy')
})

it('reports relay failures instead of a PulseAudio outage', async () => {
  const { wrapper } = await render()
  const error = 'The relay board or webhook did not respond'
  vi.mocked(fetch).mockResolvedValueOnce(Response.json({ error }, { status: 503 }))
  await click('Test on')
  expect(wrapper.get('[role=alert]').text()).toContain(error)
  expect(wrapper.text()).not.toContain('PulseAudio')
})

it('validates distinct BCM lines and passes the selected GPIO identity and polarity', async () => {
  await render()
  await click('Discover Hardware')
  await click('Add')
  const lines = document.querySelector<HTMLInputElement>('[aria-label="BCM lines"]')!
  for (const value of ['1,1', '28', '3,', '17,22']) {
    lines.value = value
    lines.dispatchEvent(new Event('input'))
    await flushPromises()
    expect(button('Add board').disabled).toBe(value !== '17,22')
  }
  document.querySelector<HTMLButtonElement>('[aria-label="Active low"]')!.click()
  await click('Add board')
  sent('boards', { type: 'gpio', id: gpio.id, lines: [17, 22], active_low: true, name: gpio.name })
})

it('can add a virtual board without probing hardware', async () => {
  await render()
  await click('Add Board')
  await click('Add board')
  sent('boards', { type: 'virtual', name: 'Virtual board', channel_count: 1 })
  expect(fetch).not.toHaveBeenCalledWith(apiUrl('triggers/discover'), undefined)
})

it('requires explicit confirmation before probing the selected serial port', async () => {
  await render()
  const port = { ...gpio, type: 'ch340', id: 'CH340:00000002', name: 'CH340 /dev/ttyUSB2' }
  vi.mocked(fetch).mockResolvedValueOnce(Response.json([port]))
  await click('Discover Hardware')
  const requests = vi.mocked(fetch).mock.calls.length
  await click('Add')
  expect(document.body.textContent).toContain('9600 baud')
  expect(fetch).toHaveBeenCalledTimes(requests)
  await click('Add board')
  sent('boards', { type: 'ch340', id: port.id, name: port.name })
})

it('locks mutations in standalone mode and hides configuration outside advanced mode', async () => {
  const { wrapper, status } = await render(true)
  expect(wrapper.text()).toContain('Studio')
  for (const element of wrapper.findAll('button, select, input:not([type=hidden])')) {
    expect(element.attributes('disabled')).toBeDefined()
  }
  status.value.mode = 'basic'
  await flushPromises()
  expect(wrapper.find('details').exists()).toBe(false)
  expect(wrapper.text()).toContain('Advanced Mode')
})
