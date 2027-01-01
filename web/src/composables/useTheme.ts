import { ref, watchEffect } from 'vue'

export function useTheme() {
  const light = ref(false)
  try {
    light.value = localStorage.getItem('theme') === 'light'
  } catch { /* Ingress frames may deny storage. */ }
  watchEffect(() => {
    const theme = light.value ? 'light' : 'dark'
    document.documentElement.dataset.theme = theme
    try {
      localStorage.setItem('theme', theme)
    } catch { /* Keep the theme for this session. */ }
  })
  return light
}
