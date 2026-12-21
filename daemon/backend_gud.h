/*
 * backend_gud.h — Generic USB Display (GUD, 1d50:614d) backend for `dl165d`.
 */

#ifndef DAEMON_BACKEND_GUD_H
#define DAEMON_BACKEND_GUD_H

#include "daemon_backend.h"

/* Allocate and initialize a GUD backend bound to `env`. Returns NULL on OOM. */
daemon_backend_t *daemon_backend_gud_create(const daemon_env_t *env);

#endif /* DAEMON_BACKEND_GUD_H */
