import { ref, watch } from 'vue'
import { request, type Device, type SoundCard } from '../lib/api'
import { useManager } from './useManagerStream'

export function useHardware(includeCards = false) {
  const { hardwareRevision } = useManager()
  const devices = ref<Device[]>([])
  const cards = ref<SoundCard[]>([])
  const error = ref('')
  const loading = ref(true)
  watch(hardwareRevision, async (_, __, onCleanup) => {
    let stale = false
    onCleanup(() => { stale = true })
    try {
      const [outputs, hardware] = await Promise.all([
        request<Device[]>('devices'),
        includeCards ? request<SoundCard[]>('cards') : [],
      ])
      if (stale) return
      devices.value = outputs
      cards.value = hardware
      error.value = ''
    } catch (e) {
      if (!stale) error.value = String(e)
    } finally {
      if (!stale) loading.value = false
    }
  }, { immediate: true })
  return { devices, cards, loading, error, refresh: () => hardwareRevision.value++ }
}
