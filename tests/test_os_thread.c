/* Verify os_thread_create gives worker threads a roomy stack. musl's default
 * pthread stack is only 128 KiB, which made the static release build crash
 * deep in the agent loop / lazybox shell frames (SEGV_ACCERR near rsp). */
#define _GNU_SOURCE
#include "os_compat.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#define MIN_STACK (1024UL * 1024UL)

static void *worker(void *arg) {
  pthread_attr_t attr;
  void *base = NULL;
  size_t size = 0;
  if (pthread_getattr_np(pthread_self(), &attr) != 0) {
    *(int *)arg = -1;
    return NULL;
  }
  int rc = pthread_attr_getstack(&attr, &base, &size);
  pthread_attr_destroy(&attr);
  *(int *)arg = rc == 0 && size >= MIN_STACK ? 1 : 0;
  return NULL;
}

int main(void) {
  pthread_t th;
  int ok = -1;
  if (os_thread_create(&th, worker, &ok) != 0) {
    fprintf(stderr, "FAIL: os_thread_create\n");
    return 1;
  }
  if (pthread_join(th, NULL) != 0 || ok != 1) {
    fprintf(stderr, "FAIL: worker stack too small (ok=%d)\n", ok);
    return 1;
  }
  fprintf(stderr, "test_os_thread: OK (stack >= %lu KiB)\n",
          MIN_STACK / 1024);
  return 0;
}
