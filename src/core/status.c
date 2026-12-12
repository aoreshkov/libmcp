/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

const char *kamak_status_str(kamak_status status)
{
    switch (status) {
    case KAMAK_OK:
        return "ok";
    case KAMAK_ERR_INVALID_ARGUMENT:
        return "invalid argument";
    case KAMAK_ERR_NO_MEMORY:
        return "out of memory";
    case KAMAK_ERR_LIMIT_EXCEEDED:
        return "limit exceeded";
    case KAMAK_ERR_INVALID_UTF8:
        return "invalid UTF-8";
    case KAMAK_ERR_PARSE:
        return "parse error";
    case KAMAK_ERR_TYPE_MISMATCH:
        return "type mismatch";
    case KAMAK_ERR_NOT_FOUND:
        return "not found";
    case KAMAK_ERR_OUT_OF_RANGE:
        return "out of range";
    case KAMAK_ERR_DUPLICATE_KEY:
        return "duplicate key";
    case KAMAK_ERR_BUFFER_TOO_SMALL:
        return "buffer too small";
    case KAMAK_ERR_UNSUPPORTED:
        return "unsupported";
    case KAMAK_ERR_IO:
        return "I/O error";
    case KAMAK_ERR_PROTOCOL:
        return "protocol error";
    case KAMAK_ERR_INTERNAL:
        return "internal error";
    case KAMAK_PENDING:
        return "pending";
    case KAMAK_INPUT_REQUIRED:
        return "input required";
    case KAMAK_ERR_RPC:
        return "JSON-RPC error";
    case KAMAK_ERR_CANCELLED:
        return "cancelled";
    case KAMAK_ERR_TIMEOUT:
        return "timed out";
    case KAMAK_ERR_UNAUTHORIZED:
        return "unauthorized";
    }
    return "unknown status";
}
