/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file export.h
 * @brief Symbol export, attribute and linkage macros shared by all public headers.
 */
#ifndef KAMAK_EXPORT_H
#define KAMAK_EXPORT_H

#include "kamak/config.h"

/**
 * @def KAMAK_API
 * Marks a public function: exported from a shared library (`dllexport` or
 * default visibility) and, on Windows, imported by applications.
 *
 * @def KAMAK_NODISCARD
 * The caller must inspect the returned value.
 *
 * @def KAMAK_DEPRECATED
 * Marks a function that tracks a deprecated protocol feature; @p msg says how
 * to migrate.
 *
 * @def KAMAK_DEPRECATED_MEMBER
 * Marks a struct member that tracks a deprecated protocol feature, in C only:
 * C++ compilers would warn on every copy of the struct.
 *
 * @def KAMAK_BEGIN_DECLS
 * Opens `extern "C"` in C++; empty in C.
 *
 * @def KAMAK_END_DECLS
 * Closes #KAMAK_BEGIN_DECLS.
 */

#if defined(_WIN32) || defined(__CYGWIN__)
#  if KAMAK_SHARED && !defined(KAMAK_LINK_INTERNAL)
#    if defined(KAMAK_BUILDING_LIBRARY)
#      define KAMAK_API __declspec(dllexport)
#    else
#      define KAMAK_API __declspec(dllimport)
#    endif
#  else
#    define KAMAK_API
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define KAMAK_API __attribute__((visibility("default")))
#else
#  define KAMAK_API
#endif

#if defined(__cplusplus) && __cplusplus >= 201703L
#  define KAMAK_NODISCARD [[nodiscard]]
#elif !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#  define KAMAK_NODISCARD [[nodiscard]]
#elif defined(__GNUC__) || defined(__clang__)
#  define KAMAK_NODISCARD __attribute__((warn_unused_result))
#elif defined(_MSC_VER)
#  define KAMAK_NODISCARD _Check_return_
#else
#  define KAMAK_NODISCARD
#endif

/*
 * KAMAK_DEPRECATED(msg): marks a function that tracks a deprecated protocol
 * feature; KAMAK_DEPRECATED_MEMBER(msg) does the same for a struct member, in
 * C only (C++ compilers would warn on every copy of the struct).
 * Define KAMAK_NO_DEPRECATION_WARNINGS before including any libkamak header to
 * silence them, for an application that must keep supporting such a feature.
 * At run time the on_deprecation hooks report the same features.
 */
#if defined(KAMAK_BUILDING_LIBRARY) || defined(KAMAK_NO_DEPRECATION_WARNINGS)
#  define KAMAK_DEPRECATED(msg)
#  define KAMAK_DEPRECATED_MEMBER(msg)
#elif defined(__cplusplus) && __cplusplus >= 201402L
/* Clang warns on every implicit copy of a struct with a deprecated member. */
#  define KAMAK_DEPRECATED(msg) [[deprecated(msg)]]
#  define KAMAK_DEPRECATED_MEMBER(msg)
#elif !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#  define KAMAK_DEPRECATED(msg) [[deprecated(msg)]]
#  define KAMAK_DEPRECATED_MEMBER(msg) [[deprecated(msg)]]
#elif defined(__cplusplus) && (defined(__GNUC__) || defined(__clang__))
#  define KAMAK_DEPRECATED(msg) __attribute__((deprecated(msg)))
#  define KAMAK_DEPRECATED_MEMBER(msg)
#elif defined(__GNUC__) || defined(__clang__)
#  define KAMAK_DEPRECATED(msg) __attribute__((deprecated(msg)))
#  define KAMAK_DEPRECATED_MEMBER(msg) __attribute__((deprecated(msg)))
#elif defined(_MSC_VER)
#  define KAMAK_DEPRECATED(msg) __declspec(deprecated(msg))
#  define KAMAK_DEPRECATED_MEMBER(msg) /* MSVC's C has no deprecated members */
#else
#  define KAMAK_DEPRECATED(msg)
#  define KAMAK_DEPRECATED_MEMBER(msg)
#endif

#ifdef __cplusplus
#  define KAMAK_BEGIN_DECLS extern "C" {
#  define KAMAK_END_DECLS }
#else
#  define KAMAK_BEGIN_DECLS
#  define KAMAK_END_DECLS
#endif

#endif /* KAMAK_EXPORT_H */
