import type { Player } from './api'

export const memory = (bytes: number) => `${(bytes / 1048576).toFixed(1)} MB`

export function uptime(seconds: number) {
  if (seconds < 60) return `${seconds}s`
  return `${Math.floor(seconds / 3600)}h ${Math.floor(seconds / 60) % 60}m`
}

export function playerState(player: Player) {
  const state = player.state?.toLowerCase().replaceAll('_', ' ')
  if (state === 'error') return 'Error'
  if (!player.running) return 'Stopped'
  if (state === 'buffering') return 'Buffering'
  if (player.streaming || state === 'playing') return 'Playing'
  if (state === 'waiting for device') return 'Waiting for Device'
  if (state === 'needs pairing') return 'Needs Pairing'
  if (state === 'ready') return 'Ready'
  return player.connected ? 'Connected' : 'Idle'
}

export function format(player: Player) {
  return [
    player.codec?.toUpperCase(),
    player.sample_rate && `${player.sample_rate / 1000} kHz`,
    player.bit_depth && `${player.bit_depth}-bit`,
    player.channels && `${player.channels} ch`,
  ].filter(Boolean).join(' / ') || 'No active format'
}
