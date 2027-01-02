export interface Player {
  id: string
  name: string
  running: boolean
  connected: boolean
  streaming: boolean
  state?: string
  output?: string
  port?: number
  codec?: string
  sample_rate?: number | null
  bit_depth?: number | null
  channels?: number | null
  output_delay_ms?: number | null
  player_volume?: number | null
  player_muted?: boolean
  title?: string
  artist?: string
  album?: string
}

export interface Status {
  mode: 'basic' | 'advanced'
  basic_player: Pick<Player, 'running' | 'connected'> | null
  players_count: number
  uptime_seconds: number
  rss_bytes: number
  read_only: boolean
}

export interface Device {
  key: string
  description: string
  alias: string
  capabilities: { rates: number[], bit_depths: number[], channels: number, inferred: boolean }
  sink: { name: string, channel_map: string[], state: string }
}

export interface SoundCard {
  key: string
  display_name: string
  active_profile: string
  profiles: { name: string, description: string, available: boolean }[]
}

export interface LogEntry {
  timestamp: string
  category: string
  level: string
  source: string
  message: string
}

export function apiUrl(path: string) {
  return new URL(`./api/${path}`, document.baseURI)
}

export function socketUrl(channel: 'status' | 'logs') {
  const url = new URL(`./ws/${channel}`, document.baseURI)
  url.protocol = window.location.protocol === 'https:' ? 'wss:' : 'ws:'
  return url
}

export const readOnlyNotice = "Standalone installs are read-only. You can't make changes from this page."

export async function request<T>(path: string, body?: object): Promise<T> {
  const response = await fetch(apiUrl(path), body && {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(body),
  })
  if (!response.ok) {
    const messages: Record<number, string> = {
      403: readOnlyNotice,
      409: 'A test tone is already playing. Try again shortly.',
      503: 'PulseAudio is unavailable. Check the audio service and try again.',
    }
    throw new Error(messages[response.status] ?? `Manager request failed (${response.status}).`)
  }
  return response.json()
}
