/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file export.h
 * @brief Symbol export, attribute and linkage macros shared by all public headers.
 */
#ifndef MCP_EXPORT_H
#define MCP_EXPORT_H

#include "mcp/config.h"

#if defined(_WIN32) || defined(__CYGWIN__)
#  if MCP_SHARED && !defined(MCP_LINK_INTERNAL)
#    if defined(MCP_BUILDING_LIBRARY)
#      define MCP_API __declspec(dllexport)
#    else
#      define MCP_API __declspec(dllimport)
#    endif
#  else
#    define MCP_API
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define MCP_API __attribute__((visibility("default")))
#else
#  define MCP_API
#endif

/* MCP_NODISCARD: the caller must inspect the returned value. */
#if defined(__cplusplus) && __cplusplus >= 201703L
#  define MCP_NODISCARD [[nodiscard]]
#elif !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#  define MCP_NODISCARD [[nodiscard]]
#elif defined(__GNUC__) || defined(__clang__)
#  define MCP_NODISCARD __attribute__((warn_unused_result))
#elif defined(_MSC_VER)
#  define MCP_NODISCARD _Check_return_
#else
#  define MCP_NODISCARD
#endif

/* MCP_DEPRECATED(msg): marks API that tracks a deprecated protocol feature. */
#if defined(__cplusplus) && __cplusplus >= 201402L
#  define MCP_DEPRECATED(msg) [[deprecated(msg)]]
#elif !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#  define MCP_DEPRECATED(msg) [[deprecated(msg)]]
#elif defined(__GNUC__) || defined(__clang__)
#  define MCP_DEPRECATED(msg) __attribute__((deprecated(msg)))
#elif defined(_MSC_VER)
#  define MCP_DEPRECATED(msg) __declspec(deprecated(msg))
#else
#  define MCP_DEPRECATED(msg)
#endif

#ifdef __cplusplus
#  define MCP_BEGIN_DECLS extern "C" {
#  define MCP_END_DECLS }
#else
#  define MCP_BEGIN_DECLS
#  define MCP_END_DECLS
#endif

#endif /* MCP_EXPORT_H */
