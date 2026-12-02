<script setup lang="ts">
import { computed, ref } from 'vue';
import { RouterLink } from 'vue-router';
import { useI18n } from 'vue-i18n';
import type { OperationKind, TaskData } from '../../api/generated';
import ConfirmDialog from '../../components/ConfirmDialog.vue';

const props = defineProps<{ task: TaskData; busy: boolean }>();
const emit = defineEmits<{ operate: [kind: OperationKind] }>();
const { t } = useI18n();

const confirmKind = ref<'reset' | 'retire' | null>(null);
const isStoppedIdle = computed(
  () => props.task.desired_state === 'stopped' && props.task.execution_condition === 'idle',
);
const canStart = computed(
  () => !props.busy && isStoppedIdle.value,
);
const canPause = computed(
  () =>
    !props.busy &&
    props.task.desired_state === 'running' &&
    (props.task.execution_condition === 'active' || props.task.execution_condition === 'degraded'),
);
const canResume = computed(
  () => !props.busy && props.task.desired_state === 'paused' && props.task.execution_condition === 'idle',
);
const canStop = computed(
  () => !props.busy && (props.task.desired_state !== 'stopped' || props.task.execution_condition !== 'idle'),
);
const canConfigure = computed(() => !props.busy && isStoppedIdle.value);
const canResetOrRetire = computed(() => !props.busy && isStoppedIdle.value);

function confirmDanger(): void {
  const kind = confirmKind.value;
  confirmKind.value = null;
  if (kind) emit('operate', kind);
}
</script>

<template>
  <section class="card" :aria-label="t('control.taskControls')">
    <div class="row-actions" style="justify-content: space-between">
      <div class="row-actions">
        <button type="button" class="btn btn-primary" :disabled="!canStart" @click="emit('operate', 'start')">
          {{ t('control.start') }}
        </button>
        <button type="button" class="btn" :disabled="!canPause" @click="emit('operate', 'pause')">
          {{ t('control.pause') }}
        </button>
        <button type="button" class="btn" :disabled="!canResume" @click="emit('operate', 'resume')">
          {{ t('control.resume') }}
        </button>
        <button type="button" class="btn btn-danger" :disabled="!canStop" @click="emit('operate', 'stop')">
          {{ t('control.stop') }}
        </button>
        <RouterLink
          v-if="canConfigure"
          :to="`/tasks/${encodeURIComponent(task.task_id)}/config`"
          class="btn"
        >
          {{ t('control.configure') }}
        </RouterLink>
      </div>

      <div class="row-actions">
        <button
          type="button"
          class="btn btn-danger"
          :disabled="!canResetOrRetire"
          @click="confirmKind = 'reset'"
        >
          {{ t('control.resetTask') }}
        </button>
        <button
          type="button"
          class="btn btn-danger"
          :disabled="!canResetOrRetire"
          @click="confirmKind = 'retire'"
        >
          {{ t('control.retireTask') }}
        </button>
      </div>
    </div>

    <p v-if="task.execution_condition === 'failed'" class="muted" role="status">
      {{ t('control.failedRecovery') }}
    </p>

    <ConfirmDialog
      :open="confirmKind === 'reset'"
      :title="t('control.confirmReset')"
      :confirm-label="t('control.resetTask')"
      :danger="true"
      :busy="busy"
      @cancel="confirmKind = null"
      @confirm="confirmDanger"
    >
      <p>{{ t('control.resetBody', { taskId: task.task_id, generation: task.control_generation }) }}</p>
      <p><strong>{{ t('control.consequence') }}</strong> {{ t('control.resetConsequence') }}</p>
    </ConfirmDialog>

    <ConfirmDialog
      :open="confirmKind === 'retire'"
      :title="t('control.confirmRetire')"
      :confirm-label="t('control.retireTask')"
      :danger="true"
      :busy="busy"
      @cancel="confirmKind = null"
      @confirm="confirmDanger"
    >
      <p>{{ t('control.retireBody', { taskId: task.task_id }) }}</p>
      <p><strong>{{ t('control.preconditions') }}</strong> {{ t('control.retirePreconditions') }}</p>
    </ConfirmDialog>
  </section>
</template>
