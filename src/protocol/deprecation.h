/* SPDX-License-Identifier: Apache-2.0 */
/* Reporting deprecated features once per object (internal). */
#ifndef KAMAK_DEPRECATION_H
#define KAMAK_DEPRECATION_H

#include "atomic.h"
#include "internal.h"
#include "kamak/protocol.h"

/*
 * Calls @p fn for @p feature unless @p seen already has its bit; sets the bit.
 * Thread-safe: one call per feature even under contention.
 */
KAMAK__HIDDEN void kamak__deprecated(kamak_deprecation_fn fn, void *user, kamak__atomic *seen,
                                     kamak_deprecation feature, const char *detail);

struct kamak_client;

/* Reports @p feature through the client's on_deprecation hook (for its transports). */
KAMAK__HIDDEN void kamak__client_deprecated(struct kamak_client *c, kamak_deprecation feature,
                                            const char *detail);

#endif /* KAMAK_DEPRECATION_H */
