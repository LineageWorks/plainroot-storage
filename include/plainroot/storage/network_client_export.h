/**
 * @file
 * @brief Symbol visibility annotations for the Networkd client library.
 */

#ifndef PLAINROOT_STORAGE_NETWORK_CLIENT_EXPORT_H
#define PLAINROOT_STORAGE_NETWORK_CLIENT_EXPORT_H

#if defined(_WIN32) || defined(__CYGWIN__)
#define PLAINROOT_STORAGE_NETWORK_CLIENT_API
#elif defined(PLAINROOT_STORAGE_NETWORK_CLIENT_BUILD)
#define PLAINROOT_STORAGE_NETWORK_CLIENT_API __attribute__((visibility("default")))
#else
#define PLAINROOT_STORAGE_NETWORK_CLIENT_API __attribute__((visibility("default")))
#endif

#endif
