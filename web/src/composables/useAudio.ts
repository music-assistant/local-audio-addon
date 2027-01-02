import { computed, ref, watch } from 'vue'
import { request, type SinkList } from '@/lib/api'
import { useManager } from './useManagerStream'

export function useSinks() {
  const { hardwareRevision } = useManager()
  const data = ref<SinkList>({ sinks: [], available_pairs: {} })
  const error = ref('')
  watch(hardwareRevision, async (_, __, cleanup) => {
    let stale = false
    cleanup(() => { stale = true })
    try {
      const result = await request<SinkList>('sinks')
      if (!stale) {
        data.value = result
        error.value = ''
      }
    } catch (e) {
      if (!stale) error.value = String(e)
    }
  }, { immediate: true })
  return { data, error }
}

export function useAudioAction(advanced = false) {
  const { status, hardwareRevision } = useManager()
  const locked = computed(() => !status.value || status.value.read_only ||
    (advanced && status.value.mode !== 'advanced'))
  const busy = ref(false)
  const error = ref('')
  async function run(action: () => Promise<unknown>, refresh = true) {
    if (locked.value || busy.value) return false
    busy.value = true
    error.value = ''
    try {
      await action()
      if (refresh) hardwareRevision.value++
      return true
    } catch (e) {
      error.value = e instanceof Error ? e.message : String(e)
      return false
    } finally {
      busy.value = false
    }
  }
  return { locked, busy, error, run }
}
