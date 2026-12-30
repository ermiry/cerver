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

/** @brief The id of the version, like `2.0b-74` or `1.8.2`. */
#define CERVER_VERSION				"2.0.15"

/** @brief The name of the version, like `Beta 2.0b-74` or `Release 1.8.2`. */
#define CERVER_VERSION_NAME			"Release 2.0.15"

/** @brief The date of the version, as `dd/mm/yyyy`. */
#define CERVER_VERSION_DATE			"29/12/2026"

/** @brief The time of the version, as `hh:mm` with its time zone. */
#define CERVER_VERSION_TIME			"22:46 CST"

/** @brief The author of the version. */
#define CERVER_VERSION_AUTHOR		"Erick Salas"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Gets the id of the version of the library that is loaded (#CERVER_VERSION when it was compiled).
 *
 * The macro is the one of the headers of the program, so they are different when the library was changed.
 *
 * @return the id, a static string that is never released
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
