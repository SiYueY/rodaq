<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue';
import { useI18n } from 'vue-i18n';
import { enumLabel } from '../../i18n';
import { CLIENT_TIMEOUTS } from '../../api/client';
import type { SystemData } from '../../api/generated';
import { usePolling } from '../../composables/usePolling';
import { useAppStore } from '../../composables/useApp';
import { formatIecBytes } from '../../format/decimal';
import { formatDurationMs, formatTimestampUtc } from '../../format/time';
import StatusBadge from '../../components/StatusBadge.vue';
import FreshnessBadge from '../../components/FreshnessBadge.vue';
import ErrorPanel from '../../components/ErrorPanel.vue';
import DataTable, { type TableColumn } from '../../components/DataTable.vue';

const app = useAppStore();
const { t } = useI18n();
const nowMs = ref(Date.now());
let clockTimer: ReturnType<typeof globalThis.setInterval> | null = null;

const systemPoll = usePolling<SystemData>({
  resourceKey: 'system.runtime',
  enabled: () => app.lifecycle === 'Ready',
  fetcher: async (signal) => {
    const sys = await app.api.request<SystemData>({
      method: 'GET',
      path: '/api/system',
      timeoutMs: CLIENT_TIMEOUTS.system,
      signal,
    });
    app.updateServerPhaseFromSystem(sys);
    return sys;
  },
  foregroundMs: 2_000,
  hiddenMs: 10_000,
  maxBackoffMs: 15_000,
  getFloorMs: () => app.pollingFloorMs,
});

const system = computed(() => systemPoll.state.data ?? app.systemSnapshot);
const caps = computed(() => app.capabilities);

const volumeCols = computed<TableColumn[]>(() => [
  { key: 'name', label: t('system.volume') },
  { key: 'pressure', label: t('system.pressure') },
  { key: 'free', label: t('system.freeBytes'), numeric: true },
  { key: 'total', label: t('system.totalBytes'), numeric: true },
]);

const backendCols = computed<TableColumn[]>(() => [
  { key: 'plugin', label: t('system.pluginId') },
  { key: 'version', label: t('system.exactVersion') },
  { key: 'role', label: t('system.role') },
  { key: 'installed', label: t('system.installed') },
  { key: 'allowed', label: t('system.allowed') },
  { key: 'support', label: t('system.supportStatus') },
  { key: 'qualification', label: t('system.qualificationStatus') },
]);

const profileCols = computed<TableColumn[]>(() => [
  { key: 'name', label: t('system.profile') },
  { key: 'seg', label: t('system.maxSegmentBytes'), numeric: true },
  { key: 'streams', label: t('system.maxStreams'), numeric: true },
]);

onMounted(() => {
  systemPoll.start();
  if (app.lifecycle === 'Ready' && !app.capabilities) {
    void app.refreshCapabilities();
  }
  clockTimer = globalThis.setInterval(() => {
    nowMs.value = Date.now();
  }, 1_000);
});

onBeforeUnmount(() => {
  systemPoll.stop();
  if (clockTimer !== null) {
    globalThis.clearInterval(clockTimer);
  }
});
</script>

<template>
  <section>
    <div class="page-header">
      <h1>{{ t('system.title') }}</h1>
      <div class="row-actions">
        <button type="button" class="btn" @click="systemPoll.refreshNow()">{{ t('system.refreshRuntime') }}</button>
        <button
          type="button"
          class="btn"
          :disabled="app.lifecycle !== 'Ready'"
          @click="app.refreshCapabilities()"
        >
          {{ t('system.refreshCapabilities') }}
        </button>
      </div>
    </div>

    <ErrorPanel v-if="systemPoll.state.error" :error="systemPoll.state.error" :title="t('system.runtimeError')" />

    <article class="card">
      <h2 class="card-title">{{ t('system.runtimeHealth') }}</h2>
      <div v-if="!system" class="skeleton" aria-hidden="true" />
      <div v-else class="grid-2">
        <div>
          <div class="muted">{{ t('system.serverCore') }}</div>
          <div class="row-actions" style="margin-top: 6px">
            <StatusBadge
              :label="enumLabel(system.server_phase)"
              :tone="system.server_phase === 'ready' ? 'success' : 'warning'"
            />
            <StatusBadge
              :label="system.core_ready ? t('overview.coreReady') : t('overview.coreNotReady')"
              :tone="system.core_ready ? 'success' : 'warning'"
            />
            <FreshnessBadge
              :freshness="systemPoll.state.phase === 'stale' ? 'stale' : system.freshness.state"
              :server-age-ms="system.freshness.age_ms"
              :received-at-ms="systemPoll.state.receivedAt"
              :now-ms="nowMs"
            />
          </div>
          <div class="muted mono" style="margin-top: 6px">
            {{ t('system.captured', { time: formatTimestampUtc(system.captured_at) }) }}
          </div>
        </div>
        <div>
          <div class="muted">{{ t('system.resourcesBacklog') }}</div>
          <div style="margin-top: 6px">
            {{ t('system.cpuCores') }}: <strong class="mono">{{ system.resources.cpu_cores.toFixed(2) }}</strong>
            · RSS: <strong class="mono">{{ formatIecBytes(system.resources.rss_bytes) }}</strong>
          </div>
          <div>
            {{ t('system.threads') }}: <strong class="mono">{{ system.resources.threads }}</strong>
            · FDs: <strong class="mono">{{ system.resources.open_fds }}</strong>
            · {{ t('system.downloads') }}: <strong class="mono">{{ system.backlog.active_downloads }}</strong>
            · {{ t('system.pendingCommits') }}: <strong class="mono">{{ system.backlog.commit_items }}</strong>
          </div>
        </div>
      </div>
    </article>

    <article v-if="system" class="card">
      <h2 class="card-title">{{ t('system.pendingDeletes') }}</h2>
      <div>{{ system.backlog.pending_deletes }} · {{ formatIecBytes(system.backlog.pending_delete_bytes) }}</div>
      <p v-if="system.backlog.delete_failure" role="status" class="muted">
        {{ system.backlog.delete_failure.code }}: {{ system.backlog.delete_failure.message }}
      </p>
    </article>

    <article class="card">
      <h2 class="card-title">{{ t('system.volumes') }}</h2>
      <DataTable
        :columns="volumeCols"
        :rows="system?.volumes ?? []"
        :row-key="(v) => v.name"
        :empty-text="t('system.noVolumes')"
      >
        <template #row="{ row }">
          <td><strong>{{ row.name }}</strong></td>
          <td>
            <StatusBadge
              :label="enumLabel(row.pressure)"
              :tone="row.pressure === 'normal' ? 'success' : row.pressure === 'low' ? 'warning' : 'danger'"
            />
          </td>
          <td class="num">{{ formatIecBytes(row.free_bytes) }}</td>
          <td class="num">{{ formatIecBytes(row.total_bytes) }}</td>
        </template>
      </DataTable>
    </article>

    <article class="card">
      <div class="row-actions" style="justify-content: space-between; margin-bottom: 8px">
        <h2 class="card-title" style="margin: 0">{{ t('system.backendCapabilities') }}</h2>
        <span v-if="caps" class="mono muted">{{ t('system.appVersion', { version: caps.application_version }) }}</span>
      </div>
      <p class="muted" style="margin: 0 0 10px 0; font-size: 0.85rem">
        {{ t('system.backendHelp') }}
      </p>
      <DataTable
        :columns="backendCols"
        :rows="caps?.backends ?? []"
        :row-key="(b) => `${b.plugin_id}@${b.plugin_version}`"
        :empty-text="t('system.capabilitiesUnavailable')"
      >
        <template #row="{ row }">
          <td class="mono">{{ row.plugin_id }}</td>
          <td class="mono">{{ row.plugin_version }}</td>
          <td>{{ enumLabel(row.role) }}</td>
          <td>
            <StatusBadge :label="row.installed ? t('system.installed') : t('system.notInstalled')" :tone="row.installed ? 'info' : 'neutral'" />
          </td>
          <td>
            <StatusBadge :label="row.allowed ? t('system.allowed') : t('system.denied')" :tone="row.allowed ? 'success' : 'neutral'" />
          </td>
          <td>
            <StatusBadge
              :label="enumLabel(row.support_status)"
              :tone="row.support_status === 'required' ? 'info' : row.support_status === 'qualified_candidate' ? 'warning' : 'neutral'"
            />
          </td>
          <td>
            <StatusBadge
              :label="enumLabel(row.qualification_status)"
              :tone="row.qualification_status === 'qualified' ? 'success' : 'warning'"
            />
          </td>
        </template>
      </DataTable>
    </article>

    <article v-if="caps" class="card">
      <h2 class="card-title">{{ t('system.profilesLimits') }}</h2>
      <DataTable
        :columns="profileCols"
        :rows="caps.resource_profiles"
        :row-key="(p) => p.name"
      >
        <template #row="{ row }">
          <td><strong>{{ row.name }}</strong></td>
          <td class="num">{{ formatIecBytes(row.max_segment_physical_bytes) }}</td>
          <td class="num">{{ row.max_streams_per_pipeline }}</td>
        </template>
      </DataTable>
      <div class="muted mono" style="margin-top: 10px">
        max_request_body_bytes={{ caps.api_limits.max_request_body_bytes }} ·
        max_page_size={{ caps.api_limits.max_page_size }} ·
        polling_floor={{ formatDurationMs(caps.api_limits.recommended_polling_floor_ms) }}
      </div>
    </article>
  </section>
</template>
