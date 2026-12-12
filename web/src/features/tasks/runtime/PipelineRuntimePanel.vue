<script setup lang="ts">
import { useI18n } from 'vue-i18n';
import { enumLabel } from '../../../i18n';
import type { PipelineRuntimeData } from '../../../api/generated';
import { formatDecimalCount, formatIecBytes, formatRatePerSec } from '../../../format/decimal';
import { formatDurationMs, formatTimestampUtc } from '../../../format/time';
import StatusBadge from '../../../components/StatusBadge.vue';

defineProps<{
  pipelines: readonly PipelineRuntimeData[];
  stale: boolean;
}>();

const { t } = useI18n();
</script>

<template>
  <article class="card">
    <div class="row-actions" style="justify-content: space-between; margin-bottom: 10px">
      <h2 class="card-title" style="margin: 0">{{ t('runtime.pipelinesTitle') }}</h2>
      <StatusBadge v-if="stale" :label="t('runtime.snapshotStale')" tone="warning" />
    </div>

    <div v-if="pipelines.length === 0" class="muted">{{ t('runtime.noPipelines') }}</div>

    <div v-else class="table-wrap">
      <table class="data-table">
        <thead>
          <tr>
            <th scope="col">{{ t('runtime.pipeline') }}</th>
            <th scope="col">{{ t('runtime.conditionGate') }}</th>
            <th scope="col" class="num">{{ t('runtime.recvRate') }}</th>
            <th scope="col" class="num">{{ t('runtime.acceptedRejected') }}</th>
            <th scope="col" class="num">{{ t('runtime.settlement') }}</th>
            <th scope="col" class="num">{{ t('runtime.queue') }}</th>
            <th scope="col" class="num">{{ t('runtime.writerLogical') }}</th>
            <th scope="col" class="num">{{ t('runtime.storagePhysical') }}</th>
            <th scope="col" class="num">{{ t('runtime.commitLagPending') }}</th>
            <th scope="col">{{ t('runtime.lastCommittedData') }}</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="p in pipelines" :key="p.pipeline_id">
            <td>
              <strong class="mono">p.{{ p.pipeline_id }}</strong>
              <StatusBadge :label="p.required ? t('runtime.required') : t('runtime.optional')" tone="neutral" />
            </td>
            <td>
              <StatusBadge
                :label="enumLabel(p.condition)"
                :tone="p.condition === 'active' ? 'success' : p.condition === 'failed' ? 'danger' : 'warning'"
              />
              <StatusBadge
                :label="p.gate_state === 'open' ? t('runtime.gateOpen') : t('runtime.gateClosed')"
                :tone="p.gate_state === 'open' ? 'info' : 'neutral'"
              />
            </td>
            <td class="num">{{ formatRatePerSec(p.received.records_per_second, 'rec/s') }}</td>
            <td class="num">
              {{ formatDecimalCount(p.admission.accepted_records) }} /
              {{ formatDecimalCount(p.admission.rejected_records) }}
            </td>
            <td class="num">
              <div>
                C {{ formatDecimalCount(p.settlement.consumed_records) }} · K
                {{ formatDecimalCount(p.settlement.known_unconsumed_records) }} · U
                {{ formatDecimalCount(p.settlement.unknown_records) }} · P
                {{ formatDecimalCount(p.settlement.pending_records) }}
              </div>
              <div>{{ t('runtime.committedData') }}: {{ formatDecimalCount(p.settlement.committed_data_count) }}</div>
              <div class="muted">
                {{ t('runtime.outputUnits') }}:
                {{ formatDecimalCount(p.output.current?.output_units ?? p.output.ended?.output_units ?? null) }}
                · {{ t('runtime.outputFailures') }}:
                {{ formatDecimalCount(p.output.current?.output_failures ?? p.output.ended?.output_failures ?? null) }}
              </div>
            </td>
            <td class="num">
              {{ formatDecimalCount(p.queue.records) }} ·
              {{ formatIecBytes(p.queue.bytes) }} ·
              HWM {{ formatDecimalCount(p.queue.high_watermark_records) }} /
              {{ formatIecBytes(p.queue.high_watermark_bytes) }} ·
              {{ formatDurationMs(p.queue.oldest_age_ms) }}
            </td>
            <td class="num">
              <div>{{ formatRatePerSec(p.writer.logical_bytes_per_second, 'B/s') }}</div>
              <div>{{ t('runtime.pendingRecords') }}: {{ formatDecimalCount(p.writer.pending_records) }}</div>
              <div class="muted">{{ formatTimestampUtc(p.writer.last_progress_at) }}</div>
            </td>
            <td class="num">
              <div>{{ formatRatePerSec(p.storage.physical_bytes_per_second, 'B/s') }}</div>
              <div>{{ t('runtime.pendingBytes') }}: {{ formatIecBytes(p.storage.pending_bytes) }}</div>
              <div class="muted">{{ formatTimestampUtc(p.storage.last_progress_at) }}</div>
            </td>
            <td class="num">
              <div>{{ formatDurationMs(p.commit.lag_ms) }} · {{ formatRatePerSec(p.commit.durable_bytes_per_second, 'B/s') }}</div>
              <div>{{ t('runtime.pendingBytes') }}: {{ formatIecBytes(p.commit.pending_bytes) }}</div>
              <div class="muted">{{ formatTimestampUtc(p.commit.last_progress_at) }}</div>
              <div class="muted">
                {{
                  p.commit.pending_segments === null
                    ? '—'
                    : p.commit.pending_segments !== 0
                    ? t('runtime.sealedPending', { count: p.commit.pending_segments })
                    : t('runtime.zeroPending')
                }}
              </div>
            </td>
            <td class="mono">
              {{ p.commit.last_committed_data_id ?? '—' }}
            </td>
          </tr>
        </tbody>
      </table>
    </div>
  </article>
</template>
