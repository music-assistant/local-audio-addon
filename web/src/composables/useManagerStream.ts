import { computed, inject, onMounted, onUnmounted, ref, shallowRef, type InjectionKey } from 'vue'
import { request, socketUrl, type AuthStatus, type Player, type Status } from '../lib/api'

type Snapshot = Status & { players: Player[] }

export function useManagerStream() {
  const status = shallowRef<Snapshot>()
  const connection = ref<'Connected' | 'Reconnecting' | 'Disconnected'>('Disconnected')
  const error = ref('')
  const hardwareRevision = ref(0)
  const wizardOpen = ref(false)
  const previews = ref(new Map<string, number>())
  const players = computed(() => (status.value?.players ?? []).map(player =>
    previews.value.has(player.id)
      ? { ...player, player_volume: previews.value.get(player.id) }
      : player,
  ))

  let socket: WebSocket | undefined
  let retry: ReturnType<typeof setTimeout>
  let delay = 1000
  let stopped = false
  let revision = 0
  let authRevision = 0

  async function fallback() {
    const attempt = ++revision
    try {
      const [info, players] = await Promise.all([
        request<Status>('status'), request<Player[]>('players'),
      ])
      if (attempt !== revision) return
      status.value = { ...info, players }
      error.value = ''
    } catch (e) {
      if (attempt !== revision) return
      connection.value = 'Disconnected'
      error.value = String(e)
    }
  }

  function reconnect() {
    if (stopped) return
    connection.value = 'Reconnecting'
    void fallback()
    retry = setTimeout(connect, delay)
    delay = Math.min(30000, delay * 2)
  }

  function connect() {
    try {
      socket = new WebSocket(socketUrl('status'))
    } catch {
      reconnect()
      return
    }
    socket.onclose = reconnect
    socket.onmessage = ({ data }) => {
      const message = JSON.parse(data)
      if (message.type === 'devices_changed') {
        hardwareRevision.value++
        return
      }
      ++revision
      if (connection.value !== 'Connected') hardwareRevision.value++
      connection.value = 'Connected'
      delay = 1000
      error.value = ''
      status.value = message
    }
  }

  function disconnect() {
    ++revision
    clearTimeout(retry)
    if (socket) {
      socket.onclose = socket.onmessage = null
      socket.close()
    }
  }

  function applyAuth(auth: AuthStatus) {
    if (stopped || !status.value) return
    ++authRevision
    // Each stream retains the credentials used at the WebSocket handshake.
    disconnect()
    status.value = { ...status.value, ...auth }
    connection.value = 'Reconnecting'
    wizardOpen.value = false
    previews.value.clear()
    void fallback()
    connect()
  }

  async function checkAuth() {
    if (!status.value?.auth_required) return
    const attempt = ++authRevision
    const auth = await request<AuthStatus>('auth/status').catch(() => null)
    if (auth && attempt === authRevision && auth.authenticated !== status.value.authenticated)
      applyAuth(auth)
  }

  onMounted(() => {
    window.addEventListener('focus', checkAuth)
    window.addEventListener('manager-unauthorized', checkAuth)
    void fallback()
    connect()
  })
  onUnmounted(() => {
    stopped = true
    window.removeEventListener('focus', checkAuth)
    window.removeEventListener('manager-unauthorized', checkAuth)
    disconnect()
  })
  return { status, connection, error, hardwareRevision, players, previews, wizardOpen, applyAuth }
}

export const managerKey: InjectionKey<ReturnType<typeof useManagerStream>> = Symbol('manager')
export function useManager() {
  const manager = inject(managerKey)
  if (!manager) throw new Error('Manager stream missing')
  return manager
}
