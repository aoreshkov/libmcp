/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Uses of deprecated API. Built twice: with KAMAK_NO_DEPRECATION_WARNINGS as
 * part of the normal build (the opt-out must silence every warning), and
 * by the deprecation_warnings test with those warnings as errors, which must
 * fail with both warnings (the test matches their messages, which this file
 * must not contain).
 */
#include "kamak/kamak.h"

void kamak_deprecated_probe(kamak_call *call);

void kamak_deprecated_probe(kamak_call *call)
{
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.on_sample = NULL; /* a deprecated member (not marked for MSVC's C) */
    (void)o;
    /* a deprecated function, called in an assignment: MSVC's C does not
     * warn on one called in an initializer */
    kamak_status st;
    st = kamak_call_log_text(call, KAMAK_LOG_INFO, KAMAK_STR(""), KAMAK_STR("text"));
    (void)st;
}
