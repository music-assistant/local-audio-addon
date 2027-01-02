import { onMounted, onUnmounted, ref, shallowRef } from 'vue'
import { request, socketUrl, type LogEntry } from '../lib/api'

// The socket starts with the last 100 entries, overlapping the longer HTTP history.
function merge(history: LogEntry[], live: LogEntry[]) {
  const keys = live.slice(0, 100).map(entry => JSON.stringify(entry))
  for (let n = Math.min(keys.length, history.length); n > 0; n--) {
    if (history.slice(-n).every((entry, i) => JSON.stringify(entry) === keys[i])) {
      return history.slice(0, -n).concat(live)
    }
  }
  return history.concat(live)
}

export function useLogs() {
  const entries = shallowRef<LogEntry[]>([])
  const error = ref('')
  let socket: WebSocket
  let retry: ReturnType<typeof setTimeout>
  let stopped = false
  let clearHistory: () => void

  function connect() {
    let history: LogEntry[] | undefined
    let stream: LogEntry[] | undefined
    let closed = false
    let cleared = false
    clearHistory = () => {
      cleared = true
      history = undefined
      entries.value = stream = []
    }
    function publish() {
      if (closed || stopped) return
      if (history && stream) {
        stream = merge(history, stream).slice(-2000)
        history = undefined
      }
      entries.value = stream ?? history ?? []
    }
    function reconnect() {
      if (stopped) return
      error.value = 'Log stream disconnected. Retrying...'
      retry = setTimeout(() => {
        closed = true
        connect()
      }, 3000)
    }
    request<LogEntry[]>('logs').then(data => {
      if (cleared) return
      history = data
      publish()
    }).catch(e => { if (!closed) error.value = String(e) })
    try {
      socket = new WebSocket(socketUrl('logs'))
    } catch {
      reconnect()
      return
    }
    socket.onclose = reconnect
    socket.onmessage = ({ data }) => {
      const message = JSON.parse(data)
      if (Array.isArray(message)) {
        if (cleared) return
        stream = message
      } else {
        stream = [...(stream ?? []), message].slice(-2000)
      }
      error.value = ''
      publish()
    }
  }
  onMounted(connect)
  onUnmounted(() => {
    stopped = true
    clearTimeout(retry)
    socket?.close()
  })
  async function clear() {
    await request('logs', undefined, 'DELETE')
    clearHistory()
  }
  return { entries, error, clear }
}
