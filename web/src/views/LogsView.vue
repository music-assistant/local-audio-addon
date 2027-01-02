<script setup lang="ts">
import { computed, ref, shallowRef, watchEffect } from 'vue'
import { useLogs } from '../composables/useLogs'
import Card from '../components/ui/Card.vue'
import Input from '../components/ui/Input.vue'
import Switch from '../components/ui/Switch.vue'
import Tabs from '../components/ui/Tabs.vue'

const { entries, error } = useLogs()
const live = ref(true)
const visible = shallowRef(entries.value)
watchEffect(() => { if (live.value) visible.value = entries.value })
const search = ref('')
const level = ref('All levels')
const category = ref('All categories')
const categories = computed(() => ['All categories', ...new Set(visible.value.map(e => e.category))])
const lines = computed(() => visible.value
  .filter(e => (level.value === 'All levels' || e.level === level.value)
    && (category.value === 'All categories' || e.category === category.value))
  .map(e => `${e.timestamp} [${e.level}] ${e.category}/${e.source}: ${e.message}`)
  .filter(line => line.toLowerCase().includes(search.value.toLowerCase()))
  .reverse().join('\n'))
</script>

<template>
  <Card title="Manager logs">
    <div class="row">
      <Input v-model="search" class="flex-1" type="search" aria-label="Search logs" placeholder="Search logs" />
      <label class="row"><Switch v-model="live" aria-label="Live logs" />{{ live ? 'Live' : 'Paused' }}</label>
    </div>
    <Tabs v-model="level" label="Level" :options="['All levels', 'debug', 'info', 'warn', 'error']" />
    <Tabs v-model="category" label="Category" :options="categories" />
    <p v-if="error" class="notice" role="alert">{{ error }}</p>
    <pre class="max-h-[60dvh] overflow-auto rounded-lg bg-background p-4 leading-relaxed select-text">{{ lines || 'No matching logs.' }}</pre>
  </Card>
</template>
