import { inject, reactive, readonly, type InjectionKey } from 'vue';
import { CLIENT_TIMEOUTS, createApiClient, type ApiClient } from '../api/client';
import type { CapabilitiesData, ServerPhase, SystemData } from '../api/generated';
import type { AppLifecycleState } from '../api/types';
import { ApiFailure } from '../api/errors';

export interface NotificationItem {
  id: number;
  tone: 'info' | 'warning' | 'danger' | 'success';
  message: string;
}

export interface AppStore {
  readonly lifecycle: AppLifecycleState;
  readonly serverPhase: ServerPhase | null;
  readonly systemSnapshot: SystemData | null;
  readonly capabilities: CapabilitiesData | null;
  readonly lastError: ApiFailure | null;
  readonly incompatibleReason: string | null;
  readonly notifications: readonly NotificationItem[];
  readonly api: ApiClient;
  readonly pollingFloorMs: number;
  pushNotification(tone: NotificationItem['tone'], message: string): void;
  dismissNotification(id: number): void;
  bootstrap(): Promise<void>;
  refreshCapabilities(): Promise<void>;
  updateServerPhaseFromSystem(sys: SystemData): void;
}

export const APP_STORE_KEY: InjectionKey<AppStore> = Symbol('rodaq.app');

const MAX_NOTIFICATIONS = 5;

export function createAppStore(fetchImpl?: typeof fetch): AppStore {
  let nextNotificationId = 1;
  let requestGeneration = 0;

  const state = reactive<{
    lifecycle: AppLifecycleState;
    serverPhase: ServerPhase | null;
    systemSnapshot: SystemData | null;
    capabilities: CapabilitiesData | null;
    lastError: ApiFailure | null;
    incompatibleReason: string | null;
    notifications: NotificationItem[];
  }>({
    lifecycle: 'Bootstrapping',
    serverPhase: null,
    systemSnapshot: null,
    capabilities: null,
    lastError: null,
    incompatibleReason: null,
    notifications: [],
  });

  function handleApiIncompatible(reason: string): void {
    state.incompatibleReason = reason;
    state.lifecycle = 'ApiIncompatible';
  }

  const api = createApiClient(
    {
      getRequestGeneration: () => requestGeneration,
      onApiIncompatible: handleApiIncompatible,
    },
    fetchImpl,
  );

  function pushNotification(tone: NotificationItem['tone'], message: string): void {
    state.notifications.push({ id: nextNotificationId++, tone, message });
    if (state.notifications.length > MAX_NOTIFICATIONS) {
      state.notifications.splice(0, state.notifications.length - MAX_NOTIFICATIONS);
    }
  }

  function dismissNotification(id: number): void {
    const idx = state.notifications.findIndex((notification) => notification.id === id);
    if (idx >= 0) {
      state.notifications.splice(idx, 1);
    }
  }

  function applySystemPhase(sys: SystemData): void {
    state.systemSnapshot = sys;
    state.serverPhase = sys.server_phase;
    if (state.lifecycle !== 'ApiIncompatible') {
      state.lifecycle = 'Ready';
    }
  }

  async function refreshCapabilities(): Promise<void> {
    if (state.lifecycle !== 'Ready') {
      return;
    }
    const current = requestGeneration;
    try {
      const capabilities = await api.request<CapabilitiesData>({
        method: 'GET',
        path: '/api/capabilities',
        timeoutMs: CLIENT_TIMEOUTS.system,
      });
      if (current === requestGeneration) {
        state.capabilities = capabilities;
      }
    } catch (err) {
      if (current === requestGeneration && err instanceof ApiFailure) {
        state.lastError = err;
      }
    }
  }

  async function bootstrap(): Promise<void> {
    const current = ++requestGeneration;
    state.lifecycle = 'Bootstrapping';
    state.lastError = null;
    state.incompatibleReason = null;
    state.capabilities = null;
    state.systemSnapshot = null;
    state.serverPhase = null;

    try {
      const sys = await api.request<SystemData>({
        method: 'GET',
        path: '/api/system',
        timeoutMs: CLIENT_TIMEOUTS.system,
      });
      if (current !== requestGeneration) {
        return;
      }
      applySystemPhase(sys);
      await refreshCapabilities();
    } catch (err) {
      if (current !== requestGeneration) {
        return;
      }
      if (err instanceof ApiFailure) {
        state.lastError = err;
        if (err.kind === 'api_incompatible') {
          handleApiIncompatible(err.message);
          return;
        }
      }
      state.lifecycle = 'ServerUnavailable';
    }
  }

  const store: AppStore = {
    get lifecycle() {
      return state.lifecycle;
    },
    get serverPhase() {
      return state.serverPhase;
    },
    get systemSnapshot() {
      return state.systemSnapshot;
    },
    get capabilities() {
      return state.capabilities;
    },
    get lastError() {
      return state.lastError;
    },
    get incompatibleReason() {
      return state.incompatibleReason;
    },
    get notifications() {
      return readonly(state.notifications);
    },
    api,
    get pollingFloorMs() {
      return state.capabilities?.api_limits.recommended_polling_floor_ms ?? 500;
    },
    pushNotification,
    dismissNotification,
    bootstrap,
    refreshCapabilities,
    updateServerPhaseFromSystem: applySystemPhase,
  };

  return store;
}

export function useAppStore(): AppStore {
  const store = inject(APP_STORE_KEY);
  if (!store) {
    throw new Error('AppStore not provided');
  }
  return store;
}
