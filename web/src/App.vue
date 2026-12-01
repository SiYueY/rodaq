<script setup lang="ts">
import { onMounted } from 'vue';
import { RouterLink, RouterView } from 'vue-router';
import { useAppStore } from './composables/useApp';
import StatusBadge from './components/StatusBadge.vue';
import { CLIENT_API_VERSION_HEADER } from './api/client';

const app = useAppStore();

onMounted(() => {
  void app.bootstrap();
});
</script>

<template>
  <div v-if="app.lifecycle === 'Bootstrapping'" style="padding: 48px; max-width: 560px; margin: 0 auto">
    <section class="card">
      <h1>RoDAQ Console</h1>
      <p class="muted">Connecting to local RoDAQ server…</p>
      <div class="skeleton" aria-hidden="true" />
    </section>
  </div>

  <div
    v-else-if="app.lifecycle === 'ApiIncompatible'"
    style="padding: 48px; max-width: 640px; margin: 0 auto"
  >
    <section class="card" role="alert">
      <h1>Incompatible API Version</h1>
      <p>{{ app.incompatibleReason ?? 'Web console API major version does not match Server.' }}</p>
      <p class="muted">All polling and control mutations are halted. Deploy matching Server and Web bundles.</p>
      <button type="button" class="btn btn-primary" @click="app.bootstrap()">Retry Probe</button>
    </section>
  </div>

  <div
    v-else-if="app.lifecycle === 'ServerUnavailable'"
    style="padding: 48px; max-width: 560px; margin: 0 auto"
  >
    <section class="card" role="alert">
      <h1>Server Unavailable</h1>
      <p>{{ app.lastError?.message ?? 'Unable to reach local RoDAQ Server.' }}</p>
      <button type="button" class="btn btn-primary" @click="app.bootstrap()">Retry Connection</button>
    </section>
  </div>

  <div v-else class="app-shell">
    <aside class="app-sidebar" aria-label="Primary navigation">
      <div class="app-brand">
        <span>RoDAQ</span>
        <StatusBadge
          :label="app.serverPhase ?? 'unknown'"
          :tone="app.serverPhase === 'ready' ? 'success' : 'warning'"
        />
      </div>
      <nav class="app-nav">
        <RouterLink to="/">Overview</RouterLink>
        <RouterLink to="/tasks">Tasks</RouterLink>
        <RouterLink to="/data">Data</RouterLink>
        <RouterLink to="/system">System</RouterLink>
      </nav>
      <div class="app-sidebar-footer">
        <div class="muted">Local application</div>
        <div class="muted">API: v{{ CLIENT_API_VERSION_HEADER }}</div>
      </div>
    </aside>

    <main class="app-main" tabindex="-1">
      <div v-for="notification in app.notifications" :key="notification.id" class="banner" :class="`banner-${notification.tone}`">
        <span>{{ notification.message }}</span>
        <button type="button" class="btn" @click="app.dismissNotification(notification.id)">Dismiss</button>
      </div>
      <RouterView />
    </main>
  </div>
</template>
