import { expect, it, vi } from 'vitest';
import { createSessionStore } from '../../src/composables/useSession';

const response = (data: object) => Response.json({ data });
const ready = () => response({ server_phase: 'ready' });

it('does not let a pending login restore a logged-out session', async () => {
  let resolve!: (response: Response) => void;
  const pending = new Promise<Response>((complete) => { resolve = complete; });
  const fetcher = vi.fn<typeof fetch>().mockReturnValueOnce(pending);
  const session = createSessionStore(fetcher);
  const login = session.login('old');
  session.logout();
  resolve(ready());
  await login;
  expect(session.authenticated).toBe(false);
  expect(session.systemSnapshot).toBeNull();
  expect(fetcher).toHaveBeenCalledTimes(1);
});

it.each([401, 200])('ignores old-session global errors (HTTP %i)', async (status) => {
  let resolve!: (response: Response) => void;
  const pending = new Promise<Response>((complete) => { resolve = complete; });
  const fetcher = vi.fn<typeof fetch>()
    .mockResolvedValueOnce(ready())
    .mockResolvedValueOnce(response({}))
    .mockReturnValueOnce(pending)
    .mockResolvedValueOnce(ready())
    .mockResolvedValueOnce(response({}));
  const session = createSessionStore(fetcher);
  await session.login('old');
  const oldRequest = session.api.request({
    method: 'GET', path: '/api/system', timeoutMs: 1000,
  }).catch((err: unknown) => err);
  await session.login('new');
  resolve(new Response('{}', {
    status,
    headers: status === 200 ? { 'RoDAQ-API-Version': '2.0' } : {},
  }));
  await oldRequest;
  expect(session.lifecycle).toBe('AuthenticatedReady');
  expect(session.authenticated).toBe(true);
});
