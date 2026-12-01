<script setup lang="ts">
import { onMounted } from 'vue';
import { RouterLink, RouterView } from 'vue-router';
import { useI18n } from 'vue-i18n';
import { useAppStore } from './composables/useApp';
import StatusBadge from './components/StatusBadge.vue';
import LanguageSelect from './components/LanguageSelect.vue';
import { CLIENT_API_VERSION_HEADER } from './api/client';

const app = useAppStore();
const { t } = useI18n();

onMounted(() => {
  void app.bootstrap();
});
</script>

<template>
  <div v-if="app.lifecycle === 'Bootstrapping'" style="padding: 48px; max-width: 560px; margin: 0 auto">
    <div class="row-actions" style="justify-content: flex-end; margin-bottom: 12px"><LanguageSelect /></div>
    <section class="card">
      <h1>{{ t('app.title') }}</h1>
      <p class="muted">{{ t('app.connecting') }}</p>
      <div class="skeleton" aria-hidden="true" />
    </section>
  </div>

  <div
    v-else-if="app.lifecycle === 'ApiIncompatible'"
    style="padding: 48px; max-width: 640px; margin: 0 auto"
  >
    <div class="row-actions" style="justify-content: flex-end; margin-bottom: 12px"><LanguageSelect /></div>
    <section class="card" role="alert">
      <h1>{{ t('app.incompatibleTitle') }}</h1>
      <p>{{ app.incompatibleReason ?? t('app.incompatibleDefault') }}</p>
      <p class="muted">{{ t('app.incompatibleHelp') }}</p>
      <button type="button" class="btn btn-primary" @click="app.bootstrap()">{{ t('app.retryProbe') }}</button>
    </section>
  </div>

  <div
    v-else-if="app.lifecycle === 'ServerUnavailable'"
    style="padding: 48px; max-width: 560px; margin: 0 auto"
  >
    <div class="row-actions" style="justify-content: flex-end; margin-bottom: 12px"><LanguageSelect /></div>
    <section class="card" role="alert">
      <h1>{{ t('app.unavailableTitle') }}</h1>
      <p>{{ app.lastError?.message ?? t('app.unavailableDefault') }}</p>
      <button type="button" class="btn btn-primary" @click="app.bootstrap()">{{ t('app.retryConnection') }}</button>
    </section>
  </div>

  <div v-else class="app-shell">
    <aside class="app-sidebar" :aria-label="t('app.primaryNavigation')">
      <div class="app-brand">
        <span>RoDAQ</span>
        <StatusBadge
          :label="app.serverPhase ?? t('common.unknown')"
          :tone="app.serverPhase === 'ready' ? 'success' : 'warning'"
        />
      </div>
      <nav class="app-nav">
        <RouterLink to="/">{{ t('nav.overview') }}</RouterLink>
        <RouterLink to="/tasks">{{ t('nav.tasks') }}</RouterLink>
        <RouterLink to="/data">{{ t('nav.data') }}</RouterLink>
        <RouterLink to="/system">{{ t('nav.system') }}</RouterLink>
      </nav>
      <div class="app-sidebar-footer">
        <LanguageSelect />
        <div class="muted">{{ t('app.localApplication') }}</div>
        <div class="muted">API: v{{ CLIENT_API_VERSION_HEADER }}</div>
      </div>
    </aside>

    <main class="app-main" tabindex="-1">
      <div
        v-for="notification in app.notifications"
        :key="notification.id"
        class="banner"
        :class="`banner-${notification.tone}`"
      >
        <span>{{ notification.message }}</span>
        <button type="button" class="btn" @click="app.dismissNotification(notification.id)">{{ t('common.dismiss') }}</button>
      </div>
      <RouterView />
    </main>
  </div>
</template>
