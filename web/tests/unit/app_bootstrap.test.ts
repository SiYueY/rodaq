import { expect, it, vi } from 'vitest';
import { createAppStore } from '../../src/composables/useApp';

const response = (data: object) =>
  Response.json({ api_version: { major: 3, minor: 0 }, request_id: 'req-test', data });
const ready = () => response({ server_phase: 'ready' });
const capabilities = () => response({ api_limits: { recommended_polling_floor_ms: 750 } });

it('enters the local application directly without credentials', async () => {
  const fetcher = vi.fn<typeof fetch>().mockResolvedValueOnce(ready()).mockResolvedValueOnce(capabilities());
  const app = createAppStore(fetcher);

  expect(app.lifecycle).toBe('Bootstrapping');
  await app.bootstrap();

  expect(app.lifecycle).toBe('Ready');
  expect(app.serverPhase).toBe('ready');
  expect(app.pollingFloorMs).toBe(750);
  expect(fetcher).toHaveBeenCalledTimes(2);
  for (const [, init] of fetcher.mock.calls) {
    const headers = init?.headers as Record<string, string>;
    expect(headers.Authorization).toBeUndefined();
    expect(headers.Cookie).toBeUndefined();
    expect(headers['RoDAQ-API-Version']).toBe('3.0');
  }
});

it('does not allow an older bootstrap response to overwrite a newer connection state', async () => {
  let resolveFirst!: (response: Response) => void;
  const pending = new Promise<Response>((resolve) => {
    resolveFirst = resolve;
  });
  const fetcher = vi.fn<typeof fetch>()
    .mockReturnValueOnce(pending)
    .mockResolvedValueOnce(ready())
    .mockResolvedValueOnce(capabilities());
  const app = createAppStore(fetcher);

  const oldBootstrap = app.bootstrap();
  const currentBootstrap = app.bootstrap();
  await currentBootstrap;
  resolveFirst(response({ server_phase: 'failed' }));
  await oldBootstrap;

  expect(app.lifecycle).toBe('Ready');
  expect(app.serverPhase).toBe('ready');
  expect(fetcher).toHaveBeenCalledTimes(3);
});
