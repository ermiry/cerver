/**
 * @file cerver/version.h
 * @brief The version of the cerver library that was compiled.
 */

#ifndef _CERVER_VERSION_H_
#define _CERVER_VERSION_H_

#include "cerver/config.h"

/**
 * @defgroup version Version
 * @brief The values of the version and the functions that get and print them.
 * @{
 */

/** @brief The id of the version, like `3.0b-3` or `1.8.2`. */
#define CERVER_VERSION				"3.0b-30"

/** @brief The name of the version, like `Beta 3.0b-3` or `Release 1.8.2`. */
#define CERVER_VERSION_NAME			"Beta 3.0b-30"

/** @brief The date of the version, as `dd/mm/yyyy`. */
#define CERVER_VERSION_DATE			"26/12/2026"

/** @brief The time of the version, as `hh:mm` with its time zone. */
#define CERVER_VERSION_TIME			"11:24 CST"

/** @brief The author of the version. */
#define CERVER_VERSION_AUTHOR		"Erick Salas"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Returns the id of the version of the library that is loaded.
 *
 * #CERVER_VERSION is the one of the headers that a program was compiled with, so they are different when only the
 * library was changed.
 *
 * @return the id, a static string that must not be freed
 * @since 3.0b-31
 */
CERVER_EXPORT const char *cerver_version_get (void);

/**
 * @brief Prints the name, the date and the time, and the author of the version.
 *
 * It logs with cerver_log_both (), so the lines go to stdout and to the log file, ignoring the quiet flag.
 */
CERVER_EXPORT void cerver_version_print_full (void);

/**
 * @brief Prints the id of the version (#CERVER_VERSION).
 *
 * It logs with cerver_log_both (), so the line goes to stdout and to the log file, ignoring the quiet flag.
 */
CERVER_EXPORT void cerver_version_print_version_id (void);

/**
 * @brief Prints the name of the version (#CERVER_VERSION_NAME).
 *
 * It logs with cerver_log_both (), so the line goes to stdout and to the log file, ignoring the quiet flag.
 */
CERVER_EXPORT void cerver_version_print_version_name (void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
