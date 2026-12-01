import { createApp } from 'vue';
import './styles/tokens.css';
import './styles/app.css';
import App from './App.vue';
import { createAppStore, APP_STORE_KEY } from './composables/useApp';
import { createAppRouter } from './router';
import { i18n, initializeDocumentLocale } from './i18n';

const appStore = createAppStore();
const router = createAppRouter();

initializeDocumentLocale();

const vueApp = createApp(App);
vueApp.provide(APP_STORE_KEY, appStore);
vueApp.use(i18n);
vueApp.use(router);
vueApp.mount('#app');
