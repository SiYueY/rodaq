<script setup lang="ts">
import { computed, ref } from 'vue';
import { useI18n } from 'vue-i18n';
import { enumLabel } from '../i18n';
import { ApiFailure } from '../api/errors';
import StatusBadge from './StatusBadge.vue';

const props = defineProps<{
  error: ApiFailure;
  title?: string;
}>();

const { t } = useI18n();
const copied = ref(false);
const displayMessage = computed(() =>
  props.error.messageKey
    ? t(props.error.messageKey, props.error.messageParams ?? {})
    : props.error.message,
);

async function copyRequestId(): Promise<void> {
  if (!props.error.requestId || typeof navigator === 'undefined' || !navigator.clipboard) {
    return;
  }
  try {
    await navigator.clipboard.writeText(props.error.requestId);
    copied.value = true;
    setTimeout(() => {
      copied.value = false;
    }, 1500);
  } catch {
    // Ignore clipboard failure in headless contexts.
  }
}
</script>

<template>
  <section class="card" role="alert" style="border-color: #ef4444">
    <div class="row-actions" style="justify-content: space-between; margin-bottom: 8px">
      <strong>{{ title ?? t('error.request') }}</strong>
      <div class="row-actions">
        <StatusBadge v-if="error.apiError?.code" :label="error.apiError.code" tone="danger" />
        <StatusBadge v-if="error.httpStatus !== null" :label="`HTTP ${error.httpStatus}`" tone="neutral" />
      </div>
    </div>

    <p style="margin: 0 0 8px 0">{{ displayMessage }}</p>

    <div v-if="error.apiError" class="row-actions" style="margin-bottom: 8px">
      <StatusBadge :label="`${t('common.retryability')}: ${enumLabel(error.apiError.retryability)}`" tone="info" />
      <StatusBadge :label="`${t('common.domain')}: ${enumLabel(error.apiError.failure_domain)}`" tone="neutral" />
      <StatusBadge
        :label="`${t('common.impact')}: ${enumLabel(error.apiError.data_impact)}`"
        :tone="error.apiError.data_impact === 'none' ? 'neutral' : 'warning'"
      />
    </div>

    <ul
      v-if="error.apiError && error.apiError.details.length > 0"
      style="margin: 0 0 8px 18px; padding: 0; font-size: 0.85rem"
    >
      <li v-for="(detail, idx) in error.apiError.details" :key="`${detail.path}-${detail.code}-${idx}`">
        <span class="mono">{{ detail.path || '/' }}</span> — {{ detail.message }} ({{ detail.code }})
      </li>
    </ul>

    <div v-if="error.requestId" class="row-actions muted" style="font-size: 0.8rem">
      <span>{{ t('common.requestId') }}: <code class="mono">{{ error.requestId }}</code></span>
      <button type="button" class="btn" style="padding: 2px 8px" @click="copyRequestId">
        {{ copied ? t('common.copied') : t('common.copyId') }}
      </button>
    </div>
  </section>
</template>
