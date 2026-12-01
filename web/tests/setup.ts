import { config } from '@vue/test-utils';
import { beforeEach } from 'vitest';
import { i18n, setAppLocale } from '../src/i18n';

const storage = new Map<string, string>();
const localStorageStub: Storage = {
  get length() {
    return storage.size;
  },
  clear() {
    storage.clear();
  },
  getItem(key: string) {
    return storage.get(key) ?? null;
  },
  key(index: number) {
    return [...storage.keys()][index] ?? null;
  },
  removeItem(key: string) {
    storage.delete(key);
  },
  setItem(key: string, value: string) {
    storage.set(key, String(value));
  },
};

Object.defineProperty(window, 'localStorage', {
  configurable: true,
  value: localStorageStub,
});

config.global.plugins = [i18n];

beforeEach(() => {
  window.localStorage.clear();
  setAppLocale('en');
});
