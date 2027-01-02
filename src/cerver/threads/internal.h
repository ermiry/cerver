/**
 * @file threads/internal.h
 * @internal
 * @brief What only the library and its tests use of the threads, never in the headers that are installed.
 */

#ifndef _CERVER_THREADS_INTERNAL_H_
#define _CERVER_THREADS_INTERNAL_H_

#include "cerver/config.h"

#include "cerver/threads/thpool.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CERVER_TEST_HOOKS

/**
 * @internal
 * @brief The tests set it to stop the one that pushed a job right before it sends its notice. It is only in the
 * builds of the tests.
 */
CERVER_PRIVATE void (*thpool_notice_hook)(Thpool *thpool);

#endif

#ifdef __cplusplus
}
#endif

#endif
