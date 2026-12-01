<script setup lang="ts">
import { ref } from 'vue';
import { useI18n } from 'vue-i18n';
import { enumLabel } from '../../../i18n';
import { CLIENT_TIMEOUTS } from '../../../api/client';
import type { OperationData, OperationPageData } from '../../../api/generated';
import { ApiFailure } from '../../../api/errors';
import { useAppStore } from '../../../composables/useApp';
import { formatTimestampUtc } from '../../../format/time';
import StatusBadge from '../../../components/StatusBadge.vue';
import ErrorPanel from '../../../components/ErrorPanel.vue';

const props = defineProps<{
  taskId: string;
  page: OperationPageData | null;
  hasPrev: boolean;
  error: ApiFailure | null;
}>();

const emit = defineEmits<{
  prevPage: [];
  nextPage: [];
  refresh: [];
}>();

const app = useAppStore();
const { t } = useI18n();
const lookupId = ref('');
const lookupResult = ref<OperationData | null>(null);
const lookupNotFound = ref(false);
const lookupError = ref<ApiFailure | null>(null);
const expandedOpId = ref<string | null>(null);

function stateTone(s: string): 'neutral' | 'info' | 'success' | 'warning' | 'danger' {
  if (s === 'succeeded') return 'success';
  if (s === 'accepted' || s === 'in_progress') return 'info';
  if (s === 'partially_succeeded' || s === 'superseded') return 'warning';
  if (s === 'failed') return 'danger';
  return 'neutral';
}

async function runLookup(): Promise<void> {
  const id = lookupId.value.trim();
  if (!id) {
    return;
  }
  lookupResult.value = null;
  lookupNotFound.value = false;
  lookupError.value = null;
  try {
    lookupResult.value = await app.api.request<OperationData>({
      method: 'GET',
      path: `/api/tasks/${encodeURIComponent(props.taskId)}/operations/${encodeURIComponent(id)}`,
      timeoutMs: CLIENT_TIMEOUTS.query,
    });
  } catch (err) {
    if (err instanceof ApiFailure && err.httpStatus === 404) {
      lookupNotFound.value = true;
    } else if (err instanceof ApiFailure) {
      lookupError.value = err;
    }
  }
}
</script>

<template>
  <article class="card">
    <div class="row-actions" style="justify-content: space-between; margin-bottom: 12px">
      <h2 class="card-title" style="margin: 0">{{ t('operation.title') }}</h2>
      <div class="row-actions">
        <button type="button" class="btn" :disabled="!hasPrev" @click="emit('prevPage')">
          {{ t('common.previousPage') }}
        </button>
        <button type="button" class="btn" :disabled="!page?.has_more" @click="emit('nextPage')">
          {{ t('common.nextPage') }}
        </button>
        <button type="button" class="btn" @click="emit('refresh')">{{ t('common.refresh') }}</button>
      </div>
    </div>

    <form class="row-actions" style="margin-bottom: 12px" @submit.prevent="runLookup">
      <label for="op-lookup-input" class="muted" style="font-size: 0.85rem">{{ t('operation.lookupId') }}</label>
      <input
        id="op-lookup-input"
        v-model="lookupId"
        type="text"
        placeholder="UUID"
        style="padding: 4px 8px; border: 1px solid var(--border-strong); border-radius: 4px; width: 280px"
      />
      <button type="submit" class="btn">{{ t('common.lookup') }}</button>
    </form>

    <div v-if="lookupNotFound" class="banner banner-info" role="status">
      <span>
        <strong>{{ t('operation.notFoundTitle') }}</strong> {{ t('operation.notFoundBody') }}
      </span>
    </div>
    <ErrorPanel v-if="lookupError" :error="lookupError" :title="t('operation.lookupError')" />
    <div v-if="lookupResult" class="banner banner-info">
      <span>
        {{ t('common.lookup') }} <code class="mono">{{ lookupResult.operation_id }}</code>:
        <strong>{{ enumLabel(lookupResult.kind) }}</strong> ·
        <StatusBadge :label="enumLabel(lookupResult.state)" :tone="stateTone(lookupResult.state)" /> ·
        {{ t('operation.generation') }} <code class="mono">{{ lookupResult.control_generation }}</code>
      </span>
    </div>

    <ErrorPanel v-if="error" :error="error" :title="t('operation.historyError')" />

    <div v-if="page?.history_truncated" class="banner banner-warning" role="status">
      <span>{{ t('operation.olderHistory') }}</span>
    </div>

    <div class="table-wrap">
      <table class="data-table">
        <thead>
          <tr>
            <th scope="col">{{ t('operation.kind') }}</th>
            <th scope="col">{{ t('operation.operationId') }}</th>
            <th scope="col">{{ t('operation.accepted') }}</th>
            <th scope="col" class="num">{{ t('operation.generation') }}</th>
            <th scope="col">{{ t('operation.state') }}</th>
            <th scope="col">{{ t('operation.terminal') }}</th>
            <th scope="col">{{ t('operation.retryability') }}</th>
            <th scope="col">{{ t('operation.domain') }}</th>
            <th scope="col">{{ t('operation.dataImpact') }}</th>
          </tr>
        </thead>
        <tbody>
          <tr v-if="!page || page.items.length === 0">
            <td colspan="9" class="muted">{{ t('operation.empty') }}</td>
          </tr>
          <template v-for="op in page?.items ?? []" :key="op.operation_id">
            <tr>
              <td><strong>{{ enumLabel(op.kind) }}</strong></td>
              <td>
                <button
                  type="button"
                  class="btn mono"
                  style="padding: 2px 6px"
                  @click="expandedOpId = expandedOpId === op.operation_id ? null : op.operation_id"
                >
                  {{ op.operation_id }}
                </button>
              </td>
              <td class="mono">{{ formatTimestampUtc(op.accepted_at) }}</td>
              <td class="num">{{ op.control_generation }}</td>
              <td><StatusBadge :label="enumLabel(op.state)" :tone="stateTone(op.state)" /></td>
              <td class="mono">{{ formatTimestampUtc(op.terminal_at) }}</td>
              <td>{{ op.retryability ? enumLabel(op.retryability) : '—' }}</td>
              <td>{{ op.failure_domain ? enumLabel(op.failure_domain) : '—' }}</td>
              <td>
                <StatusBadge
                  :label="enumLabel(op.data_impact)"
                  :tone="op.data_impact === 'none' ? 'neutral' : 'warning'"
                />
              </td>
            </tr>
            <tr v-if="expandedOpId === op.operation_id">
              <td colspan="9" style="background: var(--bg-subtle)">
                <strong>{{ t('operation.diagnostic') }}</strong> {{ op.message ?? t('common.none') }}
              </td>
            </tr>
          </template>
        </tbody>
      </table>
    </div>
  </article>
</template>
