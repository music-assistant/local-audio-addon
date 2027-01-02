<script setup lang="ts">
import { ref } from 'vue'
import { LockKeyhole } from '@lucide/vue'
import { useManager } from '@/composables/useManagerStream'
import { ApiError, request, type AuthStatus } from '@/lib/api'
import Button from './ui/Button.vue'
import Input from './ui/Input.vue'

const { applyAuth } = useManager()
const token = ref('')
const busy = ref(false)
const error = ref('')

async function signIn() {
  if (busy.value || !token.value) return
  busy.value = true
  error.value = ''
  try {
    applyAuth(await request<AuthStatus>('auth/login', { token: token.value }))
  } catch (e) {
    error.value = e instanceof ApiError && e.status === 401
      ? 'Invalid admin token. Try again.'
      : 'Could not sign in. Try again.'
  } finally {
    token.value = ''
    busy.value = false
  }
}
</script>

<template>
  <main class="grid min-h-dvh place-items-center p-4">
    <section role="dialog" aria-labelledby="unlock-title" class="w-full max-w-sm space-y-4 rounded-xl border bg-card p-6 shadow-xl">
      <div class="row">
        <span class="icon"><LockKeyhole /></span>
        <h1 id="unlock-title">Unlock Local Audio</h1>
      </div>
      <form class="space-y-4" @submit.prevent="signIn">
        <label class="block">Admin token
          <Input v-model="token" type="password" autocomplete="current-password" class="mt-2 w-full" required :disabled="busy" />
        </label>
        <p v-if="error" role="alert" class="notice">{{ error }}</p>
        <Button type="submit" class="w-full" :disabled="busy || !token">{{ busy ? 'Signing in…' : 'Sign in' }}</Button>
      </form>
    </section>
  </main>
</template>
