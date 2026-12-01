// @vitest-environment jsdom
import { readdirSync, readFileSync } from 'node:fs';
import { join } from 'node:path';
import { describe, expect, it } from 'vitest';
import en from '../../src/i18n/messages/en';
import zhCN from '../../src/i18n/messages/zh-CN';
import { CLOSED_ENUM_VALUES } from '../../src/api/generated';
import { resolveInitialLocale, setAppLocale } from '../../src/i18n';

function keys(value: unknown, prefix = ''): string[] {
  if (!value || typeof value !== 'object' || Array.isArray(value)) {
    return [prefix];
  }
  return Object.entries(value as Record<string, unknown>).flatMap(([key, child]) =>
    keys(child, prefix ? `${prefix}.${key}` : key),
  );
}

function sourceFiles(root: string): string[] {
  return readdirSync(root, { withFileTypes: true }).flatMap((entry) => {
    const path = join(root, entry.name);
    if (entry.isDirectory()) return sourceFiles(path);
    return /\.(ts|vue)$/.test(entry.name) ? [path] : [];
  });
}

describe('i18n contract', () => {
  it('defaults to Simplified Chinese without a saved preference', () => {
    window.localStorage.clear();
    expect(resolveInitialLocale()).toBe('zh-CN');
  });

  it('persists only the supported UI locale preference', () => {
    window.localStorage.clear();
    setAppLocale('en');
    expect(window.localStorage.getItem('rodaq.ui.locale')).toBe('en');
    expect(document.documentElement.lang).toBe('en');
    expect(resolveInitialLocale()).toBe('en');

    window.localStorage.setItem('rodaq.ui.locale', 'fr');
    expect(resolveInitialLocale()).toBe('zh-CN');
  });

  it('keeps Chinese and English catalogs structurally identical', () => {
    expect(keys(zhCN).sort()).toEqual(keys(en).sort());
  });

  it('covers protocol enum values rendered by the UI', () => {
    const catalog = new Set(keys(en));
    const values = new Set<string>([
      ...Object.values(CLOSED_ENUM_VALUES).flat(),
      'starting', 'ready', 'draining', 'failed',
      'fresh', 'stale', 'unknown',
      'normal', 'low', 'critical', 'protected',
      'acquisition', 'storage',
      'required', 'qualified_candidate', 'deferred',
      'qualified', 'not_qualified',
      'source_unavailable', 'admission_reject', 'overflow', 'storage_failure',
      'persistence_unknown', 'reset_or_retention',
    ]);
    expect([...values].filter((value) => !catalog.has(`enum.${value}`)).sort()).toEqual([]);
  });

  it('defines every statically referenced translation key', () => {
    const catalog = new Set(keys(en));
    const roots = new Set([...catalog].map((key) => key.split('.')[0]));
    const used = new Set<string>();
    for (const file of sourceFiles(join(process.cwd(), 'src'))) {
      const source = readFileSync(file, 'utf8');
      for (const match of source.matchAll(/\bt\(\s*['"]([^'"]+)['"]/g)) {
        const key = match[1];
        if (key.includes('.') && roots.has(key.split('.')[0])) used.add(key);
      }
    }
    expect([...used].filter((key) => !catalog.has(key)).sort()).toEqual([]);
  });
});
