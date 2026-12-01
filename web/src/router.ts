import { createRouter, createWebHistory, type RouteRecordRaw } from 'vue-router';
import OverviewPage from './features/overview/OverviewPage.vue';
import TaskListPage from './features/tasks/TaskListPage.vue';
import TaskEditorPage from './features/tasks/TaskEditorPage.vue';
import TaskDetailPage from './features/tasks/TaskDetailPage.vue';
import DataPage from './features/data/DataPage.vue';
import SystemPage from './features/system/SystemPage.vue';
import NotFoundPage from './features/NotFoundPage.vue';

export const routes: RouteRecordRaw[] = [
  { path: '/', name: 'overview', component: OverviewPage, meta: { title: 'Overview' } },
  { path: '/tasks', name: 'tasks', component: TaskListPage, meta: { title: 'Tasks' } },
  { path: '/tasks/new', name: 'task-create', component: TaskEditorPage, meta: { title: 'Create Task' } },
  { path: '/tasks/:taskId', name: 'task-detail', component: TaskDetailPage, meta: { title: 'Task Detail' } },
  { path: '/tasks/:taskId/config', name: 'task-configure', component: TaskEditorPage, meta: { title: 'Configure Task' } },
  { path: '/data', name: 'data', component: DataPage, meta: { title: 'Data' } },
  { path: '/system', name: 'system', component: SystemPage, meta: { title: 'System' } },
  {
    path: '/:pathMatch(.*)*',
    name: 'not-found',
    component: NotFoundPage,
    meta: { title: 'Not Found' },
  },
];

export function createAppRouter() {
  const router = createRouter({
    history: createWebHistory(),
    routes,
  });

  router.afterEach(() => {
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
