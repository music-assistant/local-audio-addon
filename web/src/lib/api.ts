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
  buffer_ms?: number | null
  client_id?: string
  server_id?: string
  trust?: string
  paired_servers?: number | null
  player_volume?: number | null
  player_muted?: boolean
  title?: string
  artist?: string
  album?: string
}

export interface MqttStatus {
  status: 'disabled' | 'connecting' | 'connected' | 'error'
  broker?: string
  error?: string
}

export interface AuthStatus {
  read_only: boolean
  auth_required: boolean
  authenticated: boolean
}

export interface Status extends AuthStatus {
  mqtt?: MqttStatus
  mode: 'basic' | 'advanced'
  basic_player: Pick<Player, 'running' | 'connected'> | null
  players_count: number
  uptime_seconds: number
  rss_bytes: number
  triggers?: TriggerState<TriggerLiveChannel>
  triggers_ready?: boolean
  trigger_error?: string
}

export interface TriggerDevice {
  id: string
  type: 'ftdi' | 'hid' | 'modbus' | 'lcus' | 'gpio' | 'virtual' | 'ch340'
  name: string
  channel_count: number
  is_port_based: boolean
}

export interface TriggerLiveChannel {
  power: boolean
  override: boolean
  scheduled_off_time: number | null
}

export interface TriggerSettings {
  custom_sink_names: string[]
  on_delay_seconds: number
  off_delay_seconds: number
  webhook_on_url?: string
  webhook_off_url?: string
}

export type TriggerChannel = TriggerSettings & TriggerLiveChannel
export type TriggerBehavior = 'AllOff' | 'AllOn' | 'NoChange'

export interface TriggerBoard<T = TriggerChannel> extends TriggerDevice {
  connected: boolean
  startup_behavior: TriggerBehavior
  shutdown_behavior: TriggerBehavior
  channels: T[]
}

export interface TriggerState<T = TriggerChannel> {
  enabled: boolean
  boards: TriggerBoard<T>[]
}

export type TriggerMutation = (path: string, body?: object, method?: 'POST' | 'PUT' | 'DELETE') => Promise<boolean>

export interface Device {
  key: string
  hidden: boolean
  bus_type: string
  description: string
  alias: string
  capabilities: { rates: number[], bit_depths: number[], channels: number, inferred: boolean }
  sink: { name: string, channel_map: string[], state: string }
}

export interface SoundCard {
  key: string
  bus_type: string
  boot_muted: string
  muted: boolean
  max_volume: number
  display_name: string
  active_profile: string
  profiles: { name: string, description: string, available: boolean }[]
}

export interface CustomSink {
  name: string
  description: string
  type: 'remap' | 'combine'
  loaded: boolean
  volume: number
  live_volume?: number | null
  channel_map: string[]
  master_sink?: string
  master_channel_map?: string[]
  remix?: boolean
  slaves?: string[]
}

export interface SinkList {
  sinks: CustomSink[]
  available_pairs: Record<string, string[]>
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

export const readOnlyNotice = 'This standalone instance is read-only. Set WEB_ADMIN_TOKEN in Compose and recreate the container to enable sign-in.'

export class ApiError extends Error {
  constructor(public status: number, message: string) { super(message) }
}

export async function request<T>(path: string, body?: object, method: 'POST' | 'PUT' | 'DELETE' = 'POST'): Promise<T> {
  const response = await fetch(apiUrl(path), !body && method !== 'DELETE' ? undefined : {
    method,
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(body),
  })
  if (!response.ok) {
    if (response.status === 401 && !path.startsWith('auth/'))
      window.dispatchEvent(new Event('manager-unauthorized'))
    const detail = (await response.json().catch(() => null))?.error
    if (typeof detail === 'string' && detail.trim()) throw new ApiError(response.status, detail)
    const messages: Record<number, string> = {
      403: readOnlyNotice,
      409: path.endsWith('/test-tone') ? 'A test tone is already playing. Try again shortly.'
        : path.startsWith('sinks/') ? 'Sink conflict. Promote to Advanced Mode if still in Basic Mode, or refresh and check routing.'
        : 'Configuration conflict. Refresh and try again.',
      503: 'PulseAudio is unavailable. Check the audio service and try again.',
    }
    throw new ApiError(response.status, messages[response.status] ?? `Manager request failed (${response.status}).`)
  }
  return response.json()
}
