import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { computed, ref } from 'vue'
import { managerKey } from './composables/useManagerStream'
import { apiUrl } from './lib/api'
import SoundCardsView from './views/SoundCardsView.vue'
import HidButtons from './components/audio/HidButtons.vue'
import SetupWizard from './components/wizard/SetupWizard.vue'
import Slider from './components/ui/Slider.vue'

const card = {
  key: 'usb+1', display_name: 'Desk', bus_type: 'usb', active_profile: 'off',
  profiles: ['off', 'surround'].map(name => ({ name, available: true })),
  boot_muted: 'unset', max_volume: 90, muted: false,
}
const device = {
  key: 'usb+1_sink_main', bus_type: 'usb', description: 'DAC', hidden: false, alias: '',
  sink: { name: 'main', channel_map: ['front-left', 'front-right', 'rear-left', 'rear-right'] },
  capabilities: { rates: [48000], channels: 4, bit_depths: [24], inferred: true },
}
const data = {
  cards: [card], devices: [device, { ...device, key: 'other', bus_type: 'pci', sink: { ...device.sink, name: 'other' } }],
  'hid-status': { enabled: false, connected: false, last_input_path: '', error: '' },
  sinks: { sinks: [], available_pairs: { main: ['fl_fr', 'rl_rr'] } },
}

enableAutoUnmount(afterEach)
beforeEach(() => {
  vi.stubGlobal('fetch', vi.fn(async (url: URL, init?: RequestInit) => {
    const path = url.pathname.split('/').at(-1) as keyof typeof data
    return Response.json(init ? { enforced: false } : data[path])
  }))
})
afterEach(() => {
  vi.useRealTimers()
  vi.unstubAllGlobals()
})

async function render(component = SoundCardsView, mode = 'advanced', read_only = false) {
  const manager = {
    status: ref({ mode, read_only }), hardwareRevision: ref(0),
    players: computed(() => []), wizardOpen: ref(true),
  }
  const wrapper = mount(component, { attachTo: document.body, global: { provide: { [managerKey]: manager } } })
  await flushPromises()
  return { wrapper, manager }
}
function button(label: string) {
  const match = Array.from(document.querySelectorAll('button')).find(b => b.textContent?.trim() === label)
  if (!match) throw new Error(`Missing ${label}: ${document.body.textContent}`)
  return match
}
async function click(label: string) {
  button(label).click()
  await flushPromises()
}
function sent(path: string, body: object, method = 'POST') {
  expect(fetch).toHaveBeenCalledWith(apiUrl(path), expect.objectContaining({ method, body: JSON.stringify(body) }))
}

it('groups multi-output keys under the card and persists profile, boot, alias, visibility and limit', async () => {
  const { wrapper } = await render()
  const accordion = wrapper.get('details')
  await accordion.get('summary').trigger('click')
  for (const text of ['USB', 'Profile off', 'Inferred', '48 kHz']) expect(accordion.text()).toContain(text)
  const [profile, boot] = accordion.findAll('select')
  await profile.setValue('surround')
  await flushPromises()
  sent('cards/usb%2B1/profile', { profile_name: 'surround' }, 'PUT')
  await boot.setValue('muted')
  await flushPromises()
  sent('cards/usb%2B1/boot-mute', { boot_muted: 'muted' }, 'PUT')
  await accordion.get('input').setValue('Studio')
  await click('Save alias')
  sent('devices/usb%2B1_sink_main', { alias: 'Studio' }, 'PUT')
  await accordion.get('[aria-label=Hidden]').trigger('click')
  await flushPromises()
  sent('devices/usb%2B1_sink_main', { hidden: true }, 'PUT')
  vi.useFakeTimers()
  wrapper.getComponent(Slider).vm.$emit('preview', 55)
  await vi.advanceTimersByTimeAsync(150)
  sent('cards/usb%2B1/max-volume', { max_volume: 55 }, 'PUT')
  expect(accordion.text()).toContain('Saved only')
  expect(accordion.text()).toContain('55%')
  await accordion.get('[role=slider]').trigger('keydown', { key: 'ArrowRight' })
  await vi.advanceTimersByTimeAsync(150)
  sent('cards/usb%2B1/max-volume', { max_volume: 56 }, 'PUT')
})

const hidSelector = '[aria-label="Hardware Volume/Mute Buttons"]'

it('controls HID only on USB outputs and refreshes status on hardware changes', async () => {
  const { wrapper, manager } = await render()
  expect(wrapper.findAll(hidSelector)).toHaveLength(1)
  expect(fetch).toHaveBeenCalledWith(apiUrl('devices/usb%2B1_sink_main/hid-status'), undefined)
  const toggle = wrapper.get(hidSelector)
  expect(toggle.attributes('aria-checked')).toBe('false')
  vi.mocked(fetch).mockResolvedValueOnce(Response.json({
    enabled: true, connected: true, last_input_path: '/dev/input/event2',
  }))
  await toggle.trigger('click')
  await flushPromises()
  sent('devices/usb%2B1_sink_main/hid-buttons', { enabled: true }, 'PUT')
  expect(toggle.attributes('aria-checked')).toBe('true')
  expect(wrapper.text()).toContain('Connected')
  expect(wrapper.text()).toContain('/dev/input/event2')
  manager.hardwareRevision.value++
  await flushPromises()
  expect(toggle.attributes('aria-checked')).toBe('false')
})

it('shows HID input errors instead of waiting and clears them on recovery', async () => {
  const { wrapper, manager } = await render()
  const error = 'Cannot open HID input /dev/input/event2: Permission denied (errno 13)'
  vi.mocked(fetch).mockResolvedValueOnce(Response.json({
    enabled: true, connected: false, last_input_path: '', error,
  }))
  await wrapper.get(hidSelector).trigger('click')
  await flushPromises()
  const hid = wrapper.getComponent(HidButtons)
  expect(hid.get('[role=alert]').text()).toContain(error)
  expect(hid.text()).not.toContain('Waiting for Device')
  vi.mocked(fetch).mockImplementation(async url => {
    const path = String(url).split('/').at(-1) as keyof typeof data
    return Response.json(path === 'hid-status'
      ? { enabled: true, connected: true, last_input_path: '/dev/input/event2', error: '' }
      : data[path])
  })
  manager.hardwareRevision.value++
  await flushPromises()
  expect(wrapper.text()).toContain('Connected')
  expect(wrapper.text()).not.toContain(error)
})

it('shows the HID switch without allowing writes in read-only mode', async () => {
  const { wrapper } = await render(SoundCardsView, 'advanced', true)
  const toggle = wrapper.get(hidSelector)
  expect(toggle.attributes('disabled')).toBeDefined()
  await toggle.trigger('click')
  expect(vi.mocked(fetch).mock.calls.every(([, init]) => !init)).toBe(true)
})

it.each([[409, 'already playing'], [503, 'unavailable']] as const)('explains tone error %i inline', async (status, message) => {
  const { wrapper } = await render()
  vi.mocked(fetch).mockResolvedValueOnce(new Response(null, { status }))
  await wrapper.get('[aria-label="Test Tone: rear-left"]').trigger('click')
  await flushPromises()
  sent('devices/usb%2B1_sink_main/test-tone', { channel: 'rear-left' })
  expect(wrapper.get('[role=alert]').text()).toContain(message)
})

it('splits exactly the available pairs and creates a stereo remap', async () => {
  await render()
  await click('Quick stereo split')
  sent('sinks/remap-batch', { master_sink: 'main', pairs: ['fl_fr', 'rl_rr'] })
  await click('Create custom sink')
  await click('Create')
  sent('sinks/remap', { master_sink: 'main', master_channel_map: ['front-left', 'front-right'] })
})

it('requires two distinct slaves for a named combine sink', async () => {
  await render()
  await click('Create custom sink')
  const type = document.querySelector<HTMLSelectElement>('[aria-label="Sink type"]')!
  type.value = 'combine'
  type.dispatchEvent(new Event('change'))
  const name = document.querySelector<HTMLInputElement>('[aria-label="Sink name"]')!
  name.value = 'group'
  name.dispatchEvent(new Event('input'))
  await flushPromises()
  const boxes = document.querySelectorAll<HTMLInputElement>('fieldset input')
  boxes[0].click()
  await flushPromises()
  expect(button('Create').disabled).toBe(true)
  boxes[1].click()
  await flushPromises()
  await click('Create')
  sent('sinks/combine', { name: 'group', slaves: ['main', 'other'] })
})

it('previews legacy status and imports only eligible entries', async () => {
  await render()
  vi.mocked(fetch).mockResolvedValueOnce(Response.json({ sinks: [
    { name: 'new', importable: true }, { name: 'old', importable: true, already_present: true },
    { name: 'invalid', importable: false, unsupported_option: 'latency' },
  ] }))
  await click('Import default.pa')
  for (const text of ['Already present', 'Unsupported option: latency', 'Importable']) expect(document.body.textContent).toContain(text)
  await click('Apply')
  sent('sinks/import', { names: ['new'] })
})

it('explains a missing legacy mount without allowing import', async () => {
  await render()
  vi.mocked(fetch).mockResolvedValueOnce(new Response(null, { status: 404 }))
  await click('Import default.pa')
  expect(document.body.textContent).toContain('Mount the legacy file')
  expect(button('Apply').disabled).toBe(true)
})

it('allows read-only navigation through all six steps without writes', async () => {
  const { manager } = await render(SetupWizard, 'basic', true)
  expect(button('Promote to Advanced Mode').disabled).toBe(true)
  await click('Next')
  expect(button('Test Tone').disabled).toBe(true)
  await click('Next')
  expect(document.querySelector('select')?.disabled).toBe(true)
  await click('Next')
  expect(button('Quick stereo split').disabled).toBe(true)
  await click('Next')
  expect(button('Add player').disabled).toBe(true)
  await click('Back')
  expect(document.body.textContent).toContain('Step 4 of 6')
  await click('Next')
  await click('Next')
  expect(document.body.textContent).toContain('Desk: off')
  await click('Finish')
  expect(manager.wizardOpen.value).toBe(false)
  expect(vi.mocked(fetch).mock.calls.every(([, init]) => !init)).toBe(true)
})

it('coalesces sink volume writes and waits for confirmation before deleting', async () => {
  const { wrapper, manager } = await render()
  let live_volume: number | null = null
  vi.mocked(fetch).mockImplementation(async (url, init) => {
    if (init) return Response.json({})
    if (String(url).endsWith('/sinks')) return Response.json({
      sinks: [{ type: 'combine', name: 'rooms', slaves: ['main', 'other'], loaded: true, volume: 80, live_volume }],
      available_pairs: {},
    })
    return Response.json(String(url).endsWith('/devices') ? data.devices : [])
  })
  manager.hardwareRevision.value++
  await flushPromises()
  vi.useFakeTimers()
  const slider = wrapper.getComponent(Slider)
  expect(slider.props('value')).toBe(80)
  slider.vm.$emit('preview', 32)
  slider.vm.$emit('preview', 45)
  await vi.advanceTimersByTimeAsync(150)
  sent('sinks/rooms/volume', { volume: 45 }, 'PUT')
  expect(vi.mocked(fetch).mock.calls.filter(([, init]) => init?.method === 'PUT')).toHaveLength(1)
  vi.useRealTimers()
  expect(slider.props('value')).toBe(45)
  live_volume = 0
  manager.hardwareRevision.value++
  await flushPromises()
  expect(slider.props('value')).toBe(0)
  await click('Delete')
  expect(vi.mocked(fetch).mock.calls.some(([, init]) => init?.method === 'DELETE')).toBe(false)
  await click('Confirm delete')
  expect(fetch).toHaveBeenCalledWith(apiUrl('sinks/rooms'), expect.objectContaining({ method: 'DELETE' }))
})

it('promotes without losing the wizard and retries only unfinished player rows', async () => {
  await render(SetupWizard, 'basic')
  await click('Promote to Advanced Mode')
  sent('mode/promote', {})
  for (let i = 0; i < 4; i++) await click('Next')
  for (const room of ['Desk', 'Den']) {
    await click('Add player')
    const input = Array.from(document.querySelectorAll<HTMLInputElement>('[aria-label="Player name"]')).at(-1)!
    input.value = room
    input.dispatchEvent(new Event('input'))
    await flushPromises()
  }
  vi.mocked(fetch).mockResolvedValueOnce(Response.json({})).mockResolvedValueOnce(new Response(null, { status: 409 }))
  await click('Create players')
  expect(document.body.textContent).toContain('Player creation unavailable')
  expect(button('Next').disabled).toBe(true)
  await click('Create players')
  const batch = vi.mocked(fetch).mock.calls.filter(([url]) => String(url).endsWith('/players'))
    .map(([, init]) => JSON.parse(String(init?.body)))
  expect(batch.map(row => row.name)).toEqual(['Desk', 'Den', 'Den'])
  expect(batch[0]).toEqual({ name: 'Desk', device: 'main', autostart: true, auto_resume: false })
  await click('Next')
  expect(document.body.textContent).toContain('Desk, Den')
})

it('keeps the wizard open during creation and requires removal of an unfinished row to skip', async () => {
  const { manager } = await render(SetupWizard)
  for (let i = 0; i < 4; i++) await click('Next')
  await click('Add player')
  expect(button('Next').disabled).toBe(true)
  const input = document.querySelector<HTMLInputElement>('[aria-label="Player name"]')!
  input.value = 'Desk'
  input.dispatchEvent(new Event('input'))
  await flushPromises()
  let finish!: (response: Response) => void
  vi.mocked(fetch).mockReturnValueOnce(new Promise(resolve => { finish = resolve }))
  await click('Create players')
  const close = document.querySelector<HTMLButtonElement>('[aria-label="Close"]')!
  expect(close.disabled).toBe(true)
  close.click()
  document.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }))
  document.body.dispatchEvent(new PointerEvent('pointerdown', { bubbles: true }))
  await flushPromises()
  expect(manager.wizardOpen.value).toBe(true)
  finish(new Response(null, { status: 404 }))
  await flushPromises()
  expect(close.disabled).toBe(false)
  expect(input.value).toBe('Desk')
  expect(button('Next').disabled).toBe(true)
  await click('Remove')
  await click('Next')
  expect(document.body.textContent).toContain('Step 6 of 6')
  close.click()
  await flushPromises()
  expect(manager.wizardOpen.value).toBe(false)
})
