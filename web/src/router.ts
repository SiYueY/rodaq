import { createRouter, createWebHistory, type RouteRecordRaw } from 'vue-router';
import OverviewPage from './features/overview/OverviewPage.vue';
import TaskListPage from './features/tasks/TaskListPage.vue';
import TaskEditorPage from './features/tasks/TaskEditorPage.vue';
import TaskDetailPage from './features/tasks/TaskDetailPage.vue';
import DataPage from './features/data/DataPage.vue';
import SystemPage from './features/system/SystemPage.vue';
import NotFoundPage from './features/NotFoundPage.vue';
import { i18n } from './i18n';

export const routes: RouteRecordRaw[] = [
  { path: '/', name: 'overview', component: OverviewPage, meta: { titleKey: 'nav.overview' } },
  { path: '/tasks', name: 'tasks', component: TaskListPage, meta: { titleKey: 'nav.tasks' } },
  { path: '/tasks/new', name: 'task-create', component: TaskEditorPage, meta: { titleKey: 'nav.createTask' } },
  { path: '/tasks/:taskId', name: 'task-detail', component: TaskDetailPage, meta: { titleKey: 'nav.taskDetail' } },
  { path: '/tasks/:taskId/config', name: 'task-configure', component: TaskEditorPage, meta: { titleKey: 'nav.configureTask' } },
  { path: '/data', name: 'data', component: DataPage, meta: { titleKey: 'nav.data' } },
  { path: '/system', name: 'system', component: SystemPage, meta: { titleKey: 'nav.system' } },
  {
    path: '/:pathMatch(.*)*',
    name: 'not-found',
    component: NotFoundPage,
    meta: { titleKey: 'nav.notFound' },
  },
];

export function createAppRouter() {
  const router = createRouter({
    history: createWebHistory(),
    routes,
  });

  router.afterEach((to) => {
    const titleKey = typeof to.meta.titleKey === 'string' ? to.meta.titleKey : 'app.title';
    document.title = `RoDAQ · ${i18n.global.t(titleKey)}`;
    queueMicrotask(() => {
      const heading = document.querySelector<HTMLElement>('main h1, main[tabindex]');
      if (heading) {
        if (!heading.hasAttribute('tabindex')) {
          heading.setAttribute('tabindex', '-1');
        }
        heading.focus();
      }
    });
  });

  return router;
}
