import { createApp } from 'vue'
import { createRouter, createWebHashHistory } from 'vue-router'
import AppShell from './AppShell.vue'
import PlayersView from './views/PlayersView.vue'
import SoundCardsView from './views/SoundCardsView.vue'
import LogsView from './views/LogsView.vue'
import SettingsView from './views/SettingsView.vue'
import TriggersView from './views/TriggersView.vue'
import './style.css'

const router = createRouter({
  history: createWebHashHistory(),
  routes: [
    { path: '/', component: PlayersView },
    { path: '/hardware', component: SoundCardsView },
    { path: '/triggers', component: TriggersView },
    { path: '/logs', component: LogsView },
    { path: '/settings', component: SettingsView },
    { path: '/:pathMatch(.*)*', redirect: '/' },
  ],
})

createApp(AppShell).use(router).mount('#app')
