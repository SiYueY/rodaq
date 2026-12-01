<script setup lang="ts">
import { useRoute } from 'vue-router';
import { useI18n } from 'vue-i18n';
import { setAppLocale, type AppLocale } from '../i18n';

const route = useRoute();
const { t, locale } = useI18n();

function changeLocale(event: Event): void {
  setAppLocale((event.target as HTMLSelectElement).value as AppLocale);
  const titleKey = typeof route.meta.titleKey === 'string' ? route.meta.titleKey : 'app.title';
  document.title = `RoDAQ · ${t(titleKey)}`;
}
</script>

<template>
  <label class="language-select">
    <span class="muted">{{ t('app.language') }}</span>
    <select :value="locale" @change="changeLocale">
      <option value="zh-CN">{{ t('app.languageChinese') }}</option>
      <option value="en">{{ t('app.languageEnglish') }}</option>
    </select>
  </label>
</template>
