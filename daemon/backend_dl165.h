/*
 * backend_dl165.h — DisplayLink DL-165 (`udl`) protocol backend for `dl165d`.
 */

#ifndef DAEMON_BACKEND_DL165_H
#define DAEMON_BACKEND_DL165_H

#include "daemon_backend.h"

/* Allocate and initialize a DL-165 backend bound to `env`. Returns NULL on OOM. */
daemon_backend_t *daemon_backend_dl165_create(const daemon_env_t *env);

#endif /* DAEMON_BACKEND_DL165_H */
