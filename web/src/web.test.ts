import { afterEach, beforeEach, expect, it, vi } from 'vitest'
import { enableAutoUnmount, flushPromises, mount } from '@vue/test-utils'
import { defineComponent, h, nextTick, provide, ref } from 'vue'
import { createMemoryHistory, createRouter } from 'vue-router'
import { apiUrl, request, socketUrl } from './lib/api'
import { managerKey, useManagerStream } from './composables/useManagerStream'
import AppShell from './AppShell.vue'
import PlayersView from './views/PlayersView.vue'
import BasicModeView from './views/BasicModeView.vue'
import LogsView from './views/LogsView.vue'
import SoundCardsView from './views/SoundCardsView.vue'
import Slider from './components/ui/Slider.vue'

const player = {
  id: 'basic', name: 'Kitchen', port: 8928, output: 'USB DAC', running: true,
  connected: true, streaming: true, title: 'Sunrise', player_volume: 23, sample_rate: 48000,
}
const status = { mode: 'basic', players_count: 1, uptime_seconds: 100, rss_bytes: 1048576 }
const log = { level: 'info', message: 'Started', category: 'audio', timestamp: '12:00', source: 'manager' }
const data: Record<string, unknown> = {
  status, players: [player], devices: [{ key: 'dac', alias: 'Studio' }], logs: [log],
}
const sockets: Socket[] = []
class Socket {
  constructor(public url: URL) { sockets.push(this) }
  onmessage?: (event: { data: string }) => void
  onclose?: () => void
  sendFrame(frame: unknown) { this.onmessage?.({ data: JSON.stringify(frame) }) }
  close() { this.onclose?.() }
}

enableAutoUnmount(afterEach)
beforeEach(() => {
  sockets.length = 0
  vi.stubGlobal('WebSocket', Socket)
  vi.stubGlobal('fetch', vi.fn(async (url: URL) => Response.json(data[url.pathname.split('/').at(-1)!])))
})
afterEach(() => {
  vi.useRealTimers()
  vi.restoreAllMocks()
  vi.unstubAllGlobals()
  localStorage.clear()
})

it('preserves an Ingress prefix and selects the socket protocol', () => {
  vi.spyOn(document, 'baseURI', 'get').mockReturnValue('https://ha/api/hassio_ingress/token/#/logs')
  vi.stubGlobal('location', new URL('https://ha/api/hassio_ingress/token/'))
  expect(apiUrl('players').href).toBe('https://ha/api/hassio_ingress/token/api/players')
  expect(socketUrl('logs').href).toBe('wss://ha/api/hassio_ingress/token/ws/logs')
  vi.stubGlobal('location', new URL('http://localhost:8096/'))
  expect(socketUrl('status').protocol).toBe('ws:')
})

it.each([[403, 'Standalone installs are read-only'], [503, 'PulseAudio']] as const)('explains HTTP %i', async (status, reason) => {
  vi.mocked(fetch).mockResolvedValue(new Response(null, { status }))
  await expect(request('devices')).rejects.toThrow(reason)
})

it.each([[400, 'Import conflict'], [503, 'Cannot read default.pa']] as const)('prefers manager detail for HTTP %i', async (status, error) => {
  vi.mocked(fetch).mockResolvedValueOnce(Response.json({ error }, { status }))
  await expect(request('sinks/import')).rejects.toMatchObject({ status, message: error })
})

it('falls back to status when JSON lacks an error message', async () => {
  vi.mocked(fetch).mockResolvedValueOnce(Response.json({}, { status: 503 }))
  await expect(request('sinks/import/scan')).rejects.toThrow('PulseAudio')
})

it('falls back to HTTP, caps exponential retries, resets after a snapshot and cleans up', async () => {
  vi.useFakeTimers()
  const wrapper = mount(defineComponent({ setup: useManagerStream, render: () => null }))
  sockets[0].close()
  await flushPromises()
  expect(wrapper.vm.players[0].name).toBe('Kitchen')
  expect(wrapper.vm.connection).toBe('Reconnecting')
  for (const seconds of [1, 2, 4, 8, 16, 30, 30]) {
    const count = sockets.length
    vi.advanceTimersByTime(seconds * 1000 - 1)
    expect(sockets).toHaveLength(count)
    vi.advanceTimersByTime(1)
    expect(sockets).toHaveLength(count + 1)
    if (count < 7) sockets.at(-1)!.close()
  }
  sockets.at(-1)!.sendFrame({ ...status, players: [] })
  await flushPromises()
  expect(wrapper.vm.connection).toBe('Connected')
  expect(wrapper.vm.players).toHaveLength(0)
  sockets.at(-1)!.close()
  vi.advanceTimersByTime(1000)
  expect(sockets).toHaveLength(9)
  wrapper.unmount()
  vi.advanceTimersByTime(30000)
  expect(sockets).toHaveLength(9)
})

async function shellRouter() {
  const router = createRouter({
    history: createMemoryHistory(),
    routes: [{ path: '/:pathMatch(.*)*', component: PlayersView }],
  })
  await router.push('/')
  return router
}

it('rejects invalid tokens, unlocks and signs out without accepting stale socket frames', async () => {
  const locked = { auth_required: true, authenticated: false, read_only: true }
  const unlocked = { ...locked, authenticated: true, read_only: false }
  let auth = locked
  vi.mocked(fetch).mockImplementation(async (url, init) => {
    const path = String(url).split('/api/')[1]
    if (path === 'status') return Response.json({ ...status, ...auth })
    if (path === 'auth/login') {
      if (init?.body !== JSON.stringify({ token: 'test-token' }))
        return Response.json({ error: 'invalid' }, { status: 401 })
      auth = unlocked
      return Response.json(auth)
    }
    if (path === 'auth/logout') {
      auth = locked
      return Response.json(auth)
    }
    if (path === 'auth/status') return Response.json(auth)
    return Response.json(data[path])
  })
  const wrapper = mount(AppShell, { global: { plugins: [await shellRouter()] } })
  await flushPromises()
  expect(wrapper.get('[role=dialog]').text()).toContain('Unlock Local Audio')
  expect(wrapper.find('header').exists()).toBe(false)
  const input = wrapper.get('input[type=password]')
  await input.setValue('wrong')
  await wrapper.get('form').trigger('submit')
  await flushPromises()
  expect(wrapper.get('[role=alert]').text()).toContain('Invalid admin token')
  expect((input.element as HTMLInputElement).value).toBe('')
  await input.setValue('test-token')
  await wrapper.get('form').trigger('submit')
  await flushPromises()
  expect(fetch).toHaveBeenCalledWith(apiUrl('auth/login'), expect.objectContaining({ method: 'POST' }))
  expect(sockets).toHaveLength(2)
  sockets[0].sendFrame({ ...status, ...locked, players: [] })
  await nextTick()
  expect(wrapper.text()).toContain('Kitchen')
  await wrapper.get('[aria-label="Sign out"]').trigger('click')
  await flushPromises()
  expect(fetch).toHaveBeenCalledWith(apiUrl('auth/logout'), expect.objectContaining({ method: 'POST' }))
  expect(sockets).toHaveLength(3)
  sockets[1].sendFrame({ ...status, ...unlocked, players: [player] })
  await nextTick()
  expect(wrapper.find('[role=dialog]').exists()).toBe(true)
  expect(wrapper.text()).not.toContain('Kitchen')
  auth = unlocked
  window.dispatchEvent(new Event('focus'))
  await flushPromises()
  expect(wrapper.find('[aria-label="Sign out"]').exists()).toBe(true)
  auth = locked
  vi.mocked(fetch).mockResolvedValueOnce(new Response(null, { status: 401 }))
  await expect(request('settings', {}, 'PUT')).rejects.toMatchObject({ status: 401 })
  await flushPromises()
  expect(wrapper.find('[role=dialog]').exists()).toBe(true)
})

it('opens guided setup from the mobile sidebar and closes the navigation drawer', async () => {
  const router = await shellRouter()
  const wrapper = mount(AppShell, { attachTo: document.body, global: { plugins: [router] } })
  await flushPromises()
  await wrapper.get('[aria-label="Open navigation"]').trigger('click')
  await flushPromises()
  const drawer = document.querySelector('[role=dialog]')!
  const trigger = Array.from(drawer.querySelectorAll('button')).find(b => b.textContent?.includes('Setup Wizard'))!
  trigger.click()
  await flushPromises()
  expect(drawer.isConnected).toBe(false)
  expect(document.querySelector('[role=dialog]')?.textContent).toContain('Step 1 of 6')
})

it('selects Basic mode and persists theme changes across mounts', async () => {
  const router = await shellRouter()
  const options = { global: { plugins: [router] } }
  const wrapper = mount(AppShell, options)
  await flushPromises()
  const basic = wrapper.getComponent(BasicModeView)
  expect(wrapper.find('[aria-label="Sign out"]').exists()).toBe(false)
  for (const text of ['Kitchen', 'Playing', 'USB DAC', '48 kHz', '8928', '1.0 MB']) {
    expect(basic.text()).toContain(text)
  }
  expect(basic.text()).toContain('configured via Home Assistant')
  sockets[0].sendFrame({ ...status, players: [player], read_only: true })
  await nextTick()
  expect(wrapper.text()).not.toContain('Home Assistant')
  expect(wrapper.findAll('.notice')).toHaveLength(1)
  expect(basic.text()).toContain("You can't make changes from this page")
  expect(document.documentElement.dataset.theme).toBe('dark')
  await wrapper.get('[aria-label="Use light theme"]').trigger('click')
  expect(document.documentElement.dataset.theme).toBe('light')
  wrapper.unmount()
  const restored = mount(AppShell, options)
  await restored.get('[aria-label="Use dark theme"]').trigger('click')
  expect(localStorage.getItem('theme')).toBe('dark')
})

it('renders hardware and now playing, deferring only the dragged volume', async () => {
  const wrapper = mount(defineComponent({
    setup() {
      provide(managerKey, useManagerStream())
      return () => h(PlayersView)
    },
  }))
  await flushPromises()
  expect(wrapper.text()).toContain('Studio')
  expect(wrapper.text()).toContain('Sunrise')
  const slider = wrapper.getComponent(Slider)
  slider.vm.$emit('preview', 60)
  sockets[0].sendFrame({ ...status, players: [{ ...player, player_volume: 0, title: 'Night' }] })
  await nextTick()
  expect(wrapper.text()).toContain('Night')
  expect(wrapper.text()).toContain('60%')
  slider.vm.$emit('end')
  await nextTick()
  expect(slider.props('value')).toBe(0)
  const thumb = slider.get('[role=slider]')
  await thumb.trigger('keydown', { key: 'ArrowRight' })
  expect(slider.props('value')).toBe(1)
  await thumb.trigger('keyup', { key: 'ArrowRight' })
  expect(slider.props('value')).toBe(0)
})

it('merges overlapping logs and freezes the visible list while paused', async () => {
  const wrapper = mount(LogsView, { global: { provide: { [managerKey]: { status: ref(status) } } } })
  await flushPromises()
  sockets[0].sendFrame([log])
  await wrapper.get('[aria-label="Live logs"]').trigger('click')
  sockets[0].sendFrame({ ...log, message: 'Second' })
  await nextTick()
  expect(wrapper.get('pre').text().split('\n')).toHaveLength(1)
  await wrapper.get('[aria-label="Live logs"]').trigger('click')
  expect(wrapper.get('pre').text()).toContain('Second')
  await wrapper.get('input').setValue('Started')
  expect(wrapper.get('pre').text()).not.toContain('Second')
})

it('posts the selected output channel and disables playback for standalone users', async () => {
  const device = {
    key: 'a+b', alias: 'Desk', description: 'DAC',
    capabilities: { channels: 2, rates: [48000], bit_depths: [16] },
    sink: { name: 'usb', channel_map: ['front-left', 'front-right'] },
  }
  vi.mocked(fetch).mockImplementation(async url => {
    const path = new URL(String(url)).pathname
    if (path.endsWith('/devices')) return Response.json([device])
    if (path.endsWith('/cards')) return Response.json([])
    if (path.endsWith('/test-tone')) return Response.json({})
    return Response.json(data[path.split('/').at(-1)!])
  })
  const wrapper = mount(defineComponent({
    setup() {
      provide(managerKey, useManagerStream())
      return () => h(SoundCardsView)
    },
  }))
  await flushPromises()
  const button = wrapper.findAll('button').find(b => b.text() === 'Test Tone')!
  await button.trigger('click')
  await flushPromises()
  expect(fetch).toHaveBeenCalledWith(apiUrl('devices/a%2Bb/test-tone'), expect.objectContaining({
    method: 'POST', body: JSON.stringify({ channel: 'front-left' }),
  }))
  expect(wrapper.text()).toContain('Test tone started')
  sockets[0].sendFrame({ ...status, players: [], read_only: true })
  await nextTick()
  expect(button.element.disabled).toBe(true)
})
