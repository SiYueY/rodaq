import { describe, expect, it } from 'vitest';
import { flushPromises, mount } from '@vue/test-utils';
import { createMemoryHistory, createRouter } from 'vue-router';
import TaskEditorPage from '../../src/features/tasks/TaskEditorPage.vue';
import { APP_STORE_KEY, createAppStore } from '../../src/composables/useApp';

const id = '11111111-1111-4111-8111-111111111111';
const caps = {
  application_version: '0.1.0',
  backends: ['acquisition', 'storage'].map(role => ({
    plugin_id: role === 'acquisition' ? 'com.rodaq.acquisition.ros2' : 'com.rodaq.storage.mcap',
    plugin_version: '1.0.0', role, installed: true, allowed: true, support_status: 'supported',
  })),
  output_roots: [{ name: 'local' }], resource_profiles: [{ name: 'default' }],
  limits: { recommended_polling_floor_ms: 1000 },
};

async function editor(format: string | null) {
  const opaque = { format_version: format, vendor: { untouched: [true, null, 'future'] } };
  const fetchImpl: typeof fetch = async input => {
    const url = String(input);
    const data = url === '/api/system' ? { server_phase: 'ready', core_ready: true }
      : url === '/api/capabilities' ? { ...caps, backends: format === null ? [] : caps.backends }
      : url.endsWith('/config') ? {
        format_version: '2.0', name: 'raw-draft',
        pipelines: [{
          segment_policy: { mode: 'auto_rotation', max_duration_ms: 1000, max_physical_bytes: null },
          retention_policy: { mode: 'keep_all', max_duration_ms: null, max_physical_bytes: null },
          pipeline_id: '1', required: true, resource_profile: 'default', output_root: 'local',
          acquisition: { plugin_id: 'com.rodaq.acquisition.ros2', plugin_version: '1.0.0', config: opaque },
          storage: { plugin_id: 'com.rodaq.storage.mcap', plugin_version: '1.0.0', config: { format_version: '99.0' } },
          streams: [{ stream_id: '1', stream_key: 's0', readiness_policy: 'entry_ready' }],
        }],
      } : {
        task_id: id, config_version: 'cfg-1', control_generation: '1', desired_state: 'stopped',
        execution_condition: 'idle', freshness: { state: 'fresh', age_ms: 0 },
      };
    return Response.json(url.endsWith('/config') ? data : { api_version: { major: 3, minor: 0 }, request_id: 'editor-test', data },
      { headers: { ETag: '"cfg-1"' } });
  };
  const app = createAppStore(fetchImpl);
  await app.bootstrap();
  const router = createRouter({ history: createMemoryHistory(), routes: [
    { path: '/tasks/new', component: TaskEditorPage },
    { path: '/tasks/:taskId/config', component: TaskEditorPage },
  ] });
  await router.push(format === null ? '/tasks/new' : `/tasks/${id}/config`);
  await router.isReady();
  const wrapper = mount(TaskEditorPage, { global: { plugins: [router], provide: { [APP_STORE_KEY as symbol]: app } } });
  await flushPromises();
  return { wrapper, opaque };
}

describe('Task Editor private contract and Backend availability', () => {
  it('renders an unavailable state and no creation form without a Backend', async () => {
    const { wrapper } = await editor(null);
    expect(wrapper.text()).toContain('A Task cannot be created');
    expect(wrapper.find('form').exists()).toBe(false);
    expect(wrapper.text()).not.toContain('rodaq.fake');
    wrapper.unmount();
  });

  it.each(['1.0', '99.0'])('renders ROS 2 private %s as raw JSON without rewriting it', async format => {
    const { wrapper, opaque } = await editor(format);
    expect(wrapper.find('#ros2-topic-0-0').exists()).toBe(false);
    const raw = wrapper.get<HTMLTextAreaElement>('#acq-raw-0').element.value;
    expect(JSON.parse(raw)).toEqual(opaque);
    expect(JSON.parse(wrapper.get<HTMLTextAreaElement>('#sto-raw-0').element.value)).toEqual({ format_version: '99.0' });
    wrapper.unmount();
  });
});

it('edits Pipeline policies and clears disabled limits before portable import', async () => {
  const { wrapper } = await editor('99.0');
  await wrapper.get('#segment-mode-0').setValue('boundary_only');
  expect(wrapper.get<HTMLInputElement>('#seg-duration-ms-0').element.disabled).toBe(true);
  expect(wrapper.get<HTMLInputElement>('#seg-duration-ms-0').element.value).toBe('');
  await wrapper.get('#retention-mode-0').setValue('rolling');
  await wrapper.get('#ret-bytes-0').setValue('100');
  expect(wrapper.get<HTMLInputElement>('#ret-bytes-0').element.value).toBe('100');
  await wrapper.get('#retention-mode-0').setValue('keep_all');
  expect(wrapper.find('#ret-bytes-0').exists()).toBe(false);
  wrapper.unmount();
});
