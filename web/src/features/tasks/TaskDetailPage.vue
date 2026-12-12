<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue';
import { RouterLink, useRoute, useRouter } from 'vue-router';
import { useI18n } from 'vue-i18n';
import { desiredStateLabel, enumLabel } from '../../i18n';
import { CLIENT_TIMEOUTS } from '../../api/client';
import type {
  OperationData,
  OperationKind,
  OperationPageData,
  TaskData,
  TaskRuntimeData,
} from '../../api/generated';
import { isTerminalOperationState } from '../../api/types';
import { usePolling } from '../../composables/usePolling';
import { useRequest } from '../../composables/useRequest';
import { useAppStore } from '../../composables/useApp';
import { formatTimestampUtc } from '../../format/time';
import { useTaskMutation } from './useTaskMutation';
import { serializePortableConfig } from './taskEditorModel';
import type { PortableTaskConfig } from '../../api/generated';
import StatusBadge from '../../components/StatusBadge.vue';
import FreshnessBadge from '../../components/FreshnessBadge.vue';
import ErrorPanel from '../../components/ErrorPanel.vue';
import TaskControlPanel from './TaskControlPanel.vue';
import PipelineRuntimePanel from './runtime/PipelineRuntimePanel.vue';
import StreamRuntimeTable from './runtime/StreamRuntimeTable.vue';
import OperationTable from './operations/OperationTable.vue';
import DataPage from '../data/DataPage.vue';

type TabKey = 'overview' | 'streams' | 'operations' | 'configuration' | 'data';

const route = useRoute();
const router = useRouter();
const app = useAppStore();
const { t } = useI18n();
const mutation = useTaskMutation();

const taskId = computed(() => String(route.params.taskId ?? ''));
const activeTab = computed<TabKey>(() => {
  const q = String(route.query.tab ?? 'overview');
  if (q === 'streams' || q === 'operations' || q === 'configuration' || q === 'data') {
    return q;
  }
  return 'overview';
});

const nowMs = ref(Date.now());
const opCursorStack = ref<(string | undefined)[]>([undefined]);
const opCursor = computed(() => opCursorStack.value[opCursorStack.value.length - 1]);
const activePendingOpId = ref<string | null>(null);

let clockTimer: ReturnType<typeof globalThis.setInterval> | null = null;

const taskPoll = usePolling<TaskData>({
  resourceKey: 'task.detail',
  enabled: () => app.lifecycle === 'Ready' && taskId.value.length > 0,
  fetcher: (signal) =>
    app.api.request<TaskData>({
      method: 'GET',
      path: `/api/tasks/${encodeURIComponent(taskId.value)}`,
      timeoutMs: CLIENT_TIMEOUTS.query,
      signal,
    }),
  foregroundMs: 1_000,
  hiddenMs: 5_000,
  maxBackoffMs: 10_000,
  getFloorMs: () => app.pollingFloorMs,
});

const runtimePoll = usePolling<TaskRuntimeData>({
  resourceKey: 'task.runtime',
  enabled: () => app.lifecycle === 'Ready' && taskId.value.length > 0,
  fetcher: (signal) =>
    app.api.request<TaskRuntimeData>({
      method: 'GET',
      path: `/api/tasks/${encodeURIComponent(taskId.value)}/runtime`,
      timeoutMs: CLIENT_TIMEOUTS.query,
      signal,
    }),
  foregroundMs: 1_000,
  hiddenMs: 5_000,
  maxBackoffMs: 10_000,
  getFloorMs: () => app.pollingFloorMs,
});

// Strictly match current route taskId so route A -> B transitions NEVER expose A's stale snapshot
// or permit sending mutations against A before B's snapshot arrives (Web §2.3, WEB-E2E-005).
const task = computed(() =>
  taskPoll.state.data && taskPoll.state.data.task_id === taskId.value ? taskPoll.state.data : null,
);
const runtime = computed(() =>
  runtimePoll.state.data && runtimePoll.state.data.task_id === taskId.value
    ? runtimePoll.state.data
    : null,
);

const trackedOpId = computed(() => activePendingOpId.value ?? task.value?.current_operation_id ?? null);

const currentOpPoll = usePolling<OperationData>({
  resourceKey: 'task.current_op',
  enabled: () =>
    app.lifecycle === 'Ready' && task.value !== null && trackedOpId.value !== null,
  fetcher: async (signal) => {
    const targetTaskId = taskId.value;
    const isCurrent = mutation.captureScope();
    const op = await app.api.request<OperationData>({
      method: 'GET',
      path: `/api/tasks/${encodeURIComponent(targetTaskId)}/operations/${encodeURIComponent(trackedOpId.value!)}`,
      timeoutMs: CLIENT_TIMEOUTS.query,
      signal,
    });
    if (!signal.aborted && isCurrent() && isTerminalOperationState(op.state)) {
      if (activePendingOpId.value === op.operation_id) {
        activePendingOpId.value = null;
      }
      taskPoll.refreshNow();
      runtimePoll.refreshNow();
      if (activeTab.value === 'operations') {
        void opsReq.refresh();
      }
    }
    return op;
  },
  foregroundMs: 500,
  hiddenMs: 5_000,
  maxBackoffMs: 10_000,
  getFloorMs: () => app.pollingFloorMs,
});

const currentOperation = computed(() => {
  const op = currentOpPoll.state.data;
  return op && op.task_id === taskId.value && op.operation_id === trackedOpId.value ? op : null;
});

const opsReq = useRequest<OperationPageData>((signal) =>
  app.api.request<OperationPageData>({
    method: 'GET',
    path: `/api/tasks/${encodeURIComponent(taskId.value)}/operations`,
    query: { cursor: opCursor.value, limit: '50' },
    timeoutMs: CLIENT_TIMEOUTS.query,
    signal,
  }),
);

const configReq = useRequest((signal) =>
  app.api.requestRawConfig(`/api/tasks/${encodeURIComponent(taskId.value)}/config`, signal),
);

const isTaskNotFound = computed(
  () => taskPoll.state.error?.httpStatus === 404 && task.value === null,
);

function setTab(tab: TabKey): void {
  void router.replace({ query: { ...route.query, tab } });
  if (tab === 'operations') {
    void opsReq.run();
  } else if (tab === 'configuration') {
    void configReq.run();
  }
}

async function handleOperate(kind: OperationKind): Promise<void> {
  if (!task.value || task.value.task_id !== taskId.value) {
    return;
  }
  const isCurrent = mutation.captureScope();
  try {
    const accepted = await mutation.submitOperation(
      task.value.task_id,
      kind,
      task.value.control_generation,
    );
    if (!isCurrent()) {
      return;
    }
    // HTTP 202 NEVER overwrites server Task state — only tracks accepted Operation ID.
    activePendingOpId.value = accepted.operation_id;
    currentOpPoll.refreshNow();
    taskPoll.refreshNow();
    if (activeTab.value === 'operations') {
      void opsReq.refresh();
    }
  } catch {
    if (!isCurrent()) {
      return;
    }
    // On unknown outcome (504/network) or conflict, immediately refresh authoritative Server state.
    taskPoll.refreshNow();
    runtimePoll.refreshNow();
    if (activeTab.value === 'operations') {
      void opsReq.refresh();
    }
  }
}

function downloadConfigExport(): void {
  if (!configReq.state.data || !task.value) {
    return;
  }
  const blob = new Blob([serializePortableConfig(JSON.parse(configReq.state.data.rawJson) as PortableTaskConfig)], { type: 'application/json' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = `${task.value.name || task.value.task_id}.task.json`;
  document.body.appendChild(a);
  a.click();
  document.body.removeChild(a);
  URL.revokeObjectURL(url);
}

function nextOpsPage(): void {
  const next = opsReq.state.data?.next_cursor;
  if (next) {
    opCursorStack.value = [...opCursorStack.value, next];
    void opsReq.run();
  }
}

function prevOpsPage(): void {
  if (opCursorStack.value.length > 1) {
    opCursorStack.value = opCursorStack.value.slice(0, -1);
    void opsReq.run();
  }
}

watch(taskId, () => {
  taskPoll.reset();
  runtimePoll.reset();
  currentOpPoll.reset();
  opsReq.abort();
  configReq.abort();
  mutation.reset();
  activePendingOpId.value = null;
  opCursorStack.value = [undefined];
  taskPoll.start();
  runtimePoll.start();
  currentOpPoll.start();
  if (activeTab.value === 'operations') {
    void opsReq.run();
  } else if (activeTab.value === 'configuration') {
    void configReq.run();
  }
}, { flush: 'sync' });

onMounted(() => {
  taskPoll.start();
  runtimePoll.start();
  currentOpPoll.start();
  if (activeTab.value === 'operations') {
    void opsReq.run();
  } else if (activeTab.value === 'configuration') {
    void configReq.run();
  }
  clockTimer = globalThis.setInterval(() => {
    nowMs.value = Date.now();
  }, 1_000);
});

onBeforeUnmount(() => {
  mutation.reset();
  taskPoll.stop();
  runtimePoll.stop();
  currentOpPoll.stop();
  opsReq.abort();
  configReq.abort();
  if (clockTimer !== null) {
    globalThis.clearInterval(clockTimer);
  }
});
</script>

<template>
  <section v-if="isTaskNotFound" class="card" role="alert">
    <h1>{{ t('taskDetail.notFoundTitle') }}</h1>
    <p>{{ t('taskDetail.notFoundBody', { taskId }) }}</p>
    <RouterLink to="/tasks" class="btn">{{ t('taskDetail.backToTasks') }}</RouterLink>
  </section>

  <section v-else>
    <div class="page-header">
      <div>
        <h1>{{ task?.name || taskId }}</h1>
        <div class="mono muted">{{ taskId }}</div>
      </div>
      <div class="row-actions">
        <RouterLink to="/tasks" class="btn">{{ t('taskDetail.allTasks') }}</RouterLink>
        <button type="button" class="btn" @click="taskPoll.refreshNow(); runtimePoll.refreshNow()">
          {{ t('common.refresh') }}
        </button>
      </div>
    </div>

    <ErrorPanel v-if="taskPoll.state.error" :error="taskPoll.state.error" :title="t('taskDetail.snapshotError')" />
    <ErrorPanel v-if="mutation.lastError.value" :error="mutation.lastError.value" :title="t('taskDetail.controlError')" />
    <div v-if="mutation.outcomeUnknownMessage.value" class="banner banner-warning" role="status">
      <span>{{ mutation.outcomeUnknownMessage.value }}</span>
      <button type="button" class="btn" @click="taskPoll.refreshNow(); runtimePoll.refreshNow()">
        {{ t('common.refreshNow') }}
      </button>
    </div>

    <article v-if="!task" class="card">
      <p class="muted">{{ t('taskDetail.loading', { taskId }) }}</p>
      <div class="skeleton" aria-hidden="true" />
    </article>

    <article v-else class="card" data-testid="task-header">
      <div class="grid-4">
        <div>
          <div class="muted" style="font-size: 0.8rem">{{ t('taskDetail.desiredState') }}</div>
          <div style="margin-top: 4px">
            <StatusBadge :label="desiredStateLabel(task.desired_state)" tone="info" />
          </div>
        </div>
        <div>
          <div class="muted" style="font-size: 0.8rem">{{ t('taskDetail.executionCondition') }}</div>
          <div style="margin-top: 4px">
            <StatusBadge
              :label="enumLabel(task.execution_condition)"
              :tone="task.execution_condition === 'active' ? 'success' : task.execution_condition === 'failed' ? 'danger' : 'warning'"
            />
          </div>
        </div>
        <div>
          <div class="muted" style="font-size: 0.8rem">{{ t('taskDetail.currentOperation') }}</div>
          <div style="margin-top: 4px">
            <template v-if="currentOperation">
              <StatusBadge
                :label="`${enumLabel(currentOperation.kind)}: ${enumLabel(currentOperation.state)}`"
                :tone="currentOperation.state === 'succeeded' ? 'success' : currentOperation.state === 'failed' ? 'danger' : 'info'"
              />
            </template>
            <template v-else-if="trackedOpId">
              <StatusBadge :label="t('taskDetail.acceptedTracking')" tone="info" />
            </template>
            <span v-else class="muted">{{ t('taskDetail.noneActive') }}</span>
          </div>
        </div>
        <div>
          <div class="muted" style="font-size: 0.8rem">{{ t('taskDetail.dataImpactFreshness') }}</div>
          <div class="row-actions" style="margin-top: 4px">
            <StatusBadge
              :label="enumLabel(task.data_impact)"
              :tone="task.data_impact === 'none' ? 'neutral' : 'danger'"
            />
            <FreshnessBadge
              :freshness="taskPoll.state.phase === 'stale' ? 'stale' : task.freshness.state"
              :server-age-ms="task.freshness.age_ms"
              :received-at-ms="taskPoll.state.receivedAt"
              :now-ms="nowMs"
            />
          </div>
        </div>
      </div>
      <div class="muted mono" style="margin-top: 10px">
        config_version={{ task.config_version.slice(0, 16) }} ·
        control_generation={{ task.control_generation }} ·
        captured={{ formatTimestampUtc(task.captured_at) }}
      </div>
    </article>

    <section
      v-if="currentOperation && (currentOperation.state === 'failed' || currentOperation.state === 'partially_succeeded')"
      class="card"
      role="alert"
      data-testid="operation-failure"
    >
      <strong>{{ t('taskDetail.operationFailure') }}</strong>
      <p>{{ currentOperation.message || t('taskDetail.noFailureMessage') }}</p>
      <p class="muted">{{ enumLabel(currentOperation.failure_domain ?? 'none') }} · {{ enumLabel(currentOperation.retryability ?? 'none') }}</p>
    </section>

    <TaskControlPanel
      v-if="task"
      :task="task"
      :busy="mutation.submitting.value"
      @operate="handleOperate"
    />

    <nav class="tabs" role="tablist" :aria-label="t('taskDetail.sections')">
      <button
        type="button"
        role="tab"
        :aria-selected="activeTab === 'overview'"
        class="tab-btn"
        :class="{ active: activeTab === 'overview' }"
        @click="setTab('overview')"
      >
        {{ t('taskDetail.overview') }}
      </button>
      <button
        type="button"
        role="tab"
        :aria-selected="activeTab === 'streams'"
        class="tab-btn"
        :class="{ active: activeTab === 'streams' }"
        @click="setTab('streams')"
      >
        {{ t('taskDetail.streams') }}
      </button>
      <button
        type="button"
        role="tab"
        :aria-selected="activeTab === 'operations'"
        class="tab-btn"
        :class="{ active: activeTab === 'operations' }"
        @click="setTab('operations')"
      >
        {{ t('taskDetail.operations') }}
      </button>
      <button
        type="button"
        role="tab"
        :aria-selected="activeTab === 'configuration'"
        class="tab-btn"
        :class="{ active: activeTab === 'configuration' }"
        @click="setTab('configuration')"
      >
        {{ t('taskDetail.configuration') }}
      </button>
      <button
        type="button"
        role="tab"
        :aria-selected="activeTab === 'data'"
        class="tab-btn"
        :class="{ active: activeTab === 'data' }"
        @click="setTab('data')"
      >
        {{ t('taskDetail.data') }}
      </button>
    </nav>

    <ErrorPanel
      v-if="runtimePoll.state.error && (activeTab === 'overview' || activeTab === 'streams')"
      :error="runtimePoll.state.error"
      :title="t('taskDetail.runtimeError')"
    />

    <template v-if="activeTab === 'overview'">
      <PipelineRuntimePanel
        :pipelines="runtime?.pipelines ?? []"
        :stale="runtimePoll.state.phase === 'stale' || runtime?.freshness.state === 'stale'"
      />
    </template>

    <template v-else-if="activeTab === 'streams'">
      <PipelineRuntimePanel
        :pipelines="runtime?.pipelines ?? []"
        :stale="runtimePoll.state.phase === 'stale' || runtime?.freshness.state === 'stale'"
      />
      <StreamRuntimeTable
        :pipelines="runtime?.pipelines ?? []"
        :stale="runtimePoll.state.phase === 'stale' || runtime?.freshness.state === 'stale'"
      />
    </template>

    <template v-else-if="activeTab === 'operations'">
      <OperationTable
        :task-id="taskId"
        :page="opsReq.state.data"
        :has-prev="opCursorStack.length > 1"
        :error="opsReq.state.error"
        @prev-page="prevOpsPage"
        @next-page="nextOpsPage"
        @refresh="opsReq.refresh()"
      />
    </template>

    <template v-else-if="activeTab === 'configuration'">
      <article class="card">
        <div class="row-actions" style="justify-content: space-between; margin-bottom: 10px">
          <h2 class="card-title" style="margin: 0">{{ t('taskDetail.activeConfig') }}</h2>
          <div class="row-actions">
            <button
              type="button"
              class="btn"
              :disabled="!configReq.state.data"
              @click="downloadConfigExport"
            >
              {{ t('taskDetail.exportConfig') }}
            </button>
            <RouterLink
              v-if="task?.desired_state === 'stopped' && task?.execution_condition === 'idle'"
              :to="`/tasks/${encodeURIComponent(taskId)}/config`"
              class="btn btn-primary"
            >
              {{ t('taskDetail.configure') }}
            </RouterLink>
          </div>
        </div>
        <ErrorPanel v-if="configReq.state.error" :error="configReq.state.error" :title="t('taskDetail.configLoadError')" />
        <pre v-if="configReq.state.data" class="mono" style="overflow-x: auto; background: var(--bg-subtle); padding: 12px; border-radius: 4px">{{ configReq.state.data.rawJson }}</pre>
      </article>
    </template>

    <template v-else-if="activeTab === 'data'">
      <DataPage :fixed-task-id="taskId" />
    </template>
  </section>
</template>
