<script setup lang="ts">
import { computed, provide, ref } from 'vue'
import { useRoute } from 'vue-router'
import { DialogRoot, DialogPortal, DialogOverlay, DialogContent, DialogTitle, DialogClose, DialogTrigger } from 'reka-ui'
import { LogOut, Menu, Moon, Sun, PanelLeft, X } from '@lucide/vue'
import UnlockDialog from './components/UnlockDialog.vue'
import Sidebar from './components/Sidebar.vue'
import SetupWizard from './components/wizard/SetupWizard.vue'
import Button from './components/ui/Button.vue'
import Badge from './components/ui/Badge.vue'
import BasicModeView from './views/BasicModeView.vue'
import { managerKey, useManagerStream } from './composables/useManagerStream'
import { useTheme } from './composables/useTheme'
import { readOnlyNotice, request, type AuthStatus } from './lib/api'
import { pages } from './lib/navigation'

const manager = useManagerStream()
provide(managerKey, manager)
const { status, error, wizardOpen } = manager
const route = useRoute()
const showBasic = computed(() => route.path === '/' && status.value?.mode === 'basic')
const page = computed(() => pages.find(p => p.path === route.path) ?? pages[0])
const drawer = ref(false)
const collapsed = ref(false)
const light = useTheme()
const signingOut = ref(false)
const logoutError = ref('')

async function signOut() {
  signingOut.value = true
  logoutError.value = ''
  try {
    manager.applyAuth(await request<AuthStatus>('auth/logout', {}))
  } catch {
    logoutError.value = 'Could not sign out. Try again.'
  } finally {
    signingOut.value = false
  }
}
</script>

<template>
  <UnlockDialog v-if="status?.auth_required && !status.authenticated" />
  <div v-else class="flex">
    <SetupWizard v-if="wizardOpen" />
    <Sidebar v-if="!collapsed" class="sticky top-0 max-lg:hidden" />
    <div class="min-w-0 flex-1">
      <header class="row sticky top-0 z-10 h-[55px] gap-1 border-b border-subtle bg-card px-2 sm:gap-3 sm:px-5">
        <DialogRoot v-model:open="drawer">
          <DialogTrigger as-child>
            <Button variant="ghost" aria-label="Open navigation" class="px-2 lg:hidden"><Menu /></Button>
          </DialogTrigger>
          <DialogPortal>
            <DialogOverlay class="fixed inset-0 z-20 bg-black/60" />
            <DialogContent :aria-describedby="undefined" class="fixed inset-y-0 left-0 z-30">
              <DialogTitle class="sr-only">Navigation</DialogTitle>
              <Sidebar @navigate="drawer = false" />
              <DialogClose as-child>
                <Button variant="ghost" class="absolute top-4 right-2 px-2" aria-label="Close navigation"><X /></Button>
              </DialogClose>
            </DialogContent>
          </DialogPortal>
        </DialogRoot>
        <Button class="px-2 max-lg:hidden" variant="ghost" aria-label="Toggle sidebar" @click="collapsed = !collapsed"><PanelLeft /></Button>
        <span class="text-muted-foreground max-md:hidden">Local Audio / {{ page.group }} /</span>
        <h1 class="mr-auto truncate text-sm sm:text-base">{{ page.title }}</h1>
        <Badge v-if="status" class="shrink-0 capitalize">{{ status.mode }} Mode</Badge>
        <Button v-if="status?.auth_required" variant="ghost" class="px-2" aria-label="Sign out"
          :disabled="signingOut" @click="signOut">
          <LogOut /><span class="max-sm:hidden">Sign out</span>
        </Button>
        <Button variant="ghost" class="px-2" :aria-label="light ? 'Use dark theme' : 'Use light theme'" @click="light = !light">
          <Moon v-if="light" /><Sun v-else />
        </Button>
      </header>
      <main class="mx-auto max-w-6xl space-y-5 p-4 sm:p-7">
        <p v-if="logoutError || error" role="alert" class="notice">{{ logoutError || error }}</p>
        <p v-else-if="status?.read_only && !showBasic" class="notice">{{ readOnlyNotice }}</p>
        <BasicModeView v-if="showBasic" />
        <RouterView v-else-if="route.path !== '/' || status" />
        <p v-else class="empty">Connecting to Local Audio...</p>
      </main>
    </div>
  </div>
</template>
