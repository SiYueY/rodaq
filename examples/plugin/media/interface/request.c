#include "objects.h"
#include "prepare.h"
#include <pthread.h>

// The decision and admission are independent. A synchronous rejection suppresses
// even a result produced before the provider returned.
struct _MediaRequest {
  GObject parent;
  pthread_mutex_t mutex;
  pthread_t owner;
  GTask * task;
  GObject * service;
  MediaPacket * input;
  GMainContext * context;
  media_work_t work;
  gpointer work_data;
  media_drop_t work_drop;
  int admission;
  int outcome;
  int64_t value;
  media_complete_t complete;
  gpointer data;
  media_drop_t drop;
};

G_DEFINE_TYPE(MediaRequest, media_request, G_TYPE_OBJECT)

// Bind before the provider can hand a borrowed view to a worker.
int32_t media_request_bind(void * service, MediaRequest * request, MediaPacket * input) {
  if (!MEDIA_IS_REQUEST(request) || (input && !MEDIA_IS_PACKET(input))) {
    return MEDIA_INVALID;
  }
  if (!pthread_equal(request->owner, pthread_self()) || !media_context_matches(request->context)) {
    return MEDIA_BUSY;
  }
  pthread_mutex_lock(&request->mutex);
  const int busy = request->service || request->admission || request->outcome >= 0;
  pthread_mutex_unlock(&request->mutex);
  if (busy) {
    return MEDIA_BUSY;
  }
  // Only the owner can bind. Reference changes run outside the decision lock.
  request->service = g_object_ref(service);
  if (input) {
    request->input = g_object_ref(input);
  }
  return MEDIA_OK;
}

static void release_binding(MediaRequest * request) {
  g_clear_object(&request->input);
  g_clear_object(&request->service);
}

static void request_done(GObject * object) {
  MediaRequest * request = MEDIA_REQUEST(object);
  g_assert(!request->task);
  release_binding(request);
  if (request->drop) {
    request->drop(request->data);
  }
  g_main_context_unref(request->context);
  pthread_mutex_destroy(&request->mutex);
  G_OBJECT_CLASS(media_request_parent_class)->finalize(object);
}

static void media_request_class_init(MediaRequestClass * cls) {
  G_OBJECT_CLASS(cls)->finalize = request_done;
}

static void media_request_init(MediaRequest * request) {
  if (pthread_mutex_init(&request->mutex, NULL) != 0) {
    g_error("Cannot initialize request mutex");
  }
  request->owner = pthread_self();
  request->outcome = -1;
}

static void completed(GObject * source, GAsyncResult * result, gpointer data) {
  (void)source;
  MediaRequest * request = data;
  g_task_propagate_boolean(G_TASK(result), NULL);
  if (request->admission > 0) {
    request->complete(request->data, request->outcome, request->value);
  }
  g_object_unref(request);
}

MediaRequest * media_request_new(media_complete_t callback, void * data, media_drop_t drop) {
  if (!callback) {
    return NULL;
  }
  MediaRequest * request = g_object_new(media_request_get_type(), NULL);
  request->data = data;
  request->complete = callback;
  request->drop = drop;
  request->context = g_main_context_ref_thread_default();
  return request;
}

// The queue owns one reference. Finish posting before the owner can
// consume it, including when the owner is already dispatching other events.
static void enqueue(MediaRequest * request, GSourceFunc work) {
  pthread_mutex_lock(&request->mutex);
  GSource * source = g_idle_source_new();
  g_source_set_callback(source, work, request, g_object_unref);
  g_source_attach(source, request->context);
  g_source_unref(source);
  pthread_mutex_unlock(&request->mutex);
}

static gboolean deliver(gpointer data) {
  MediaRequest * request = data;
  pthread_mutex_lock(&request->mutex);
  GTask * task = g_steal_pointer(&request->task);
  pthread_mutex_unlock(&request->mutex);
  if (request->outcome == MEDIA_CANCELLED) {
    g_cancellable_cancel(g_task_get_cancellable(task));
  }
  g_task_return_boolean(task, TRUE);
  g_object_unref(task);
  return G_SOURCE_REMOVE;
}

static void release_work(MediaRequest * request) {
  if (request->work_drop) {
    request->work_drop(request->work_data);
  }
  request->work = NULL;
  request->work_drop = NULL;
  request->work_data = NULL;
}

static gboolean run_work(gpointer data) {
  MediaRequest * request = data;
  if (!media_request_cancelled(request)) {
    request->work(request->work_data);
  }
  release_work(request);
  return G_SOURCE_REMOVE;
}

void media_request_commit(MediaRequest * request, int32_t accepted) {
  // Only the owner commits. Rejected calls have no task or pending source.
  pthread_mutex_lock(&request->mutex);
  if (request->admission) {
    pthread_mutex_unlock(&request->mutex);
    return;
  }
  request->admission = accepted ? 1 : -1;
  int outcome = request->outcome;
  if (accepted) {
    GCancellable * cancel = g_cancellable_new();
    request->task = g_task_new(NULL, cancel, completed, g_object_ref(request));
    g_task_set_check_cancellable(request->task, FALSE);
    g_object_unref(cancel);
  }
  pthread_mutex_unlock(&request->mutex);
  if (!accepted || outcome >= 0) {
    release_work(request);
  } else if (request->work) {
    enqueue(g_object_ref(request), run_work);
  }
  if (!accepted) {
    release_binding(request);
  }
  if (accepted && outcome >= 0) {
    enqueue(g_object_ref(request), deliver);
  }
}

static int32_t decide(MediaRequest * request, int outcome, int64_t value) {
  pthread_mutex_lock(&request->mutex);
  if (request->admission < 0 || request->outcome >= 0) {
    pthread_mutex_unlock(&request->mutex);
    return 0;
  }
  request->outcome = outcome;
  request->value = value;
  const int accepted = request->admission;
  pthread_mutex_unlock(&request->mutex);
  if (accepted) {
    enqueue(g_object_ref(request), deliver);
  }
  return 1;
}

int32_t media_request_finish(MediaRequest * request, int64_t value) {
  return decide(request, MEDIA_SUCCESS, value);
}

int32_t media_request_fail(MediaRequest * request) { return decide(request, MEDIA_FAILED, 0); }
int32_t media_request_cancel(MediaRequest * request) { return decide(request, MEDIA_CANCELLED, 0); }

int32_t media_request_cancelled(MediaRequest * request) {
  pthread_mutex_lock(&request->mutex);
  const int32_t result = request->outcome == MEDIA_CANCELLED || request->admission < 0;
  pthread_mutex_unlock(&request->mutex);
  return result;
}

MediaRequest * media_request_hold(MediaRequest * request) { return g_object_ref(request); }
static gboolean retire(gpointer data) {
  MediaRequest * request = data;
  // Wait for the worker to relinquish the source before its destroy notifier
  // drops the worker reference on the event thread.
  pthread_mutex_lock(&request->mutex);
  pthread_mutex_unlock(&request->mutex);
  return G_SOURCE_REMOVE;
}

void media_request_return(MediaRequest * request) {
  // Thread creation can fail after a provider has acquired its worker pin.
  // Such a rejected submission cannot rely on another event-loop iteration.
  if (pthread_equal(request->owner, pthread_self())) {
    g_object_unref(request);
  } else {
    enqueue(request, retire);
  }
}

int32_t media_request_defer(
    MediaRequest * request, media_work_t work, void * data, media_drop_t drop) {
  if (!work || request->work || request->admission) {
    return 0;
  }
  request->work = work;
  request->work_data = data;
  request->work_drop = drop;
  return 1;
}

// Preserve the original precomputed-result API for existing binaries.
typedef struct {
  MediaRequest * request;
  int64_t value;
} Deferred;
static void complete_value(void * data) {
  Deferred * job = data;
  media_request_finish(job->request, job->value);
}

int32_t media_request_schedule(MediaRequest * request, int64_t value) {
  Deferred * job = g_new(Deferred, 1);
  job->request = request;
  job->value = value;
  if (!media_request_defer(request, complete_value, job, g_free)) {
    g_free(job);
    return 0;
  }
  return 1;
}
