<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref, watch } from 'vue';
import { onBeforeRouteLeave, useRoute, useRouter } from 'vue-router';
import { useI18n } from 'vue-i18n';
import { CLIENT_TIMEOUTS } from '../../api/client';
import type { PortablePipelineConfig, PortableTaskConfig, TaskData } from '../../api/generated';
import { ApiFailure } from '../../api/errors';
import { useAppStore } from '../../composables/useApp';
import {
  buildDefaultRos2Config,
  buildQualifiedMcapConfig,
  computeIdentityDiff,
  createDefaultTaskDraft,
  eligibleBackendsForRole,
  isOfficialMcapEditorSupported,
  isOfficialRos2EditorSupported,
  serializeTaskConfig,
  importPortableConfig,
  validateTaskDraft,
  type FieldIssue,
} from './taskEditorModel';
import { useTaskMutation } from './useTaskMutation';
import StatusBadge from '../../components/StatusBadge.vue';
import ErrorPanel from '../../components/ErrorPanel.vue';

const route = useRoute();
const router = useRouter();
const app = useAppStore();
const { t } = useI18n();
const mutation = useTaskMutation();

const taskId = computed(() => (route.params.taskId ? String(route.params.taskId) : null));
const mode = computed<'create' | 'configure'>(() => (taskId.value ? 'configure' : 'create'));

const originalConfig = ref<PortableTaskConfig | null>(null);
const baseConfigVersion = ref<string | null>(null);
const baseControlGeneration = ref<string | null>(null);
const draft = ref<PortableTaskConfig>(createDefaultTaskDraft(app.capabilities));
const dirty = ref(false);
const loading = ref(false);
const loadError = ref<ApiFailure | null>(null);
const conflictError = ref<ApiFailure | null>(null);
const submitError = ref<ApiFailure | null>(null);
const validationIssues = ref<FieldIssue[]>([]);

const acqRawJson = ref<Record<number, string>>({});
const stoRawJson = ref<Record<number, string>>({});
const rawJsonParseErrors = ref<Record<string, string>>({});

const acqBackends = computed(() => eligibleBackendsForRole(app.capabilities, 'acquisition'));
const stoBackends = computed(() => eligibleBackendsForRole(app.capabilities, 'storage'));
const backendsAvailable = computed(() => acqBackends.value.length > 0 && stoBackends.value.length > 0);
const diffSummary = computed(() => computeIdentityDiff(originalConfig.value, draft.value));

function parseOptionalPositiveInt(raw: string): number | null {
  const trimmed = raw.trim();
  if (!trimmed) {
    return null;
  }
  const n = Number(trimmed);
  if (!Number.isSafeInteger(n) || n <= 0) {
    return -1;
  }
  return n;
}

const importText = ref('');
const importError = ref('');
function importDraft(): void {
  try {
    const imported = importPortableConfig(importText.value);
    draft.value = imported;
    syncRawBuffersFromDraft();
    dirty.value = true;
    importError.value = '';
  } catch (error) {
    importError.value = error instanceof Error ? error.message : t('editor.invalidJson');
  }
}

function clearDisabledTargets(p: PortablePipelineConfig): void {
  for (const policy of [p.segment_policy, p.retention_policy]) {
    if (policy.mode === 'boundary_only' || policy.mode === 'keep_all') {
      policy.max_duration_ms = null;
      policy.max_physical_bytes = null;
    }
  }
}

function syncRawBuffersFromDraft(): void {
  const aMap: Record<number, string> = {};
  const sMap: Record<number, string> = {};
  draft.value.pipelines.forEach((p, idx) => {
    aMap[idx] = JSON.stringify(p.acquisition.config ?? {}, null, 2);
    sMap[idx] = JSON.stringify(p.storage.config ?? {}, null, 2);
  });
  acqRawJson.value = aMap;
  stoRawJson.value = sMap;
  rawJsonParseErrors.value = {};
}

function versionsForBackend(role: 'acquisition' | 'storage', pluginId: string): string[] {
  const list = role === 'acquisition' ? acqBackends.value : stoBackends.value;
  return list.filter((b) => b.plugin_id === pluginId).map((b) => b.plugin_version);
}

function distinctPluginIds(role: 'acquisition' | 'storage'): string[] {
  const list = role === 'acquisition' ? acqBackends.value : stoBackends.value;
  return Array.from(new Set(list.map((b) => b.plugin_id)));
}

function onPluginChange(pIdx: number, role: 'acquisition' | 'storage'): void {
  dirty.value = true;
  const p = draft.value.pipelines[pIdx];
  const versions = versionsForBackend(
    role,
    role === 'acquisition' ? p.acquisition.plugin_id : p.storage.plugin_id,
  );
  if (role === 'acquisition') {
    if (!versions.includes(p.acquisition.plugin_version) && versions.length > 0) {
      p.acquisition.plugin_version = versions[0];
    }
    if (isOfficialRos2EditorSupported(p.acquisition.plugin_id, p.acquisition.plugin_version, { format_version: '2.0' })) {
      p.acquisition.config = buildDefaultRos2Config(p.streams.map((s) => s.stream_key));
    } else {
      p.acquisition.config = {};
    }
    acqRawJson.value[pIdx] = JSON.stringify(p.acquisition.config, null, 2);
  } else {
    if (!versions.includes(p.storage.plugin_version) && versions.length > 0) {
      p.storage.plugin_version = versions[0];
    }
    if (isOfficialMcapEditorSupported(p.storage.plugin_id, p.storage.plugin_version, { format_version: '1.0' })) {
      p.storage.config = buildQualifiedMcapConfig();
    } else {
      p.storage.config = {};
    }
    stoRawJson.value[pIdx] = JSON.stringify(p.storage.config, null, 2);
  }
}

function addPipeline(): void {
  dirty.value = true;
  const template = createDefaultTaskDraft(app.capabilities).pipelines[0];
  if (template) draft.value.pipelines.push(template);
  syncRawBuffersFromDraft();
}

function removePipeline(pIdx: number): void {
  dirty.value = true;
  draft.value.pipelines.splice(pIdx, 1);
  syncRawBuffersFromDraft();
}

function addStream(p: PortablePipelineConfig, pIdx: number): void {
  dirty.value = true;
  const key = `s${p.streams.length}`;
  p.streams.push({ stream_key: key, name: key, readiness_policy: 'entry_ready' });
  syncRos2StreamsIfOfficial(p, pIdx);
}

function removeStream(p: PortablePipelineConfig, pIdx: number, sIdx: number): void {
  dirty.value = true;
  p.streams.splice(sIdx, 1);
  syncRos2StreamsIfOfficial(p, pIdx);
}

function replaceStream(p: PortablePipelineConfig, pIdx: number, sIdx: number): void {
  dirty.value = true;
  const old = p.streams[sIdx];
  p.streams.splice(sIdx, 1, {
    stream_key: `${old.stream_key}_new`,
    name: old.name,
    readiness_policy: old.readiness_policy,
  });
  syncRos2StreamsIfOfficial(p, pIdx);
}

function syncRos2StreamsIfOfficial(p: PortablePipelineConfig, pIdx: number): void {
  if (!isOfficialRos2EditorSupported(p.acquisition.plugin_id, p.acquisition.plugin_version, p.acquisition.config)) {
    return;
  }
  const existing = Array.isArray(p.acquisition.config.streams)
    ? (p.acquisition.config.streams as Record<string, unknown>[])
    : [];
  const byKey = new Map<string, Record<string, unknown>>();
  for (const entry of existing) {
    if (typeof entry.stream_key === 'string') {
      byKey.set(entry.stream_key, entry);
    }
  }
  p.acquisition.config.streams = p.streams.map((s) => {
    const prev = byKey.get(s.stream_key);
    return (
      prev ?? {
        stream_key: s.stream_key,
        topic: `/${s.stream_key}`,
        qos: { mode: 'adapt', depth: '10' },
      }
    );
  });
  acqRawJson.value[pIdx] = JSON.stringify(p.acquisition.config, null, 2);
}

interface Ros2StreamBinding {
  stream_key: string;
  topic: string;
  type?: string;
  qos: { mode: 'adapt' | 'explicit'; depth: string; reliability?: string; durability?: string };
}

function getRos2Streams(p: PortablePipelineConfig): Ros2StreamBinding[] {
  if (!Array.isArray(p.acquisition.config.streams)) {
    p.acquisition.config.streams = [];
  }
  return p.acquisition.config.streams as Ros2StreamBinding[];
}

function setRos2Type(binding: Ros2StreamBinding, value: string): void {
  const type = value.trim();
  if (type) {
    binding.type = type;
  } else {
    delete binding.type;
  }
}

function onRos2QosModeChange(binding: Ros2StreamBinding): void {
  if (binding.qos.mode === 'adapt') {
    binding.qos = { mode: 'adapt', depth: binding.qos.depth || '10' };
  } else {
    binding.qos = {
      mode: 'explicit',
      depth: binding.qos.depth || '10',
      reliability: binding.qos.reliability ?? 'reliable',
      durability: binding.qos.durability ?? 'volatile',
    };
  }
}

function onMcapProfileChange(p: PortablePipelineConfig, profile: 'ros2' | 'generic'): void {
  const distro =
    profile === 'ros2' && typeof p.storage.config.ros_distro === 'string'
      ? p.storage.config.ros_distro
      : undefined;
  p.storage.config = buildQualifiedMcapConfig(profile, distro);
}

function onMcapRosDistroChange(p: PortablePipelineConfig, value: string): void {
  const profile = p.storage.config.profile === 'generic' ? 'generic' : 'ros2';
  p.storage.config = buildQualifiedMcapConfig(profile, value);
}

function parseRawPluginConfigs(): boolean {
  rawJsonParseErrors.value = {};
  let ok = true;
  draft.value.pipelines.forEach((p, idx) => {
    if (!isOfficialRos2EditorSupported(p.acquisition.plugin_id, p.acquisition.plugin_version, p.acquisition.config)) {
      try {
        const parsed = JSON.parse(acqRawJson.value[idx] ?? '{}') as unknown;
        if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
          throw new Error(t('editor.acquisitionConfigObject'));
        }
        p.acquisition.config = parsed as Record<string, unknown>;
      } catch (err) {
        rawJsonParseErrors.value[`acq-${idx}`] =
          err instanceof Error ? err.message : t('editor.invalidJson');
        ok = false;
      }
    }
    if (!isOfficialMcapEditorSupported(p.storage.plugin_id, p.storage.plugin_version, p.storage.config)) {
      try {
        const parsed = JSON.parse(stoRawJson.value[idx] ?? '{}') as unknown;
        if (!parsed || typeof parsed !== 'object' || Array.isArray(parsed)) {
          throw new Error(t('editor.storageConfigObject'));
        }
        p.storage.config = parsed as Record<string, unknown>;
      } catch (err) {
        rawJsonParseErrors.value[`sto-${idx}`] =
          err instanceof Error ? err.message : t('editor.invalidJson');
        ok = false;
      }
    }
  });
  return ok;
}

async function loadExistingForConfigure(): Promise<void> {
  if (!taskId.value) {
    return;
  }
  loading.value = true;
  loadError.value = null;
  conflictError.value = null;
  try {
    const [taskSnap, cfgExport] = await Promise.all([
      app.api.request<TaskData>({
        method: 'GET',
        path: `/api/tasks/${encodeURIComponent(taskId.value)}`,
        timeoutMs: CLIENT_TIMEOUTS.query,
      }),
      app.api.requestRawConfig(`/api/tasks/${encodeURIComponent(taskId.value)}/config`),
    ]);
    if (!cfgExport.etag) {
      throw new Error('Missing active configuration ETag');
    }
    baseConfigVersion.value = cfgExport.etag.replace(/^"|"$/g, '');
    baseControlGeneration.value = taskSnap.control_generation;
    originalConfig.value = JSON.parse(cfgExport.rawJson) as PortableTaskConfig;
    draft.value = JSON.parse(cfgExport.rawJson) as PortableTaskConfig;
    syncRawBuffersFromDraft();
    dirty.value = false;
  } catch (err) {
    loadError.value = err instanceof ApiFailure ? err : new ApiFailure({
      message: err instanceof Error ? err.message : t('editor.invalidJson'),
      httpStatus: null, requestId: null, retryAfterMs: null, apiError: null, kind: 'validation',
    });
  } finally {
    loading.value = false;
  }
}

async function submit(): Promise<void> {
  submitError.value = null;
  conflictError.value = null;
  if (!parseRawPluginConfigs()) {
    return;
  }
  validationIssues.value = validateTaskDraft(draft.value, app.capabilities);
  if (validationIssues.value.length > 0) {
    return;
  }
  const isCurrent = mutation.captureScope();
  const body = serializeTaskConfig(draft.value, mode.value === 'configure');
  try {
    if (mode.value === 'create') {
      const created = await mutation.submitCreateTask(body);
      if (!isCurrent()) {
        return;
      }
      dirty.value = false;
      await router.push(`/tasks/${encodeURIComponent(created.task_id)}`);
    } else if (taskId.value) {
      await mutation.submitConfigureTask(taskId.value, body, baseControlGeneration.value);
      if (!isCurrent()) {
        return;
      }
      dirty.value = false;
      await router.push(`/tasks/${encodeURIComponent(taskId.value)}`);
    }
  } catch (err) {
    if (!isCurrent()) {
      return;
    }
    if (err instanceof ApiFailure) {
      if (err.httpStatus === 409 && mode.value === 'configure') {
        conflictError.value = err;
      } else {
        submitError.value = err;
      }
    }
  }
}

function handleBeforeUnload(ev: BeforeUnloadEvent): void {
  if (dirty.value) {
    ev.preventDefault();
    ev.returnValue = '';
  }
}

onBeforeRouteLeave(() => {
  if (!dirty.value) {
    return true;
  }
  return window.confirm(t('editor.unsavedConfirm'));
});

onMounted(async () => {
  window.addEventListener('beforeunload', handleBeforeUnload);
  if (!app.capabilities && app.lifecycle === 'Ready') {
    await app.refreshCapabilities();
  }
  if (mode.value === 'configure') {
    await loadExistingForConfigure();
  } else {
    draft.value = createDefaultTaskDraft(app.capabilities);
    syncRawBuffersFromDraft();
  }
});

watch(taskId, () => mutation.reset(), { flush: 'sync' });

onBeforeUnmount(() => {
  mutation.reset();
  window.removeEventListener('beforeunload', handleBeforeUnload);
});
</script>

<template>
  <section>
    <div class="page-header">
      <h1>{{ mode === 'create' ? t('editor.createTitle') : t('editor.configureTitle', { taskId }) }}</h1>
      <div class="row-actions">
        <button type="button" class="btn" @click="router.back()">{{ t('common.cancel') }}</button>
      </div>
    </div>

    <ErrorPanel v-if="loadError" :error="loadError" :title="t('editor.loadFailed')" />
    <ErrorPanel v-if="submitError" :error="submitError" :title="t('editor.submissionFailed')" />
    <div v-if="mutation.outcomeUnknownMessage.value" class="banner banner-warning" role="status">
      <span>{{ mutation.outcomeUnknownMessage.value }}</span>
    </div>

    <section v-if="conflictError" class="card" role="alert" style="border-color: #f59e0b">
      <h2 class="card-title">{{ t('editor.conflictTitle') }}</h2>
      <p>
        {{ t('editor.conflictBody', { generation: baseControlGeneration ?? '—' }) }}
      </p>
      <div class="row-actions">
        <button type="button" class="btn btn-primary" @click="loadExistingForConfigure">
          {{ t('editor.reloadLatest') }}
        </button>
        <button type="button" class="btn" @click="conflictError = null">{{ t('editor.keepDraft') }}</button>
      </div>
    </section>

    <section v-if="validationIssues.length > 0" class="card" role="alert" style="border-color: #ef4444">
      <h2 class="card-title">{{ t('editor.validationIssues') }}</h2>
      <ul style="margin: 0; padding-left: 18px">
        <li v-for="(issue, idx) in validationIssues" :key="idx">
          <code class="mono">{{ issue.path }}</code>: {{ t(issue.messageKey, issue.params ?? {}) }}
        </li>
      </ul>
    </section>

    <div v-if="loading" class="skeleton" aria-hidden="true" />

    <p v-else-if="mode === 'create' && !backendsAvailable" role="status" class="card">{{ t('editor.noBackend') }}</p>

    <form v-else @submit.prevent="submit" @input="dirty = true">
      <article class="card">
        <label for="import-config">{{ t('editor.importConfig') }}</label>
        <textarea id="import-config" v-model="importText" class="mono" rows="3" />
        <button type="button" class="btn" @click="importDraft">{{ t('editor.importConfig') }}</button>
        <p v-if="importError" role="alert">{{ importError }}</p>
      </article>
      <article class="card">
        <h2 class="card-title">{{ t('editor.segmentRetention') }}</h2>
        <div class="grid-4">
          <div class="form-field">
            <label for="task-name">{{ t('editor.taskName') }}</label>
            <input id="task-name" v-model="draft.name" type="text" :placeholder="t('editor.taskNamePlaceholder')" />
          </div>
        </div>
      </article>

      <article v-for="(p, pIdx) in draft.pipelines" :key="pIdx" class="card">
        <div class="row-actions" style="justify-content: space-between; margin-bottom: 10px">
          <h2 class="card-title" style="margin: 0">
            {{ t('editor.pipelineNumber', { number: pIdx + 1 }) }}
            <StatusBadge
              v-if="p.pipeline_id"
              :label="t('editor.existingId', { id: p.pipeline_id })"
              tone="info"
            />
            <StatusBadge v-else :label="t('editor.newPipeline')" tone="neutral" />
          </h2>
          <button
            type="button"
            class="btn btn-danger"
            :disabled="draft.pipelines.length <= 1"
            @click="removePipeline(pIdx)"
          >
            {{ t('editor.removePipeline') }}
          </button>
        </div>

        <div class="grid-4">
          <div class="form-field">
            <label>{{ t('editor.segmentMode') }}</label>
            <select :id="`segment-mode-${pIdx}`" v-model="p.segment_policy.mode" @change="clearDisabledTargets(p)">
              <option value="auto_rotation">auto_rotation</option>
              <option value="boundary_only">boundary_only</option>
            </select>
          </div>
          <div class="form-field">
            <label :for="`retention-mode-${pIdx}`">{{ t('editor.retentionMode') }}</label>
            <select :id="`retention-mode-${pIdx}`" v-model="p.retention_policy.mode" @change="clearDisabledTargets(p)">
              <option value="keep_all">keep_all</option>
              <option value="rolling">rolling</option>
            </select>
          </div>
          <div class="form-field">
            <label :for="`seg-duration-ms-${pIdx}`">{{ t('editor.segmentMaxDuration') }}</label>
            <input
              :id="`seg-duration-ms-${pIdx}`"
              :value="p.segment_policy.max_duration_ms ?? ''"
              type="text"
              :disabled="p.segment_policy.mode === 'boundary_only'"
              placeholder="60000"
              @input="
                (ev) => {
                  p.segment_policy.max_duration_ms = parseOptionalPositiveInt(
                    (ev.target as HTMLInputElement).value,
                  );
                }
              "
            />
          </div>
          <div class="form-field">
            <label :for="`seg-bytes-${pIdx}`">{{ t('editor.segmentMaxBytes') }}</label>
            <input
              :id="`seg-bytes-${pIdx}`"
              :value="p.segment_policy.max_physical_bytes ?? ''"
              type="text"
              :disabled="p.segment_policy.mode === 'boundary_only'"
              placeholder="e.g. 536870912"
              @input="
                (ev) => {
                  p.segment_policy.max_physical_bytes = parseOptionalPositiveInt(
                    (ev.target as HTMLInputElement).value,
                  );
                }
              "
            />
          </div>
        </div>

        <div v-if="p.retention_policy.mode === 'rolling'" class="grid-2" style="margin-top: 8px">
          <div class="form-field">
            <label :for="`ret-dur-ms-${pIdx}`">{{ t('editor.retentionMaxDuration') }}</label>
            <input
              :id="`ret-dur-ms-${pIdx}`"
              :value="p.retention_policy.max_duration_ms ?? ''"
              type="text"
              placeholder="3600000"
              @input="
                (ev) => {
                  p.retention_policy.max_duration_ms = parseOptionalPositiveInt(
                    (ev.target as HTMLInputElement).value,
                  );
                }
              "
            />
          </div>
          <div class="form-field">
            <label :for="`ret-bytes-${pIdx}`">{{ t('editor.retentionMaxBytes') }}</label>
            <input
              :id="`ret-bytes-${pIdx}`"
              :value="p.retention_policy.max_physical_bytes ?? ''"
              type="text"
              placeholder="1073741824"
              @input="
                (ev) => {
                  p.retention_policy.max_physical_bytes = parseOptionalPositiveInt(
                    (ev.target as HTMLInputElement).value,
                  );
                }
              "
            />
          </div>
        </div>
        <div class="grid-3">
          <div class="form-field">
            <label>
              <input v-model="p.required" type="checkbox" /> {{ t('editor.requiredPipeline') }}
            </label>
          </div>
          <div class="form-field">
            <label :for="`profile-${pIdx}`">{{ t('editor.resourceProfile') }}</label>
            <select :id="`profile-${pIdx}`" v-model="p.resource_profile">
              <option
                v-for="prof in app.capabilities?.resource_profiles ?? [{ name: p.resource_profile }]"
                :key="prof.name"
                :value="prof.name"
              >
                {{ prof.name }}
              </option>
            </select>
          </div>
          <div class="form-field">
            <label :for="`root-${pIdx}`">{{ t('editor.outputRoot') }}</label>
            <select :id="`root-${pIdx}`" v-model="p.output_root">
              <option
                v-for="r in app.capabilities?.output_roots ?? [{ name: p.output_root }]"
                :key="r.name"
                :value="r.name"
              >
                {{ r.name }}
              </option>
            </select>
          </div>
        </div>

        <div class="grid-2">
          <div class="form-field">
            <label :for="`acq-id-${pIdx}`">{{ t('editor.acquisitionPluginId') }}</label>
            <select
              :id="`acq-id-${pIdx}`"
              v-model="p.acquisition.plugin_id"
              @change="onPluginChange(pIdx, 'acquisition')"
            >
              <option v-for="id in distinctPluginIds('acquisition')" :key="id" :value="id">
                {{ id }}
              </option>
            </select>
          </div>
          <div class="form-field">
            <label :for="`acq-ver-${pIdx}`">{{ t('editor.acquisitionVersion') }}</label>
            <select
              :id="`acq-ver-${pIdx}`"
              v-model="p.acquisition.plugin_version"
              @change="onPluginChange(pIdx, 'acquisition')"
            >
              <option
                v-for="v in versionsForBackend('acquisition', p.acquisition.plugin_id)"
                :key="v"
                :value="v"
              >
                {{ v }}
              </option>
            </select>
          </div>
        </div>

        <div
          v-if="isOfficialRos2EditorSupported(p.acquisition.plugin_id, p.acquisition.plugin_version, p.acquisition.config)"
          class="card"
          style="background: var(--bg-subtle)"
        >
          <strong>{{ t('editor.ros2Editor') }}</strong>
          <div class="grid-2" style="margin-top: 8px">
            <div class="form-field">
              <label>{{ t('editor.domainId') }}</label>
              <input v-model.number="p.acquisition.config.domain_id" type="number" min="0" max="232" />
            </div>
            <div class="form-field">
              <label>{{ t('editor.executorThreads') }}</label>
              <input v-model.number="p.acquisition.config.executor_threads" type="number" min="1" max="8" />
            </div>
          </div>
          <div style="margin-top: 8px">
            <div class="muted" style="font-size: 0.85rem; margin-bottom: 6px">
              {{ t('editor.ros2Bindings') }}
            </div>
            <div
              v-for="(rs, rIdx) in getRos2Streams(p)"
              :key="rs.stream_key"
              class="grid-4"
              style="margin-bottom: 6px"
            >
              <div class="form-field" style="margin-bottom: 0">
                <label :for="`ros2-topic-${pIdx}-${rIdx}`">{{ t('editor.topic', { streamKey: rs.stream_key }) }}</label>
                <input :id="`ros2-topic-${pIdx}-${rIdx}`" v-model="rs.topic" type="text" class="mono" />
              </div>
              <div class="form-field" style="margin-bottom: 0">
                <label :for="`ros2-type-${pIdx}-${rIdx}`">{{ t('editor.messageType') }}</label>
                <input
                  :id="`ros2-type-${pIdx}-${rIdx}`"
                  :value="rs.type ?? ''"
                  type="text"
                  class="mono"
                  placeholder="std_msgs/msg/String"
                  @input="setRos2Type(rs, ($event.target as HTMLInputElement).value)"
                />
                <small class="muted">{{ t('editor.messageTypeHint') }}</small>
              </div>
              <div class="form-field" style="margin-bottom: 0">
                <label :for="`ros2-qos-${pIdx}-${rIdx}`">{{ t('editor.qosMode') }}</label>
                <select
                  :id="`ros2-qos-${pIdx}-${rIdx}`"
                  v-model="rs.qos.mode"
                  @change="onRos2QosModeChange(rs)"
                >
                  <option value="adapt">adapt</option>
                  <option value="explicit">explicit</option>
                </select>
              </div>
              <div class="form-field" style="margin-bottom: 0">
                <label :for="`ros2-depth-${pIdx}-${rIdx}`">{{ t('editor.qosDepth') }}</label>
                <input :id="`ros2-depth-${pIdx}-${rIdx}`" v-model="rs.qos.depth" type="text" class="mono" />
              </div>
              <div v-if="rs.qos.mode === 'explicit'" class="form-field" style="margin-bottom: 0">
                <label>{{ t('editor.reliabilityDurability') }}</label>
                <div class="row-actions">
                  <select v-model="rs.qos.reliability">
                    <option value="reliable">reliable</option>
                    <option value="best_effort">best_effort</option>
                  </select>
                  <select v-model="rs.qos.durability">
                    <option value="volatile">volatile</option>
                    <option value="transient_local">transient_local</option>
                  </select>
                </div>
              </div>
            </div>
          </div>
        </div>
        <div v-else class="form-field">
          <label :for="`acq-raw-${pIdx}`">{{ t('editor.acquisitionRaw') }}</label>
          <textarea
            :id="`acq-raw-${pIdx}`"
            v-model="acqRawJson[pIdx]"
            class="mono"
            rows="4"
            spellcheck="false"
          />
          <span v-if="rawJsonParseErrors[`acq-${pIdx}`]" class="field-error">
            {{ rawJsonParseErrors[`acq-${pIdx}`] }}
          </span>
        </div>

        <div class="grid-2">
          <div class="form-field">
            <label :for="`sto-id-${pIdx}`">{{ t('editor.storagePluginId') }}</label>
            <select
              :id="`sto-id-${pIdx}`"
              v-model="p.storage.plugin_id"
              @change="onPluginChange(pIdx, 'storage')"
            >
              <option v-for="id in distinctPluginIds('storage')" :key="id" :value="id">
                {{ id }}
              </option>
            </select>
          </div>
          <div class="form-field">
            <label :for="`sto-ver-${pIdx}`">{{ t('editor.storageVersion') }}</label>
            <select
              :id="`sto-ver-${pIdx}`"
              v-model="p.storage.plugin_version"
              @change="onPluginChange(pIdx, 'storage')"
            >
              <option
                v-for="v in versionsForBackend('storage', p.storage.plugin_id)"
                :key="v"
                :value="v"
              >
                {{ v }}
              </option>
            </select>
          </div>
        </div>

        <div
          v-if="isOfficialMcapEditorSupported(p.storage.plugin_id, p.storage.plugin_version, p.storage.config)"
          class="card"
          style="background: var(--bg-subtle)"
        >
          <strong>{{ t('editor.mcapBaseline') }}</strong>
          <div class="grid-2" style="margin-top: 8px">
            <div class="form-field" style="margin-bottom: 0">
              <label :for="`mcap-profile-${pIdx}`">{{ t('editor.mcapProfile') }}</label>
              <select
                :id="`mcap-profile-${pIdx}`"
                :value="(p.storage.config.profile as string) || 'ros2'"
                @change="
                  onMcapProfileChange(
                    p,
                    ($event.target as HTMLSelectElement).value as 'ros2' | 'generic',
                  )
                "
              >
                <option value="ros2">ros2</option>
                <option value="generic">generic</option>
              </select>
            </div>
            <div class="form-field" style="margin-bottom: 0">
              <label :for="`mcap-distro-${pIdx}`">{{ t('editor.optionalRosDistro') }}</label>
              <input
                :id="`mcap-distro-${pIdx}`"
                type="text"
                :placeholder="t('editor.rosDistroPlaceholder')"
                :disabled="p.storage.config.profile === 'generic'"
                :value="typeof p.storage.config.ros_distro === 'string' ? p.storage.config.ros_distro : ''"
                @input="onMcapRosDistroChange(p, ($event.target as HTMLInputElement).value)"
              />
            </div>
          </div>
          <div class="mono muted" style="margin-top: 6px">
            {{ t('editor.mcapSummary') }}
          </div>
        </div>
        <div v-else class="form-field">
          <label :for="`sto-raw-${pIdx}`">{{ t('editor.storageRaw') }}</label>
          <textarea
            :id="`sto-raw-${pIdx}`"
            v-model="stoRawJson[pIdx]"
            class="mono"
            rows="3"
            spellcheck="false"
          />
          <span v-if="rawJsonParseErrors[`sto-${pIdx}`]" class="field-error">
            {{ rawJsonParseErrors[`sto-${pIdx}`] }}
          </span>
        </div>

        <div class="row-actions" style="justify-content: space-between; margin: 12px 0 8px 0">
          <strong>{{ t('editor.streamsCount', { count: p.streams.length }) }}</strong>
          <button type="button" class="btn" @click="addStream(p, pIdx)">{{ t('editor.addStream') }}</button>
        </div>

        <div
          v-for="(s, sIdx) in p.streams"
          :key="sIdx"
          class="grid-4"
          style="padding: 8px; border: 1px solid var(--border-subtle); border-radius: 4px; margin-bottom: 8px"
        >
          <div class="form-field" style="margin-bottom: 0">
            <label>{{ s.stream_id ? t('editor.streamKeyLocked', { id: s.stream_id }) : t('editor.streamKeyNew') }}</label>
            <input
              v-model="s.stream_key"
              type="text"
              :disabled="Boolean(s.stream_id)"
              @change="syncRos2StreamsIfOfficial(p, pIdx)"
            />
          </div>
          <div class="form-field" style="margin-bottom: 0">
            <label>{{ t('editor.displayName') }}</label>
            <input v-model="s.name" type="text" />
          </div>
          <div class="form-field" style="margin-bottom: 0">
            <label>{{ t('editor.readinessPolicy') }}</label>
            <select v-model="s.readiness_policy">
              <option value="entry_ready">entry_ready</option>
              <option value="source_ready">source_ready</option>
            </select>
          </div>
          <div class="row-actions" style="align-self: end">
            <button
              v-if="s.stream_id"
              type="button"
              class="btn"
              @click="replaceStream(p, pIdx, sIdx)"
            >
              {{ t('editor.replaceStream') }}
            </button>
            <button
              type="button"
              class="btn btn-danger"
              :disabled="p.streams.length <= 1"
              @click="removeStream(p, pIdx, sIdx)"
            >
              {{ t('editor.removeStream') }}
            </button>
          </div>
        </div>
      </article>

      <div class="row-actions" style="margin-bottom: 16px">
        <button type="button" class="btn" @click="addPipeline" :disabled="!backendsAvailable">{{ t('editor.addPipeline') }}</button>
      </div>

      <article class="card">
        <h2 class="card-title">{{ t('editor.reviewSummary') }}</h2>
        <div style="font-size: 0.875rem">
          <div>

            {{ t('editor.pipelines') }} <strong>{{ draft.pipelines.length }}</strong> ({{ t('editor.required') }}
            <strong>{{ draft.pipelines.filter((p) => p.required).length }}</strong>)
          </div>
          <div v-if="mode === 'configure'" class="mono muted" style="margin-top: 6px">
            {{ t('editor.preservedPipelines', { value: diffSummary.preservedPipelines.join(', ') || t('common.none') }) }} ·
            {{ t('editor.addedPipelines', { value: diffSummary.addedPipelines }) }} ·
            {{ t('editor.removedPipelines', { value: diffSummary.removedPipelines.join(', ') || t('common.none') }) }} |
            {{ t('editor.removedStreams', { value: diffSummary.removedStreams.join(', ') || t('common.none') }) }}
          </div>
        </div>
        <div class="row-actions" style="margin-top: 12px">
          <button type="submit" class="btn btn-primary" :disabled="mutation.submitting.value">
            {{
              mutation.submitting.value
                ? t('editor.submitting')
                : mode === 'create'
                  ? t('editor.createTitle')
                  : t('editor.submitConfigure')
            }}
          </button>
        </div>
      </article>
    </form>
  </section>
</template>
