import type {
  ApiErrorBody,
  DecimalString,
  ErrorEnvelope,
  PortableTaskConfig,
  SuccessEnvelope,
} from './generated';
import type { ConfigExportResult, HeadMetadata } from './types';
import { ApiFailure, classifyFailureKind, parseApiVersionHeader, parseRetryAfterMs } from './errors';

export const CLIENT_API_MAJOR = 2;
export const CLIENT_API_VERSION_HEADER = '2.0';

export const CLIENT_TIMEOUTS = {
  sessionOrSystem: 5_000,
  query: 10_000,
  mutation: 15_000,
  headPreflight: 10_000,
} as const;

export interface RequestOptions<TBody = never> {
  method: 'GET' | 'POST' | 'PUT' | 'DELETE' | 'HEAD';
  path: string;
  query?: Record<string, string | undefined>;
  body?: TBody;
  rawJsonBody?: string;
  timeoutMs: number;
  signal?: AbortSignal;
  idempotencyKey?: string;
  controlGeneration?: DecimalString | null;
  bearerToken?: string;
  suppressAuthHook?: boolean;
}

export interface ApiClientHooks {
  getBearerToken: () => string | null;
  getSessionGeneration?: () => number;
  onUnauthenticated: () => void;
  onApiIncompatible: (reason: string) => void;
}

export interface ApiClient {
  request<TResponse, TBody = never>(options: RequestOptions<TBody>): Promise<TResponse>;
  requestRawConfig(path: string, signal?: AbortSignal): Promise<ConfigExportResult>;
  head(path: string, signal?: AbortSignal): Promise<HeadMetadata>;
  download(path: string, signal: AbortSignal): Promise<Response>;
}

function buildUrl(path: string, query?: Record<string, string | undefined>): string {
  if (!query) {
    return path;
  }
  const params = new URLSearchParams();
  for (const [k, v] of Object.entries(query)) {
    if (v !== undefined && v !== '') {
      params.set(k, v);
    }
  }
  const qs = params.toString();
  return qs ? `${path}?${qs}` : path;
}

function mergeSignals(timeoutMs: number, external?: AbortSignal): {
  signal: AbortSignal;
  cleanup: () => void;
  didTimeout: () => boolean;
} {
  const controller = new AbortController();
  let timedOut = false;
  const timer = globalThis.setTimeout(() => {
    timedOut = true;
    controller.abort();
  }, timeoutMs);

  const onExternalAbort = () => {
    controller.abort();
  };
  if (external) {
    if (external.aborted) {
      controller.abort();
    } else {
      external.addEventListener('abort', onExternalAbort, { once: true });
    }
  }

  return {
    signal: controller.signal,
    didTimeout: () => timedOut,
    cleanup: () => {
      globalThis.clearTimeout(timer);
      if (external) {
        external.removeEventListener('abort', onExternalAbort);
      }
    },
  };
}

export function createApiClient(
  hooks: ApiClientHooks,
  fetchImpl: typeof fetch = globalThis.fetch.bind(globalThis),
): ApiClient {
  function currentRequest(signal?: AbortSignal): () => boolean {
    const generation = hooks.getSessionGeneration?.();
    return () => !signal?.aborted && generation === hooks.getSessionGeneration?.();
  }

  async function executeRaw(options: RequestOptions<unknown>, isCurrent: () => boolean, redirect?: RequestRedirect): Promise<Response> {
    const url = buildUrl(options.path, options.query);
    const headers: Record<string, string> = {
      'RoDAQ-API-Version': CLIENT_API_VERSION_HEADER,
    };

    const token = options.bearerToken ?? hooks.getBearerToken();
    if (token) {
      headers['Authorization'] = `Bearer ${token}`;
    }

    if (options.idempotencyKey) {
      headers['Idempotency-Key'] = options.idempotencyKey;
    }
    if (options.controlGeneration) {
      headers['If-Control-Generation'] = options.controlGeneration;
    }

    let payload: string | undefined;
    if (options.rawJsonBody !== undefined) {
      headers['Content-Type'] = 'application/json';
      payload = options.rawJsonBody;
    } else if (options.body !== undefined) {
      headers['Content-Type'] = 'application/json';
      payload = JSON.stringify(options.body);
    }

    const merged = mergeSignals(options.timeoutMs, options.signal);
    try {
      const resp = await fetchImpl(url, {
        method: options.method,
        headers,
        body: payload,
        credentials: 'omit',
        redirect,
        signal: merged.signal,
      });

      const verHeader = parseApiVersionHeader(resp.headers.get('RoDAQ-API-Version'));
      if (verHeader && verHeader.major !== CLIENT_API_MAJOR) {
        const msg = `Server API major ${verHeader.major} is incompatible with Web major ${CLIENT_API_MAJOR}`;
        if (isCurrent() && !options.suppressAuthHook) hooks.onApiIncompatible(msg);
        throw new ApiFailure({
          message: msg,
          httpStatus: resp.status,
          requestId: resp.headers.get('RoDAQ-Request-ID'),
          retryAfterMs: null,
          apiError: null,
          kind: 'api_incompatible',
        });
      }

      return resp;
    } catch (err) {
      if (err instanceof ApiFailure) {
        throw err;
      }
      if (merged.didTimeout()) {
        throw new ApiFailure({
          message: `Request timed out after ${options.timeoutMs} ms`,
          httpStatus: null,
          requestId: null,
          retryAfterMs: null,
          apiError: null,
          kind: 'timeout',
        });
      }
      if (options.signal?.aborted) {
        throw err;
      }
      throw new ApiFailure({
        message: err instanceof Error ? err.message : 'Network error',
        httpStatus: null,
        requestId: null,
        retryAfterMs: null,
        apiError: null,
        kind: 'network',
      });
    } finally {
      merged.cleanup();
    }
  }

  async function handleErrorResponse(resp: Response, isCurrent: () => boolean, suppressAuthHook = false): Promise<never> {
    const requestId = resp.headers.get('RoDAQ-Request-ID');
    const retryAfterMs = parseRetryAfterMs(resp.headers.get('Retry-After'));
    let apiError: ApiErrorBody | null = null;
    try {
      const text = await resp.text();
      if (text) {
        const parsed = JSON.parse(text) as Partial<ErrorEnvelope>;
        if (parsed.error && typeof parsed.error.code === 'string') {
          apiError = parsed.error;
        }
      }
    } catch {
      // Non-JSON error body handled via HTTP status fallback.
    }

    const kind = classifyFailureKind(resp.status, apiError);
    if (kind === 'unauthenticated' && !suppressAuthHook && isCurrent()) {
      hooks.onUnauthenticated();
    }
    if (kind === 'api_incompatible' && !suppressAuthHook && isCurrent()) {
      hooks.onApiIncompatible(apiError?.message ?? 'Unsupported API version');
    }

    throw new ApiFailure({
      message: apiError?.message ?? `HTTP ${resp.status}`,
      httpStatus: resp.status,
      requestId,
      retryAfterMs,
      apiError,
      kind,
    });
  }

  return {
    async request<TResponse, TBody = never>(options: RequestOptions<TBody>): Promise<TResponse> {
      const isCurrent = currentRequest(options.signal);
      const resp = await executeRaw(options as RequestOptions<unknown>, isCurrent);
      if (!resp.ok) {
        await handleErrorResponse(resp, isCurrent, Boolean(options.suppressAuthHook));
      }
      if (resp.status === 204 || options.method === 'HEAD') {
        return undefined as unknown as TResponse;
      }
      const env = (await resp.json()) as SuccessEnvelope<TResponse>;
      if (env.api_version && env.api_version.major !== CLIENT_API_MAJOR) {
        const msg = `Response envelope API major ${env.api_version.major} incompatible`;
        if (isCurrent() && !options.suppressAuthHook) hooks.onApiIncompatible(msg);
        throw new ApiFailure({
          message: msg,
          httpStatus: resp.status,
          requestId: env.request_id ?? resp.headers.get('RoDAQ-Request-ID'),
          retryAfterMs: null,
          apiError: null,
          kind: 'api_incompatible',
        });
      }
      return env.data;
    },

    async requestRawConfig(path: string, signal?: AbortSignal): Promise<ConfigExportResult> {
      const isCurrent = currentRequest(signal);
      const resp = await executeRaw({
        method: 'GET',
        path,
        timeoutMs: CLIENT_TIMEOUTS.query,
        signal,
      }, isCurrent);
      if (!resp.ok) {
        await handleErrorResponse(resp, isCurrent);
      }
      const rawJson = await resp.text();
      const config = JSON.parse(rawJson) as PortableTaskConfig;
      return {
        rawJson,
        config,
        etag: resp.headers.get('ETag'),
        requestId: resp.headers.get('RoDAQ-Request-ID'),
      };
    },

    async head(path: string, signal?: AbortSignal): Promise<HeadMetadata> {
      const isCurrent = currentRequest(signal);
      const resp = await executeRaw({
        method: 'HEAD',
        path,
        timeoutMs: CLIENT_TIMEOUTS.headPreflight,
        signal,
      }, isCurrent);
      if (!resp.ok) {
        await handleErrorResponse(resp, isCurrent);
      }
      return {
        contentLength: resp.headers.get('Content-Length'),
        etag: resp.headers.get('ETag'),
        acceptRanges: resp.headers.get('Accept-Ranges'),
        contentType: resp.headers.get('Content-Type'),
        requestId: resp.headers.get('RoDAQ-Request-ID'),
      };
    },

    async download(path: string, signal: AbortSignal): Promise<Response> {
      const isCurrent = currentRequest(signal);
      const resp = await executeRaw({
        method: 'GET',
        path,
        timeoutMs: CLIENT_TIMEOUTS.headPreflight,
        signal,
      }, isCurrent, 'error');
      if (!resp.ok) {
        await handleErrorResponse(resp, isCurrent);
      }
      return resp;
    },
  };
}
