import { describe, expect, it } from 'vitest';
import type { CapabilitiesData, PortableTaskConfig } from '../../src/api/generated';
import {
  buildDefaultRos2Config,
  buildQualifiedMcapConfig,
  computeIdentityDiff,
  createDefaultTaskDraft,
  eligibleBackendsForRole,
  isOfficialMcapEditorSupported,
  isOfficialRos2EditorSupported,
  OFFICIAL_MCAP_PLUGIN_ID,
  OFFICIAL_ROS2_PLUGIN_ID,
  serializePortableConfig,
  serializeTaskConfig,
  importPortableConfig,
  validateTaskDraft,
} from '../../src/features/tasks/taskEditorModel';

const SAMPLE_CAPS: CapabilitiesData = {
  application_version: '0.1.0',
  backends: [
    {
      plugin_id: OFFICIAL_ROS2_PLUGIN_ID,
      plugin_version: '1.0.0',
      role: 'acquisition',
      installed: true,
      allowed: true,
      support_status: 'required',
      qualification_status: 'qualified',
    },
    {
      plugin_id: OFFICIAL_MCAP_PLUGIN_ID,
      plugin_version: '1.0.0',
      role: 'storage',
      installed: true,
      allowed: true,
      support_status: 'required',
      qualification_status: 'qualified',
    },
    {
      plugin_id: 'com.rodaq.storage.deferred_future',
      plugin_version: '1.0.0',
      role: 'storage',
      installed: true,
      allowed: true,
      support_status: 'deferred',
      qualification_status: 'not_qualified',
    },
  ],
  resource_profiles: [
    {
      name: 'default',
      allowed: true,
      max_segment_physical_bytes: 1048576,
      max_streams_per_pipeline: 16,
    },
  ],
  output_roots: [
    { name: 'local', allowed: true, writable: true, free_bytes: 104857600, pressure: 'normal' },
  ],
  api_limits: {
    max_request_body_bytes: 1048576,
    max_page_size: 200,
    recommended_polling_floor_ms: 1000,
  },
};

describe('Task Editor supported-plugin table & simplified Portable TaskConfig (WEB-E2E-002/013)', () => {
  it('gates official ROS 2 and MCAP editors strictly on exact plugin_id + plugin_version + private format_version', () => {
    expect(isOfficialRos2EditorSupported(OFFICIAL_ROS2_PLUGIN_ID, '1.0.0', { format_version: '2.0' })).toBe(true);
    expect(isOfficialRos2EditorSupported(OFFICIAL_ROS2_PLUGIN_ID, '2.0.0', { format_version: '2.0' })).toBe(false);
    expect(isOfficialRos2EditorSupported('other.plugin', '1.0.0', { format_version: '2.0' })).toBe(false);

    expect(isOfficialMcapEditorSupported(OFFICIAL_MCAP_PLUGIN_ID, '1.0.0', { format_version: '1.0' })).toBe(true);
    expect(isOfficialMcapEditorSupported(OFFICIAL_MCAP_PLUGIN_ID, '1.1.0', { format_version: '1.0' })).toBe(false);
    expect(isOfficialRos2EditorSupported(OFFICIAL_ROS2_PLUGIN_ID, '1.0.0', { format_version: '1.0' })).toBe(false);
    expect(isOfficialMcapEditorSupported(OFFICIAL_MCAP_PLUGIN_ID, '1.0.0', { format_version: '2.0' })).toBe(false);

    const mcapDefault = buildQualifiedMcapConfig();
    expect(mcapDefault.format_version).toBe('1.0');
    expect(mcapDefault.profile).toBe('ros2');
    expect(mcapDefault.summary).toBe(true);
    expect('rosbag2_metadata' in mcapDefault).toBe(false);
    expect('ros_distro' in mcapDefault).toBe(false);

    const mcapGeneric = buildQualifiedMcapConfig('generic', 'humble');
    expect(mcapGeneric.profile).toBe('generic');
    expect('ros_distro' in mcapGeneric).toBe(false);

    const mcapDistro = buildQualifiedMcapConfig('ros2', 'humble');
    expect(mcapDistro.ros_distro).toBe('humble');

    expect(buildDefaultRos2Config(['cam']).format_version).toBe('2.0');
  });

  it('requires Summary for official MCAP 1.0 without rewriting submitted private values', () => {
    const draft = createDefaultTaskDraft(SAMPLE_CAPS);
    for (const value of [false, 0, 'true', null]) {
      draft.pipelines[0].storage.config.summary = value;
      expect(validateTaskDraft(draft, SAMPLE_CAPS).some(x => x.path.endsWith('/storage/config/summary'))).toBe(true);
      expect(JSON.parse(serializePortableConfig(draft)).pipelines[0].storage.config.summary).toEqual(value);
    }
    delete draft.pipelines[0].storage.config.summary;
    expect(validateTaskDraft(draft, SAMPLE_CAPS).some(x => x.path.endsWith('/storage/config/summary'))).toBe(false);
  });

  it('does not invent Backend IDs or third-party private fields', () => {
    expect(createDefaultTaskDraft(null).pipelines).toEqual([]);
    expect(createDefaultTaskDraft({ ...SAMPLE_CAPS, backends: [] }).pipelines).toEqual([]);
    const thirdParty = { ...SAMPLE_CAPS, backends: SAMPLE_CAPS.backends.map(b => ({ ...b, plugin_id: `third.${b.role}` })) };
    const draft = createDefaultTaskDraft(thirdParty);
    expect(draft.pipelines[0].acquisition.config).toEqual({});
    expect(draft.pipelines[0].storage.config).toEqual({});
  });

  it('preserves unknown private versions and unrecognized content through serialization', () => {
    const draft = createDefaultTaskDraft(SAMPLE_CAPS);
    const opaque = { format_version: '99.0', future: { fields: [true, null, 'untouched'] } };
    draft.pipelines[0].acquisition.config = opaque;
    draft.pipelines[0].storage.config = { ...opaque, vendor: 'storage' };
    const encoded = JSON.parse(serializePortableConfig(draft)) as PortableTaskConfig;
    expect(encoded.pipelines[0].acquisition.config).toEqual(opaque);
    expect(encoded.pipelines[0].storage.config).toEqual({ ...opaque, vendor: 'storage' });
  });

  it('uses the same thread, decimal and duration boundaries as ROS 2 Schema/Parser', () => {
    const draft = createDefaultTaskDraft(SAMPLE_CAPS);
    for (const threads of [0, 1, 8, 9]) {
      draft.pipelines[0].acquisition.config.executor_threads = threads;
      expect(validateTaskDraft(draft, SAMPLE_CAPS).some(i => i.path.endsWith('/executor_threads'))).toBe(threads === 0 || threads === 9);
    }
    draft.pipelines[0].acquisition.config.executor_threads = 2;
    for (const depth of ['1', '1000000', '0', '01', '+1', '1\n', '1000001', 10]) {
      const ros2 = draft.pipelines[0].acquisition.config;
      (ros2.streams as { qos: { depth: unknown } }[])[0].qos.depth = depth;
      expect(validateTaskDraft(draft, SAMPLE_CAPS).some(i => i.path.endsWith('/depth'))).toBe(!['1', '1000000'].includes(depth as string));
    }
    for (const interval of [{value:'60',unit:'s'}, {value:'60001',unit:'ms'}, {value:500,unit:'ms'}, {value:'01',unit:'ns'}]) {
      draft.pipelines[0].acquisition.config.graph_poll_interval = interval;
      expect(validateTaskDraft(draft, SAMPLE_CAPS).some(i => i.path.endsWith('/graph_poll_interval'))).toBe(interval.unit !== 's');
    }
  });

  it('rejects ros_distro combined with generic MCAP profile in draft validation', () => {
    const draft = createDefaultTaskDraft(SAMPLE_CAPS);
    draft.pipelines[0].storage.config = {
      format_version: '1.0',
      profile: 'generic',
      ros_distro: 'humble',
    };
    const issues = validateTaskDraft(draft, SAMPLE_CAPS);
    expect(issues.some((i) => i.path.endsWith('/storage/config/ros_distro'))).toBe(true);
  });

  it('excludes deferred backends and serializes simplified Portable TaskConfig without obsolete policy fields', () => {
    const storageList = eligibleBackendsForRole(SAMPLE_CAPS, 'storage');
    expect(storageList.map((b) => b.plugin_id)).toEqual([OFFICIAL_MCAP_PLUGIN_ID]);

    const draft = createDefaultTaskDraft(SAMPLE_CAPS);
    expect(validateTaskDraft(draft, SAMPLE_CAPS)).toEqual([]);

    draft.pipelines[0].retention_policy.mode = 'rolling';
    const issues = validateTaskDraft(draft, SAMPLE_CAPS);
    expect(issues.some((i) => i.path === '/pipelines/0/retention_policy')).toBe(true);

    draft.pipelines[0].retention_policy.max_duration_ms = 300_000;
    expect(validateTaskDraft(draft, SAMPLE_CAPS)).toEqual([]);

    const json = serializePortableConfig(draft);
    expect(JSON.parse(json).format_version).toBe('2.0');
    expect(json).toContain('"max_duration_ms": 60000');
    expect(json).not.toContain('recording_mode');
    expect(json).not.toContain('start_policy');
    expect(json).not.toContain('recovery_policy');
    expect(json).not.toContain('include_previous_continuous');
  });

  it('computes explicit pipeline_id and stream_id preservation/add/remove diff', () => {
    const original: PortableTaskConfig = createDefaultTaskDraft(SAMPLE_CAPS);
    original.pipelines[0].pipeline_id = '101';
    original.pipelines[0].streams = [
      { stream_id: '201', stream_key: 's0', name: 's0', readiness_policy: 'entry_ready' },
      { stream_id: '202', stream_key: 's1', name: 's1', readiness_policy: 'entry_ready' },
    ];

    const edited: PortableTaskConfig = JSON.parse(JSON.stringify(original)) as PortableTaskConfig;
    edited.pipelines[0].streams = [
      edited.pipelines[0].streams[0],
      { stream_key: 's1', name: 's1-replaced', readiness_policy: 'source_ready' },
    ];

    const diff = computeIdentityDiff(original, edited);
    expect(diff.preservedPipelines).toEqual(['101']);
    expect(diff.removedPipelines).toEqual([]);
    expect(diff.addedPipelines).toBe(0);
    expect(diff.preservedStreams).toEqual(['201']);
    expect(diff.removedStreams).toEqual(['202']);
    expect(diff.addedStreams).toBe(1);
  });
});

describe('Config 2.0 identity and Pipeline policy contract', () => {
  it('preserves active IDs only for Configure and imports an ID-free template', () => {
    const draft = createDefaultTaskDraft(SAMPLE_CAPS);
    draft.pipelines[0].pipeline_id = '18446744073709551615';
    draft.pipelines[0].streams[0].stream_id = '9';
    const second = structuredClone(draft.pipelines[0]);
    delete second.pipeline_id;
    delete second.streams[0].stream_id;
    second.segment_policy = { mode: 'boundary_only', max_duration_ms: null, max_physical_bytes: null };
    second.retention_policy = { mode: 'rolling', max_duration_ms: null, max_physical_bytes: 100 };
    draft.pipelines.push(second);
    expect(validateTaskDraft(draft, SAMPLE_CAPS)).toEqual([]);
    expect(JSON.parse(serializeTaskConfig(draft, true)).pipelines[0].pipeline_id).toBe('18446744073709551615');
    const portable = JSON.parse(serializePortableConfig(draft));
    expect(portable).not.toHaveProperty('segment_policy');
    expect(portable.pipelines[0]).not.toHaveProperty('pipeline_id');
    expect(portable.pipelines[0].streams[0]).not.toHaveProperty('stream_id');
    expect(portable.pipelines[1].retention_policy.max_physical_bytes).toBe(100);
    expect(importPortableConfig(serializeTaskConfig(draft, true))).toEqual(portable);
  });
  it.each([0, -1, 1.5, 9223372036855, undefined])('rejects invalid duration %s', value => {
    const draft = createDefaultTaskDraft(SAMPLE_CAPS);
    draft.pipelines[0].segment_policy.max_duration_ms = value as number;
    expect(validateTaskDraft(draft, null).some(i => i.path === '/pipelines/0/segment_policy')).toBe(true);
  });
  it('rejects old root policy and does not rewrite plugin private versions', () => {
    const draft = createDefaultTaskDraft(SAMPLE_CAPS);
    expect(importPortableConfig(serializePortableConfig(draft)).pipelines[0].storage.config.format_version).toBe('1.0');
    expect(() => importPortableConfig(JSON.stringify({ ...draft, format_version: '1.0' }))).toThrow();
  });
});
