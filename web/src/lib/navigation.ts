import { AudioLines, Cable, Cpu, ScrollText, Settings2 } from '@lucide/vue'

export const pages = [
  { group: 'Audio', path: '/', title: 'Players & Inputs', icon: AudioLines },
  { group: 'Audio', path: '/hardware', title: 'Sound Cards & Splits', icon: Cpu },
  { group: 'Audio', path: '/triggers', title: '12V Triggers', icon: Cable },
  { group: 'System', path: '/logs', title: 'Logs & Diagnostics', icon: ScrollText },
  { group: 'System', path: '/settings', title: 'Settings & MQTT', icon: Settings2 },
]
