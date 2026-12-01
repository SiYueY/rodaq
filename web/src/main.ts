import { createApp } from 'vue';
import './styles/tokens.css';
import './styles/app.css';
import App from './App.vue';
import { createAppStore, APP_STORE_KEY } from './composables/useApp';
import { createAppRouter } from './router';

const appStore = createAppStore();
const router = createAppRouter();

const vueApp = createApp(App);
vueApp.provide(APP_STORE_KEY, appStore);
vueApp.use(router);
vueApp.mount('#app');
