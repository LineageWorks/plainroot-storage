/**
 * @file
 * @brief Symbol visibility annotations for the Storage shared library.
 */

#ifndef PLAINROOT_STORAGE_EXPORT_H
#define PLAINROOT_STORAGE_EXPORT_H

#if defined(_WIN32) || defined(__CYGWIN__)
#  if defined(PLAINROOT_STORAGE_BUILD)
#    define PLAINROOT_STORAGE_API __declspec(dllexport)
#  else
#    define PLAINROOT_STORAGE_API __declspec(dllimport)
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define PLAINROOT_STORAGE_API __attribute__((visibility("default")))
#else
#  define PLAINROOT_STORAGE_API
#endif

#endif
