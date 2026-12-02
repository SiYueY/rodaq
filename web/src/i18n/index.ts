import { createI18n } from 'vue-i18n';
import en from './messages/en';
import zhCN from './messages/zh-CN';

export const SUPPORTED_LOCALES = ['zh-CN', 'en'] as const;
export type AppLocale = (typeof SUPPORTED_LOCALES)[number];

const LOCALE_STORAGE_KEY = 'rodaq.ui.locale';
const DEFAULT_LOCALE: AppLocale = 'zh-CN';

function isAppLocale(value: unknown): value is AppLocale {
  return typeof value === 'string' && (SUPPORTED_LOCALES as readonly string[]).includes(value);
}

export function resolveInitialLocale(): AppLocale {
  if (typeof window === 'undefined') return DEFAULT_LOCALE;
  try {
    const saved = window.localStorage.getItem(LOCALE_STORAGE_KEY);
    return isAppLocale(saved) ? saved : DEFAULT_LOCALE;
  } catch {
    return DEFAULT_LOCALE;
  }
}

export const i18n = createI18n({
  legacy: false,
  locale: resolveInitialLocale(),
  fallbackLocale: 'en',
  messages: { 'zh-CN': zhCN, en },
  missingWarn: false,
  fallbackWarn: false,
});

export function setAppLocale(locale: AppLocale): void {
  i18n.global.locale.value = locale;
  if (typeof document !== 'undefined') document.documentElement.lang = locale;
  if (typeof window !== 'undefined') {
    try {
      window.localStorage.setItem(LOCALE_STORAGE_KEY, locale);
    } catch {
      // Language preference is UI-only best-effort state.
    }
  }
}

export function enumLabel(value: string): string {
  const key = `enum.${value}`;
  return i18n.global.te(key) ? i18n.global.t(key) : value;
}

export function desiredStateLabel(value: string): string {
  const key = `desiredState.${value}`;
  return i18n.global.te(key) ? i18n.global.t(key) : value;
}

export function initializeDocumentLocale(): void {
  if (typeof document !== 'undefined') {
    document.documentElement.lang = i18n.global.locale.value as AppLocale;
  }
}
