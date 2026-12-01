<script setup lang="ts">
import { useI18n } from 'vue-i18n';
import { enumLabel } from '../../i18n';
import type { DataInfo } from '../../api/generated';
import { formatIecBytes } from '../../format/decimal';
import { formatDurationMs, formatTimestampUtc } from '../../format/time';
import { useDataDownload } from './useDataDownload';
import StatusBadge from '../../components/StatusBadge.vue';
import ErrorPanel from '../../components/ErrorPanel.vue';

defineProps<{
  data: DataInfo;
}>();

const { t } = useI18n();
const download = useDataDownload();

</script>

<template>
  <article class="card">
    <div class="row-actions" style="justify-content: space-between; margin-bottom: 10px">
      <h2 class="card-title" style="margin: 0">
        {{ t('data.detailTitle', { id: data.data_id }) }}
      </h2>
      <StatusBadge
        :label="data.coverage.complete ? t('data.coverageComplete') : t('data.coverageGapsCount', { count: data.coverage.gap_count })"
        :tone="data.coverage.complete ? 'success' : 'warning'"
      />
    </div>

    <div class="grid-3" style="margin-bottom: 12px; font-size: 0.875rem">
      <div>
        <div>{{ t('data.detailTask') }} <code class="mono">{{ data.task_id }}</code></div>
        <div>{{ t('data.detailPipeline') }} <code class="mono">p.{{ data.pipeline_id }}</code> · {{ t('data.detailSegment') }} <code class="mono">{{ data.segment_id }}</code></div>
      </div>
      <div>
        <div>{{ t('data.committedWallClock') }} <code class="mono">{{ formatTimestampUtc(data.committed_at) }}</code></div>
        <div>
          {{ t('data.recordingRangeLabel') }}
          <code class="mono">
            {{ formatDurationMs(data.recording_range.begin_ms) }} → {{ formatDurationMs(data.recording_range.end_ms) }}
          </code>
        </div>
      </div>
      <div>
        <div>{{ t('data.format') }}: <strong>{{ data.format }}</strong></div>
        <div>
          {{ t('data.logical') }}: <strong class="mono">{{ formatIecBytes(data.logical_bytes) }}</strong> ·
          {{ t('data.physical') }}: <strong class="mono">{{ formatIecBytes(data.physical_bytes) }}</strong>
        </div>
      </div>
    </div>

    <div v-if="data.coverage.gaps.length > 0" style="margin-bottom: 12px">
      <strong>{{ t('data.coverageGaps') }}</strong>
      <ul style="margin: 4px 0 0 18px; padding: 0; font-size: 0.85rem">
        <li v-for="(g, i) in data.coverage.gaps" :key="i">
          <StatusBadge :label="enumLabel(g.kind)" tone="warning" />
          {{ formatDurationMs(g.recording_begin_ms) }} – {{ formatDurationMs(g.recording_end_ms) }}
          <span v-if="g.message"> · {{ g.message }}</span>
        </li>
      </ul>
    </div>

    <ErrorPanel v-if="download.error.value" :error="download.error.value" :title="t('data.downloadFailed')" />
    <div v-if="download.notice.value" class="banner banner-info" role="status">
      <span>{{ download.notice.value }}</span>
    </div>

    <h3 style="margin: 0 0 8px 0; font-size: 0.95rem">{{ t('data.files') }}</h3>
    <div class="table-wrap">
      <table class="data-table">
        <thead>
          <tr>
            <th scope="col">{{ t('data.fileId') }}</th>
            <th scope="col">{{ t('data.displayName') }}</th>
            <th scope="col">{{ t('data.mediaType') }}</th>
            <th scope="col" class="num">{{ t('data.size') }}</th>
            <th scope="col">ETag</th>
            <th scope="col">{{ t('data.action') }}</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="f in data.files" :key="f.file_id">
            <td class="mono">{{ f.file_id }}</td>
            <td>{{ f.display_name }}</td>
            <td class="mono">{{ f.media_type }}</td>
            <td class="num">{{ formatIecBytes(f.size) }} ({{ f.size }} B)</td>
            <td class="mono">{{ f.etag.slice(0, 16) }}…</td>
            <td>
              <button
                type="button"
                class="btn btn-primary"
                :disabled="download.busyFileId.value === f.file_id"
                @click="download.downloadFile(f)"
              >
                {{ download.busyFileId.value === f.file_id ? t('data.downloading') : t('data.download') }}
              </button>
            </td>
          </tr>
        </tbody>
      </table>
    </div>
  </article>
</template>
