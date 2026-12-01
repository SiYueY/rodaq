<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue';
import { useI18n } from 'vue-i18n';
import { enumLabel } from '../../i18n';
import { CLIENT_TIMEOUTS } from '../../api/client';
import type { DataInfo, DataSummary, PageData } from '../../api/generated';
import { useRequest } from '../../composables/useRequest';
import { useAppStore } from '../../composables/useApp';
import { formatIecBytes } from '../../format/decimal';
import { formatDurationMs, formatTimestampUtc } from '../../format/time';
import StatusBadge from '../../components/StatusBadge.vue';
import ErrorPanel from '../../components/ErrorPanel.vue';
import DataTable, { type TableColumn } from '../../components/DataTable.vue';
import DataDetailPanel from './DataDetailPanel.vue';

const props = defineProps<{
  fixedTaskId?: string;
}>();

const app = useAppStore();
const { t } = useI18n();

const taskIdFilter = ref(props.fixedTaskId ?? '');
const pipelineIdFilter = ref('');
const formatFilter = ref('');
const timeMode = ref<'committed_wall' | 'recording_local'>('committed_wall');
const fromFilter = ref('');
const toFilter = ref('');

const cursorStack = ref<(string | undefined)[]>([undefined]);
const currentCursor = computed(() => cursorStack.value[cursorStack.value.length - 1]);
const selectedDataId = ref<string | null>(null);

const listReq = useRequest<PageData<DataSummary>>((signal) => {
  const query: Record<string, string | undefined> = {
    cursor: currentCursor.value,
    limit: '50',
    task_id: props.fixedTaskId ?? (taskIdFilter.value.trim() || undefined),
    pipeline_id: pipelineIdFilter.value.trim() || undefined,
    format: formatFilter.value.trim() || undefined,
  };
  if (timeMode.value === 'committed_wall') {
    query.committed_begin = fromFilter.value.trim() || undefined;
    query.committed_end = toFilter.value.trim() || undefined;
  } else {
    query.recording_begin = fromFilter.value.trim() || undefined;
    query.recording_end = toFilter.value.trim() || undefined;
  }
  return app.api.request<PageData<DataSummary>>({
    method: 'GET',
    path: '/api/data',
    query,
    timeoutMs: CLIENT_TIMEOUTS.query,
    signal,
  });
});

const detailReq = useRequest<DataInfo>((signal) => {
  if (!selectedDataId.value) {
    return Promise.reject(new Error('No data selected'));
  }
  return app.api.request<DataInfo>({
    method: 'GET',
    path: `/api/data/${encodeURIComponent(selectedDataId.value)}`,
    timeoutMs: CLIENT_TIMEOUTS.query,
    signal,
  });
});

const columns = computed<TableColumn[]>(() => [
  { key: 'id', label: t('data.dataId') },
  { key: 'task', label: t('data.taskPipeline') },
  { key: 'committed', label: t('data.committedAt') },
  { key: 'range', label: t('data.recordingRange') },
  { key: 'format', label: t('data.format') },
  { key: 'logical', label: t('data.logicalBytes'), numeric: true },
  { key: 'physical', label: t('data.physicalBytes'), numeric: true },
  { key: 'impact', label: t('data.dataImpact') },
]);

function applyFilters(): void {
  cursorStack.value = [undefined];
  selectedDataId.value = null;
  void listReq.run();
}

function selectData(id: string): void {
  selectedDataId.value = id;
  void detailReq.run();
}

function nextPage(): void {
  const next = listReq.state.data?.next_cursor;
  if (next) {
    cursorStack.value = [...cursorStack.value, next];
    void listReq.run();
  }
}

function prevPage(): void {
  if (cursorStack.value.length > 1) {
    cursorStack.value = cursorStack.value.slice(0, -1);
    void listReq.run();
  }
}

watch(
  () => props.fixedTaskId,
  (next) => {
    taskIdFilter.value = next ?? '';
    applyFilters();
  },
);

onMounted(() => {
  void listReq.run();
});

onBeforeUnmount(() => {
  listReq.abort();
  detailReq.abort();
});
</script>

<template>
  <section>
    <div v-if="!fixedTaskId" class="page-header">
      <h1>{{ t('data.title') }}</h1>
      <button type="button" class="btn" @click="listReq.refresh()">{{ t('common.refresh') }}</button>
    </div>

    <article class="card">
      <form class="grid-4" @submit.prevent="applyFilters">
        <div v-if="!fixedTaskId" class="form-field" style="margin-bottom: 0">
          <label for="data-task-filter">{{ t('data.taskId') }}</label>
          <input id="data-task-filter" v-model="taskIdFilter" type="text" :placeholder="t('data.optionalTaskUuid')" />
        </div>
        <div class="form-field" style="margin-bottom: 0">
          <label for="data-pipe-filter">{{ t('data.pipelineId') }}</label>
          <input id="data-pipe-filter" v-model="pipelineIdFilter" type="text" :placeholder="t('data.decimalId')" />
        </div>
        <div class="form-field" style="margin-bottom: 0">
          <label for="data-fmt-filter">{{ t('data.format') }}</label>
          <input id="data-fmt-filter" v-model="formatFilter" type="text" :placeholder="t('data.formatPlaceholder')" />
        </div>
        <div class="form-field" style="margin-bottom: 0">
          <label for="data-time-mode">{{ t('data.timeFilter') }}</label>
          <select id="data-time-mode" v-model="timeMode">
            <option value="committed_wall">{{ t('data.committedWall') }}</option>
            <option value="recording_local">{{ t('data.recordingLocal') }}</option>
          </select>
        </div>
        <div class="form-field" style="margin-bottom: 0">
          <label for="data-from-filter">{{ timeMode === 'committed_wall' ? t('data.committedBegin') : t('data.recordingBegin') }}</label>
          <input id="data-from-filter" v-model="fromFilter" type="text" />
        </div>
        <div class="form-field" style="margin-bottom: 0">
          <label for="data-to-filter">{{ timeMode === 'committed_wall' ? t('data.committedEnd') : t('data.recordingEnd') }}</label>
          <input id="data-to-filter" v-model="toFilter" type="text" />
        </div>
        <div class="row-actions" style="align-self: end">
          <button type="submit" class="btn btn-primary">{{ t('common.query') }}</button>
          <button type="button" class="btn" @click="listReq.refresh()">{{ t('common.refresh') }}</button>
        </div>
      </form>
    </article>

    <ErrorPanel v-if="listReq.state.error" :error="listReq.state.error" :title="t('data.queryError')" />

    <article class="card">
      <div class="row-actions" style="justify-content: space-between; margin-bottom: 10px">
        <span class="muted" style="font-size: 0.85rem">
          {{ t('data.listHelp') }}
        </span>
        <div class="row-actions">
          <button type="button" class="btn" :disabled="cursorStack.length <= 1" @click="prevPage">
            {{ t('common.previousPage') }}
          </button>
          <button
            type="button"
            class="btn"
            :disabled="!listReq.state.data?.has_more"
            @click="nextPage"
          >
            {{ t('common.nextPage') }}
          </button>
        </div>
      </div>

      <DataTable
        :columns="columns"
        :rows="listReq.state.data?.items ?? []"
        :row-key="(a) => a.data_id"
        :empty-text="t('data.empty')"
      >
        <template #row="{ row }">
          <td>
            <button
              type="button"
              class="btn mono"
              style="padding: 2px 8px"
              @click="selectData(row.data_id)"
            >
              {{ row.data_id }}
            </button>
          </td>
          <td class="mono">{{ row.task_id.slice(0, 8) }}… / p.{{ row.pipeline_id }}</td>
          <td class="mono">{{ formatTimestampUtc(row.committed_at) }}</td>
          <td class="mono">
            {{ formatDurationMs(row.recording_range.begin_ms) }} → {{ formatDurationMs(row.recording_range.end_ms) }}
          </td>
          <td>{{ row.format }}</td>
          <td class="num">{{ formatIecBytes(row.logical_bytes) }}</td>
          <td class="num">{{ formatIecBytes(row.physical_bytes) }}</td>
          <td>
            <StatusBadge
              :label="enumLabel(row.data_impact)"
              :tone="row.data_impact === 'none' ? 'neutral' : 'warning'"
            />
          </td>
        </template>
      </DataTable>
    </article>

    <ErrorPanel v-if="detailReq.state.error" :error="detailReq.state.error" :title="t('data.detailsError')" />
    <DataDetailPanel v-if="selectedDataId && detailReq.state.data" :data="detailReq.state.data" />
  </section>
</template>
