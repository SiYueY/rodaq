import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { describe, expect, it, vi } from 'vitest';
import { parse as parseYaml } from 'yaml';
import { CLIENT_TIMEOUTS, createApiClient } from '../../src/api/client';
import { CLOSED_ENUM_VALUES, type SystemData } from '../../src/api/generated';

const HERE = path.dirname(fileURLToPath(import.meta.url));
const OPENAPI_PATH = path.resolve(HERE, '../../../server/api/openapi.yaml');

describe('OpenAPI 3.1 local application contract', () => {
  it('matches the no-auth local API contract and closed enums', () => {
    const raw = fs.readFileSync(OPENAPI_PATH, 'utf8');
    const doc = parseYaml(raw) as {
      openapi: string;
      info: { version: string };
      security?: unknown;
      paths: Record<string, Record<string, { responses?: Record<string, unknown> }>>;
      components: { securitySchemes?: unknown; schemas: Record<string, { enum?: string[] }> };
    };
    expect(doc.openapi).toBe('3.1.0');
    expect(doc.info.version).toBe('2.0.0');
    expect(doc.security).toBeUndefined();
    expect(doc.components.securitySchemes).toBeUndefined();

    const paths = Object.keys(doc.paths);
    expect(paths.length).toBeGreaterThanOrEqual(11);
    expect(paths).not.toContain('/api/session');
    for (const [pathName, operations] of Object.entries(doc.paths)) {
      expect(pathName.startsWith('/api/')).toBe(true);
      expect(pathName.includes('/api/v1/')).toBe(false);
      for (const [method, operation] of Object.entries(operations)) {
        if (['get', 'post', 'put', 'delete', 'head', 'patch'].includes(method)) {
          expect(operation.responses?.['401']).toBeUndefined();
        }
      }
    }

    for (const [schemaName, expectedValues] of Object.entries(CLOSED_ENUM_VALUES)) {
      const schema = doc.components.schemas[schemaName];
      expect(schema, `Missing schema ${schemaName} in OpenAPI`).toBeDefined();
      expect(schema.enum).toEqual([...expectedValues]);
    }
  });

  it('sends only API version metadata, no credentials, and fails closed on API major mismatch', async () => {
    let incompatibleCount = 0;
    const mockFetch = vi.fn<typeof fetch>();
    const client = createApiClient(
      {
        onApiIncompatible: () => {
          incompatibleCount += 1;
        },
      },
      mockFetch,
    );

    mockFetch.mockResolvedValueOnce(
      new Response(
        JSON.stringify({
          api_version: { major: 2, minor: 2 },
          request_id: 'req-1',
          data: {
            server_phase: 'ready',
            core_ready: true,
            resources: { cpu_cores: 0.5, rss_bytes: 1024, threads: 4, open_fds: 20 },
            volumes: [],
            backlog: { commit_items: 0, commit_bytes: 0, active_downloads: 0 },
            captured_at: '2026-11-27T08:00:00Z',
            snapshot_sequence: '1',
            freshness: { state: 'fresh', age_ms: 0 },
            future_optional_field: { ignored: true },
          },
        }),
        {
          status: 200,
          headers: {
            'Content-Type': 'application/json',
            'RoDAQ-API-Version': '2.2',
            'RoDAQ-Request-ID': 'req-1',
          },
        },
      ),
    );
    const sys = await client.request<SystemData>({
      method: 'GET',
      path: '/api/system',
      timeoutMs: CLIENT_TIMEOUTS.system,
    });
    expect(sys.server_phase).toBe('ready');
    expect(incompatibleCount).toBe(0);
    const firstCall = mockFetch.mock.calls[0];
    const firstHeaders = firstCall[1]?.headers as Record<string, string>;
    expect(firstHeaders['RoDAQ-API-Version']).toBe('2.0');
    expect(firstHeaders['Authorization']).toBeUndefined();
    expect(firstHeaders['Cookie']).toBeUndefined();
    expect(firstHeaders['RoDAQ-CSRF-Token']).toBeUndefined();
    expect(firstCall[1]?.credentials).toBe('omit');

    mockFetch.mockResolvedValueOnce(
      new Response(
        JSON.stringify({
          api_version: { major: 1, minor: 0 },
          request_id: 'req-2',
          data: { server_phase: 'ready' },
        }),
        {
          status: 200,
          headers: {
            'Content-Type': 'application/json',
            'RoDAQ-API-Version': '1.0',
          },
        },
      ),
    );
    await expect(
      client.request({
        method: 'GET',
        path: '/api/system',
        timeoutMs: CLIENT_TIMEOUTS.system,
      }),
    ).rejects.toMatchObject({ kind: 'api_incompatible' });
    expect(incompatibleCount).toBe(1);

    mockFetch.mockResolvedValueOnce(
      new Response(
        JSON.stringify({
          api_version: { major: 2, minor: 0 },
          request_id: 'req-mut',
          data: { task_id: 't1', operation_id: 'op1', state: 'accepted' },
        }),
        {
          status: 202,
          headers: {
            'Content-Type': 'application/json',
            'RoDAQ-API-Version': '2.0',
          },
        },
      ),
    );
    await client.request({
      method: 'POST',
      path: '/api/tasks/t1/operations',
      rawJsonBody: '{"kind":"start","parameters":{}}',
      idempotencyKey: 'idem-1',
      controlGeneration: '2',
      timeoutMs: CLIENT_TIMEOUTS.mutation,
    });
    const lastCall = mockFetch.mock.calls[mockFetch.mock.calls.length - 1];
    const lastHeaders = lastCall[1]?.headers as Record<string, string>;
    expect(lastHeaders['RoDAQ-API-Version']).toBe('2.0');
    expect(lastHeaders['Authorization']).toBeUndefined();
    expect(lastHeaders['Cookie']).toBeUndefined();
    expect(lastHeaders['Idempotency-Key']).toBe('idem-1');
    expect(lastHeaders['If-Control-Generation']).toBe('2');
    expect(lastHeaders['RoDAQ-CSRF-Token']).toBeUndefined();
  });
});
