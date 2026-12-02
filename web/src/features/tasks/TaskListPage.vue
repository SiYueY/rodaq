<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue';
import { RouterLink, useRouter } from 'vue-router';
import { useI18n } from 'vue-i18n';
import { desiredStateLabel, enumLabel } from '../../i18n';
import { CLIENT_TIMEOUTS } from '../../api/client';
import type { PageData, TaskSummaryData } from '../../api/generated';
import { ApiFailure } from '../../api/errors';
import { usePolling } from '../../composables/usePolling';
import { useAppStore } from '../../composables/useApp';
import { useTaskMutation } from './useTaskMutation';
import StatusBadge from '../../components/StatusBadge.vue';
import FreshnessBadge from '../../components/FreshnessBadge.vue';
import ErrorPanel from '../../components/ErrorPanel.vue';
import DataTable, { type TableColumn } from '../../components/DataTable.vue';

const app = useAppStore();
const { t } = useI18n();
const router = useRouter();
const mutation = useTaskMutation();

const nowMs = ref(Date.now());
const cursorStack = ref<(string | undefined)[]>([undefined]);
const currentCursor = computed(() => cursorStack.value[cursorStack.value.length - 1]);

const showImport = ref(false);
const importRawText = ref('');
const importError = ref<ApiFailure | null>(null);

let clockTimer: ReturnType<typeof globalThis.setInterval> | null = null;

const tasksPoll = usePolling<PageData<TaskSummaryData>>({
  resourceKey: 'tasks.list',
  enabled: () => app.lifecycle === 'Ready',
  fetcher: (signal) =>
    app.api.request<PageData<TaskSummaryData>>({
      method: 'GET',
      path: '/api/tasks',
      query: { cursor: currentCursor.value, limit: '50' },
      timeoutMs: CLIENT_TIMEOUTS.query,
      signal,
    }),
  foregroundMs: 2_000,
  hiddenMs: 10_000,
  maxBackoffMs: 15_000,
  getFloorMs: () => app.pollingFloorMs,
});

const columns = computed<TableColumn[]>(() => [
  { key: 'name', label: t('tasks.taskId') },
  { key: 'cfg', label: t('tasks.configVersion') },
  { key: 'desired', label: t('tasks.desired') },
  { key: 'condition', label: t('tasks.executionCondition') },
  { key: 'op', label: t('tasks.currentOperation') },
  { key: 'impact', label: t('tasks.dataImpact') },
  { key: 'freshness', label: t('tasks.freshness') },
]);

const rows = computed(() => tasksPoll.state.data?.items ?? []);

function onFileSelected(ev: Event): void {
  const input = ev.target as HTMLInputElement;
  const file = input.files?.[0];
  if (!file) {
    return;
  }
  const reader = new FileReader();
  reader.onload = () => {
    if (typeof reader.result === 'string') {
      importRawText.value = reader.result;
    }
  };
  reader.readAsText(file, 'utf-8');
}

async function submitRawImport(): Promise<void> {
  importError.value = null;
  if (!importRawText.value.trim()) {
    importError.value = new ApiFailure({
      message: t('tasks.importEmpty'),
      httpStatus: null,
      requestId: null,
      retryAfterMs: null,
      apiError: null,
      kind: 'validation',
    });
    return;
  }
  try {
    JSON.parse(importRawText.value);
  } catch {
    importError.value = new ApiFailure({
      message: t('tasks.importInvalid'),
      httpStatus: null,
      requestId: null,
      retryAfterMs: null,
      apiError: null,
      kind: 'validation',
    });
    return;
  }
  const isCurrent = mutation.captureScope();
  try {
    const created = await mutation.submitCreateTask(importRawText.value);
    if (!isCurrent()) {
      return;
    }
    showImport.value = false;
    importRawText.value = '';
    await router.push(`/tasks/${encodeURIComponent(created.task_id)}`);
  } catch (err) {
    if (!isCurrent()) {
      return;
    }
    if (err instanceof ApiFailure) {
      importError.value = err;
    }
    tasksPoll.refreshNow();
  }
}

function nextPage(): void {
  const next = tasksPoll.state.data?.next_cursor;
  if (next) {
    cursorStack.value = [...cursorStack.value, next];
    tasksPoll.refreshNow();
  }
}

function prevPage(): void {
  if (cursorStack.value.length > 1) {
    cursorStack.value = cursorStack.value.slice(0, -1);
    tasksPoll.refreshNow();
  }
}

onMounted(() => {
  tasksPoll.start();
  clockTimer = globalThis.setInterval(() => {
    nowMs.value = Date.now();
  }, 1_000);
});

onBeforeUnmount(() => {
  mutation.reset();
  tasksPoll.stop();
  if (clockTimer !== null) {
    globalThis.clearInterval(clockTimer);
  }
});
</script>

<template>
  <section>
    <div class="page-header">
      <h1>{{ t('tasks.title') }}</h1>
      <div class="row-actions">
        <RouterLink to="/tasks/new" class="btn btn-primary">{{ t('tasks.create') }}</RouterLink>
        <button type="button" class="btn" @click="showImport = !showImport">
          {{ showImport ? t('tasks.closeImport') : t('tasks.importJson') }}
        </button>
        <button type="button" class="btn" @click="tasksPoll.refreshNow()">{{ t('common.refresh') }}</button>
      </div>
    </div>

    <article v-if="showImport" class="card">
      <h2 class="card-title">{{ t('tasks.importTitle') }}</h2>
      <p class="muted" style="margin: 0 0 10px 0; font-size: 0.85rem">
        {{ t('tasks.importHelp') }}
      </p>
      <ErrorPanel v-if="importError" :error="importError" :title="t('tasks.importRejected')" />
      <div v-if="mutation.outcomeUnknownMessage.value" class="banner banner-warning" role="status">
        <span>{{ mutation.outcomeUnknownMessage.value }}</span>
      </div>
      <div class="form-field">
        <label for="raw-import-file">{{ t('tasks.loadJsonFile') }}</label>
        <input id="raw-import-file" type="file" accept=".json,application/json" @change="onFileSelected" />
      </div>
      <div class="form-field">
        <label for="raw-import-json">{{ t('tasks.portableJson') }}</label>
        <textarea
          id="raw-import-json"
          v-model="importRawText"
          class="mono"
          rows="10"
          spellcheck="false"
        />
      </div>
      <div class="row-actions">
        <button
          type="button"
          class="btn btn-primary"
          :disabled="mutation.submitting.value"
          @click="submitRawImport"
        >
          {{ mutation.submitting.value ? t('tasks.importing') : t('tasks.submitImport') }}
        </button>
      </div>
    </article>

    <ErrorPanel v-if="tasksPoll.state.error" :error="tasksPoll.state.error" :title="t('tasks.loadFailed')" />

    <article class="card">
      <div class="row-actions" style="justify-content: flex-end; margin-bottom: 10px">
        <button type="button" class="btn" :disabled="cursorStack.length <= 1" @click="prevPage">
          {{ t('common.previousPage') }}
        </button>
        <button
          type="button"
          class="btn"
          :disabled="!tasksPoll.state.data?.has_more"
          @click="nextPage"
        >
          {{ t('common.nextPage') }}
        </button>
      </div>

      <DataTable
        :columns="columns"
        :rows="rows"
        :row-key="(r) => r.task_id"
        :empty-text="t('tasks.empty')"
      >
        <template #row="{ row }">
          <td>
            <RouterLink :to="`/tasks/${encodeURIComponent(row.task_id)}`">
              <strong>{{ row.name || row.task_id }}</strong>
            </RouterLink>
            <div class="mono muted">{{ row.task_id }}</div>
          </td>
          <td class="mono">{{ row.config_version.slice(0, 12) }}</td>
          <td><StatusBadge :label="desiredStateLabel(row.desired_state)" tone="info" /></td>
          <td>
            <StatusBadge
              :label="enumLabel(row.execution_condition)"
              :tone="row.execution_condition === 'active' ? 'success' : row.execution_condition === 'failed' ? 'danger' : 'warning'"
            />
          </td>
          <td class="mono">
            <RouterLink
              v-if="row.execution_condition === 'failed' && row.current_operation_id"
              :to="`/tasks/${encodeURIComponent(row.task_id)}?tab=operations`"
            >{{ t('tasks.failureDetails') }}</RouterLink>
            <span v-else>{{ row.current_operation_id ?? '—' }}</span>
          </td>
          <td>
            <StatusBadge
              :label="enumLabel(row.data_impact)"
              :tone="row.data_impact === 'none' ? 'neutral' : 'danger'"
            />
          </td>
          <td>
            <FreshnessBadge
              :freshness="tasksPoll.state.phase === 'stale' ? 'stale' : row.freshness.state"
              :server-age-ms="row.freshness.age_ms"
              :received-at-ms="tasksPoll.state.receivedAt"
              :now-ms="nowMs"
            />
          </td>
        </template>
      </DataTable>
    </article>
  </section>
</template>
