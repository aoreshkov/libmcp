/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file export.h
 * @brief Symbol export, attribute and linkage macros shared by all public headers.
 */
#ifndef MCP_EXPORT_H
#define MCP_EXPORT_H

#include "mcp/config.h"

/**
 * @def MCP_API
 * Marks a public function: exported from a shared library (`dllexport` or
 * default visibility) and, on Windows, imported by applications.
 *
 * @def MCP_NODISCARD
 * The caller must inspect the returned value.
 *
 * @def MCP_DEPRECATED
 * Marks a function that tracks a deprecated protocol feature; @p msg says how
 * to migrate.
 *
 * @def MCP_DEPRECATED_MEMBER
 * Marks a struct member that tracks a deprecated protocol feature, in C only:
 * C++ compilers would warn on every copy of the struct.
 *
 * @def MCP_BEGIN_DECLS
 * Opens `extern "C"` in C++; empty in C.
 *
 * @def MCP_END_DECLS
 * Closes #MCP_BEGIN_DECLS.
 */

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

/*
 * MCP_DEPRECATED(msg): marks a function that tracks a deprecated protocol
 * feature; MCP_DEPRECATED_MEMBER(msg) does the same for a struct member, in
 * C only (C++ compilers would warn on every copy of the struct).
 * Define MCP_NO_DEPRECATION_WARNINGS before including any libmcp header to
 * silence them, for an application that must keep supporting such a feature.
 * At run time the on_deprecation hooks report the same features.
 */
#if defined(MCP_BUILDING_LIBRARY) || defined(MCP_NO_DEPRECATION_WARNINGS)
#  define MCP_DEPRECATED(msg)
#  define MCP_DEPRECATED_MEMBER(msg)
#elif defined(__cplusplus) && __cplusplus >= 201402L
/* Clang warns on every implicit copy of a struct with a deprecated member. */
#  define MCP_DEPRECATED(msg) [[deprecated(msg)]]
#  define MCP_DEPRECATED_MEMBER(msg)
#elif !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#  define MCP_DEPRECATED(msg) [[deprecated(msg)]]
#  define MCP_DEPRECATED_MEMBER(msg) [[deprecated(msg)]]
#elif defined(__cplusplus) && (defined(__GNUC__) || defined(__clang__))
#  define MCP_DEPRECATED(msg) __attribute__((deprecated(msg)))
#  define MCP_DEPRECATED_MEMBER(msg)
#elif defined(__GNUC__) || defined(__clang__)
#  define MCP_DEPRECATED(msg) __attribute__((deprecated(msg)))
#  define MCP_DEPRECATED_MEMBER(msg) __attribute__((deprecated(msg)))
#elif defined(_MSC_VER)
#  define MCP_DEPRECATED(msg) __declspec(deprecated(msg))
#  define MCP_DEPRECATED_MEMBER(msg) /* MSVC's C has no deprecated members */
#else
#  define MCP_DEPRECATED(msg)
#  define MCP_DEPRECATED_MEMBER(msg)
#endif

#ifdef __cplusplus
#  define MCP_BEGIN_DECLS extern "C" {
#  define MCP_END_DECLS }
#else
#  define MCP_BEGIN_DECLS
#  define MCP_END_DECLS
#endif

#endif /* MCP_EXPORT_H */
