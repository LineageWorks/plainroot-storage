/**
 * @file
 * @brief Symbol visibility annotations for the Storage client library.
 */

#ifndef PLAINROOT_STORAGE_CLIENT_EXPORT_H
#define PLAINROOT_STORAGE_CLIENT_EXPORT_H

#if defined(_WIN32) || defined(__CYGWIN__)
#  if defined(PLAINROOT_STORAGE_CLIENT_BUILD)
#    define PLAINROOT_STORAGE_CLIENT_API __declspec(dllexport)
#  else
#    define PLAINROOT_STORAGE_CLIENT_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define PLAINROOT_STORAGE_CLIENT_API __attribute__((visibility("default")))
#else
#  define PLAINROOT_STORAGE_CLIENT_API
#endif

#endif
