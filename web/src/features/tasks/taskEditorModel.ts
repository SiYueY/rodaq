import type {
  BackendCapabilityData,
  CapabilitiesData,
  PortablePipelineConfig,
  PortableTaskConfig,
} from '../../api/generated';

export const OFFICIAL_ROS2_PLUGIN_ID = 'com.rodaq.acquisition.ros2';
export const OFFICIAL_MCAP_PLUGIN_ID = 'com.rodaq.storage.mcap';

export const SUPPORTED_ROS2_EDITOR_VERSIONS = new Set<string>(['1.0.0']);
export const SUPPORTED_MCAP_EDITOR_VERSIONS = new Set<string>(['1.0.0']);

export interface FieldIssue {
  path: string;
  messageKey: string;
  params?: Record<string, string | number>;
}

export interface IdentityDiffSummary {
  preservedPipelines: string[];
  addedPipelines: number;
  removedPipelines: string[];
  preservedStreams: string[];
  addedStreams: number;
  removedStreams: string[];
}

export function isOfficialRos2EditorSupported(pluginId: string, pluginVersion: string, config: Record<string, unknown>): boolean {
  return pluginId === OFFICIAL_ROS2_PLUGIN_ID && SUPPORTED_ROS2_EDITOR_VERSIONS.has(pluginVersion) && config.format_version === '2.0';
}

export function isOfficialMcapEditorSupported(pluginId: string, pluginVersion: string, config: Record<string, unknown>): boolean {
  return pluginId === OFFICIAL_MCAP_PLUGIN_ID && SUPPORTED_MCAP_EDITOR_VERSIONS.has(pluginVersion) && config.format_version === '1.0';
}

export function buildQualifiedMcapConfig(
  profile: 'ros2' | 'generic' = 'ros2',
  rosDistro?: string,
): Record<string, unknown> {
  const cfg: Record<string, unknown> = {
    format_version: '1.0',
    profile,
    compression: 'none',
    chunk_mode: 'none',
    chunk_crc: false,
    message_index: false,
    summary: true,
  };
  if (profile === 'ros2' && rosDistro && rosDistro.trim().length > 0) {
    cfg.ros_distro = rosDistro.trim();
  }
  return cfg;
}

export function buildDefaultRos2Config(streamKeys: string[]): Record<string, unknown> {
  return {
    format_version: '2.0',
    domain_id: 0,
    executor_threads: 2,
    graph_poll_interval: { value: '500', unit: 'ms' },
    streams: streamKeys.map((streamKey) => ({
      stream_key: streamKey,
      topic: `/${streamKey}`,
      qos: { mode: 'adapt', depth: '10' },
    })),
  };
}

export function eligibleBackendsForRole(
  caps: CapabilitiesData | null,
  role: 'acquisition' | 'storage',
): BackendCapabilityData[] {
  if (!caps) {
    return [];
  }
  return caps.backends.filter(
    (b) => b.installed && b.allowed && b.role === role && b.support_status !== 'deferred',
  );
}

export function createDefaultTaskDraft(caps: CapabilitiesData | null): PortableTaskConfig {
  const acqList = eligibleBackendsForRole(caps, 'acquisition');
  const stoList = eligibleBackendsForRole(caps, 'storage');
  const acq = acqList[0];
  const sto = stoList[0];
  const defaultProfile = caps?.resource_profiles[0]?.name ?? 'default';
  const defaultRoot = caps?.output_roots[0]?.name ?? 'local';

  const acqPluginId = acq?.plugin_id ?? '';
  const acqPluginVer = acq?.plugin_version ?? '';
  const stoPluginId = sto?.plugin_id ?? '';
  const stoPluginVer = sto?.plugin_version ?? '';

  const acqConfig = isOfficialRos2EditorSupported(acqPluginId, acqPluginVer, { format_version: '2.0' })
    ? buildDefaultRos2Config(['s0'])
    : {};
  const stoConfig = isOfficialMcapEditorSupported(stoPluginId, stoPluginVer, { format_version: '1.0' })
    ? buildQualifiedMcapConfig()
    : {};

  return {
    format_version: '2.0',
    name: '',
    pipelines: acq && sto ? [
      {
        segment_policy: {
          mode: 'auto_rotation',
          max_duration_ms: 60_000,
          max_physical_bytes: null,
        },
        retention_policy: {
          mode: 'keep_all',
          max_duration_ms: null,
          max_physical_bytes: null,
        },
        required: true,
        resource_profile: defaultProfile,
        output_root: defaultRoot,
        acquisition: {
          plugin_id: acqPluginId,
          plugin_version: acqPluginVer,
          config: acqConfig,
        },
        storage: {
          plugin_id: stoPluginId,
          plugin_version: stoPluginVer,
          config: stoConfig,
        },
        streams: [
          {
            stream_key: 's0',
            name: 's0',
            readiness_policy: 'entry_ready',
          },
        ],
      },
    ] : [],
  };
}

function canonicalPositiveDecimal(value: unknown, maximum: number): boolean {
  return typeof value === 'string' && /^[1-9][0-9]*(?![\s\S])/.test(value) && Number(value) <= maximum;
}

export function validateTaskDraft(
  draft: PortableTaskConfig,
  caps: CapabilitiesData | null,
): FieldIssue[] {
  const issues: FieldIssue[] = [];
  if (draft.format_version !== '2.0' || 'segment_policy' in draft || 'retention_policy' in draft) {
    issues.push({ path: '/format_version', messageKey: 'validation.formatVersion' });
  }
  if (draft.name && new TextEncoder().encode(draft.name).length > 128) {
    issues.push({ path: '/name', messageKey: 'validation.taskName' });
  }
  if (!draft.pipelines.length) {
    issues.push({ path: '/pipelines', messageKey: 'validation.pipelineRequired' });
  }

  draft.pipelines.forEach((p: PortablePipelineConfig, pIdx: number) => {
    const base = `/pipelines/${pIdx}`;
    for (const key of ['segment_policy', 'retention_policy'] as const) {
      const policy = p[key];
      const disabled = key === 'segment_policy' ? 'boundary_only' : 'keep_all';
      const enabled = key === 'segment_policy' ? 'auto_rotation' : 'rolling';
      const validLimit = (value: unknown, maximum: number) =>
        value === null || (typeof value === 'number' && Number.isSafeInteger(value) && value > 0 && value <= maximum);
      if (!policy || ![disabled, enabled].includes(policy.mode) ||
          !validLimit(policy.max_duration_ms, 9223372036854) ||
          !validLimit(policy.max_physical_bytes, Number.MAX_SAFE_INTEGER) ||
          (policy.mode === disabled
            ? policy.max_duration_ms !== null || policy.max_physical_bytes !== null
            : policy.max_duration_ms === null && policy.max_physical_bytes === null)) {
        issues.push({ path: `${base}/${key}`, messageKey: key === 'segment_policy' ? 'validation.segmentBound' : 'validation.rollingBound' });
      }
    }

    if (!p.resource_profile) {
      issues.push({ path: `${base}/resource_profile`, messageKey: 'validation.resourceProfile' });
    }
    if (!p.output_root) {
      issues.push({ path: `${base}/output_root`, messageKey: 'validation.outputRoot' });
    }
    if (!p.acquisition.plugin_id || !p.acquisition.plugin_version) {
      issues.push({
        path: `${base}/acquisition`,
        messageKey: 'validation.acquisitionExact',
      });
    }
    if (!p.storage.plugin_id || !p.storage.plugin_version) {
      issues.push({
        path: `${base}/storage`,
        messageKey: 'validation.storageExact',
      });
    }
    if (caps) {
      const acqAllowed = eligibleBackendsForRole(caps, 'acquisition').some(
        (b) =>
          b.plugin_id === p.acquisition.plugin_id &&
          b.plugin_version === p.acquisition.plugin_version,
      );
      if (!acqAllowed) {
        issues.push({
          path: `${base}/acquisition/plugin_version`,
          messageKey: 'validation.acquisitionUnavailable',
          params: { plugin: `${p.acquisition.plugin_id}@${p.acquisition.plugin_version}` },
        });
      }
      const stoAllowed = eligibleBackendsForRole(caps, 'storage').some(
        (b) =>
          b.plugin_id === p.storage.plugin_id && b.plugin_version === p.storage.plugin_version,
      );
      if (!stoAllowed) {
        issues.push({
          path: `${base}/storage/plugin_version`,
          messageKey: 'validation.storageUnavailable',
          params: { plugin: `${p.storage.plugin_id}@${p.storage.plugin_version}` },
        });
      }
    }
    if (!p.streams.length) {
      issues.push({ path: `${base}/streams`, messageKey: 'validation.streamRequired' });
    }
    if (isOfficialRos2EditorSupported(p.acquisition.plugin_id, p.acquisition.plugin_version, p.acquisition.config)) {
      const ros2 = p.acquisition.config;
      const threads = ros2.executor_threads ?? 2;
      if (typeof threads !== 'number' || !Number.isInteger(threads) || threads < 1 || threads > 8) {
        issues.push({ path: `${base}/acquisition/config/executor_threads`, messageKey: 'validation.ros2Threads' });
      }
      if (ros2.graph_poll_interval !== undefined) {
        const interval = ros2.graph_poll_interval as Record<string, unknown> | null;
        const multiplier = interval && typeof interval.unit === 'string'
          ? ({ ns: 1, us: 1000, ms: 1000000, s: 1000000000 } as Record<string, number>)[interval.unit]
          : undefined;
        if (!interval || !multiplier || !canonicalPositiveDecimal(interval.value, 60000000000 / multiplier)) {
          issues.push({ path: `${base}/acquisition/config/graph_poll_interval`, messageKey: 'validation.ros2PollInterval' });
        }
      }
      if (Array.isArray(ros2.streams)) {
        ros2.streams.forEach((stream: { qos?: { depth?: unknown } }, index: number) => {
          if (stream?.qos?.depth !== undefined && !canonicalPositiveDecimal(stream.qos.depth, 1000000)) {
            issues.push({ path: `${base}/acquisition/config/streams/${index}/qos/depth`, messageKey: 'validation.ros2Depth' });
          }
        });
      }
    }
    if (isOfficialMcapEditorSupported(p.storage.plugin_id, p.storage.plugin_version, p.storage.config)) {
      const mcapCfg = p.storage.config;
      if (mcapCfg.summary !== undefined && mcapCfg.summary !== true) {
        issues.push({ path: `${base}/storage/config/summary`, messageKey: 'validation.mcapSummary' });
      }
      const profile = mcapCfg.profile ?? 'ros2';
      if (profile !== 'ros2' && profile !== 'generic') {
        issues.push({
          path: `${base}/storage/config/profile`,
          messageKey: 'validation.mcapProfile',
        });
      }
      if ('ros_distro' in mcapCfg && mcapCfg.ros_distro !== undefined) {
        if (profile === 'generic') {
          issues.push({
            path: `${base}/storage/config/ros_distro`,
            messageKey: 'validation.mcapGenericDistro',
          });
        } else if (
          typeof mcapCfg.ros_distro !== 'string' ||
          !/^[a-z][a-z0-9_-]{0,31}$/.test(mcapCfg.ros_distro)
        ) {
          issues.push({
            path: `${base}/storage/config/ros_distro`,
            messageKey: 'validation.rosDistro',
          });
        }
      }
    }
    const seenKeys = new Set<string>();
    p.streams.forEach((s, sIdx) => {
      if (!s.stream_key || !/^[!-~]{1,128}$/.test(s.stream_key)) {
        issues.push({
          path: `${base}/streams/${sIdx}/stream_key`,
          messageKey: 'validation.streamKey',
        });
      } else if (seenKeys.has(s.stream_key)) {
        issues.push({
          path: `${base}/streams/${sIdx}/stream_key`,
          messageKey: 'validation.duplicateStreamKey',
          params: { streamKey: s.stream_key },
        });
      } else {
        seenKeys.add(s.stream_key);
      }
    });
  });

  return issues;
}

export function computeIdentityDiff(
  original: PortableTaskConfig | null,
  draft: PortableTaskConfig,
): IdentityDiffSummary {
  const origPipes = new Set<string>();
  const origStreams = new Set<string>();
  if (original) {
    for (const p of original.pipelines) {
      if (p.pipeline_id) {
        origPipes.add(p.pipeline_id);
      }
      for (const s of p.streams) {
        if (s.stream_id) {
          origStreams.add(s.stream_id);
        }
      }
    }
  }
  const keptPipes = new Set<string>();
  const keptStreams = new Set<string>();
  let addedPipelines = 0;
  let addedStreams = 0;
  for (const p of draft.pipelines) {
    if (p.pipeline_id && origPipes.has(p.pipeline_id)) {
      keptPipes.add(p.pipeline_id);
    } else {
      addedPipelines += 1;
    }
    for (const s of p.streams) {
      if (s.stream_id && origStreams.has(s.stream_id)) {
        keptStreams.add(s.stream_id);
      } else {
        addedStreams += 1;
      }
    }
  }
  return {
    preservedPipelines: Array.from(keptPipes),
    addedPipelines,
    removedPipelines: Array.from(origPipes).filter((id) => !keptPipes.has(id)),
    preservedStreams: Array.from(keptStreams),
    addedStreams,
    removedStreams: Array.from(origStreams).filter((id) => !keptStreams.has(id)),
  };
}

export function serializeTaskConfig(draft: PortableTaskConfig, preserveIds: boolean): string {
  const cleaned: Record<string, unknown> = {
    format_version: '2.0',
    pipelines: draft.pipelines.map((p) => {
      const pipeObj: Record<string, unknown> = {
        segment_policy: { ...p.segment_policy },
        retention_policy: { ...p.retention_policy },
        required: p.required,
        resource_profile: p.resource_profile,
        output_root: p.output_root,
        acquisition: {
          plugin_id: p.acquisition.plugin_id,
          plugin_version: p.acquisition.plugin_version,
          config: p.acquisition.config,
        },
        storage: {
          plugin_id: p.storage.plugin_id,
          plugin_version: p.storage.plugin_version,
          config: p.storage.config,
        },
        streams: p.streams.map((s) => {
          const stObj: Record<string, unknown> = {
            stream_key: s.stream_key,
            readiness_policy: s.readiness_policy,
          };
          if (preserveIds && s.stream_id) {
            stObj.stream_id = s.stream_id;
          }
          if (s.name && s.name.trim().length > 0) {
            stObj.name = s.name;
          }
          return stObj;
        }),
      };
      if (preserveIds && p.pipeline_id) {
        pipeObj.pipeline_id = p.pipeline_id;
      }
      return pipeObj;
    }),
  };
  if (draft.name && draft.name.trim().length > 0) {
    cleaned.name = draft.name;
  }
  return JSON.stringify(cleaned, null, 2);
}

export function serializePortableConfig(draft: PortableTaskConfig): string {
  return serializeTaskConfig(draft, false);
}

// Import is a portable template. Existing identities can only come from active GET.
export function importPortableConfig(raw: string): PortableTaskConfig {
  const value = JSON.parse(raw) as PortableTaskConfig;
  if (!value || value.format_version !== '2.0' || !Array.isArray(value.pipelines) ||
      'segment_policy' in value || 'retention_policy' in value) {
    throw new Error('Expected TaskConfig 2.0 with per-Pipeline policies');
  }
  const checkFields = (object: object, allowed: string[]) => {
    if (Object.keys(object).some(key => !allowed.includes(key))) {
      throw new Error('Unknown configuration field');
    }
  };
  checkFields(value, ['format_version', 'name', 'pipelines']);
  for (const pipe of value.pipelines) {
    if (!pipe || !pipe.acquisition || !pipe.storage || !Array.isArray(pipe.streams) ||
        !pipe.segment_policy || !pipe.retention_policy) {
      throw new Error('Incomplete Pipeline configuration');
    }
    checkFields(pipe, ['pipeline_id', 'required', 'resource_profile', 'output_root',
      'acquisition', 'storage', 'streams', 'segment_policy', 'retention_policy']);
    for (const policy of [pipe.segment_policy, pipe.retention_policy]) {
      checkFields(policy, ['mode', 'max_duration_ms', 'max_physical_bytes']);
    }
    for (const plugin of [pipe.acquisition, pipe.storage]) {
      checkFields(plugin, ['plugin_id', 'plugin_version', 'config']);
    }
    for (const stream of pipe.streams) {
      checkFields(stream, ['stream_id', 'stream_key', 'name', 'readiness_policy']);
    }
  }
  if (validateTaskDraft(value, null).length) {
    throw new Error('Invalid TaskConfig 2.0');
  }
  return JSON.parse(serializePortableConfig(value)) as PortableTaskConfig;
}
