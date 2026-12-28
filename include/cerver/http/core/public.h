/**
 * @file cerver/http/core/public.h
 * @brief The static paths of an HttpCerver: the directories whose files are served, with their authentication.
 */

#ifndef _CERVER_HTTP_CORE_PUBLIC_H_
#define _CERVER_HTTP_CORE_PUBLIC_H_

#include "cerver/config.h"

#include "cerver/http/core/http.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_public Static paths
 * @ingroup http_core
 * @brief The directories whose files the cerver serves.
 * @{
 */

/** @brief The size of the Cache-Control of a static path, with its null byte. */
#define HTTP_STATIC_PATH_CACHE_CONTROL_SIZE			256

/**
 * @brief A directory whose files the cerver serves, with its authentication.
 */
typedef struct HttpStaticPath {

	/** @brief The path of the directory. */
	String *path;

	/** @brief How the requests of its files authenticate. */
	HttpRouteAuthType auth_type;

	/** @brief Decodes the data of a bearer JWT, for the request of a file. */
	void *(*decode_data)(void *);
	/** @brief Releases the decoded data after the request. */
	void (*delete_decoded_data)(void *);

	/** @brief The method of HTTP_ROUTE_AUTH_TYPE_CUSTOM. */
	HttpAuthenticationHandler authentication_handler;

	/**
	 * @brief The hidden files are also served, see http_static_path_set_hidden_files ().
	 *
	 * @since 2.1b-40
	 */
	bool hidden_files;

	/**
	 * @brief The Cache-Control of the files, see http_static_path_set_cache_control ().
	 *
	 * @since 2.0.4
	 */
	String *cache_control;

	/**
	 * @brief The compressed files are used, see http_static_path_set_precompressed ().
	 *
	 * @since 2.0.4
	 */
	bool precompressed;

} HttpStaticPath;

/** @brief The only hidden name that is served without http_static_path_set_hidden_files () (RFC 8615). */
#define HTTP_STATIC_PATH_WELL_KNOWN				"/.well-known"

/**
 * @brief Sets the authentication of the files of a whole static path.
 *
 * A request is authenticated with the static path that has its file, or with the first one that has
 * authentication when none has it, so a file that does not exist is answered like a protected one; a request that
 * fails it is answered with 401, before its file is looked for.
 *
 * @param[in,out] static_path the static path, NULL is ignored
 * @param[in] auth_type how its requests authenticate
 */
CERVER_EXPORT void http_static_path_set_auth (
	HttpStaticPath *static_path, HttpRouteAuthType auth_type
);

/**
 * @brief Sets how the data of the bearer JWT of a static path (HTTP_ROUTE_AUTH_TYPE_BEARER) is decoded, and how it
 * is released after the request.
 *
 * @param[in,out] static_path the static path, NULL is ignored
 * @param[in] decode_data decodes the payload of the token
 * @param[in] delete_decoded_data releases the decoded data
 */
CERVER_EXPORT void http_static_path_set_decode_data (
	HttpStaticPath *static_path,
	void *(*decode_data)(void *),
	void (*delete_decoded_data)(void *)
);

/**
 * @brief Sets the method that authenticates the requests of a static path with HTTP_ROUTE_AUTH_TYPE_CUSTOM.
 *
 * @param[in,out] static_path the static path, NULL is ignored
 * @param[in] authentication_handler returns 0 when the request is authenticated and 1 on error
 */
CERVER_EXPORT void http_static_path_set_authentication_handler (
	HttpStaticPath *static_path,
	HttpAuthenticationHandler authentication_handler
);

/**
 * @brief Sets whether the hidden files of a static path are served, the default is false.
 *
 * A file is hidden when a segment of its path inside the directory starts with a dot, like "/.env" or "/.git/config".
 * Both the path of the url and the real one of a symbolic link are checked, so a link to a hidden file is also hidden.
 * "/.well-known" is served as the first segment, but not the hidden files inside it. The request of a hidden file is
 * answered as one of a file that does not exist.
 *
 * @note A volume of a ConfigMap or a Secret of Kubernetes keeps its files in directories that start with "..", so a
 * static path that is one of these volumes needs this setting.
 * @note A file that a handler sends, like with http_response_send_file (), is not checked.
 *
 * @param[in,out] static_path the static path, NULL is ignored
 * @param[in] hidden_files true to serve them
 * @since 2.1b-40
 */
CERVER_EXPORT void http_static_path_set_hidden_files (
	HttpStaticPath *static_path, const bool hidden_files
);

/**
 * @brief Sets the Cache-Control of the files of a static path, the default is none.
 *
 * It is in the 200, the 206 and the 304 of a file, never in an error like a 404 or a 416.
 *
 * @param[in,out] static_path the static path
 * @param[in] cache_control the value, copied, like "public, max-age=31536000, immutable"; NULL removes it
 * @retval 0 it was set
 * @retval 1 a NULL static path, an empty value, one with a control character or that does not fit in
 * #HTTP_STATIC_PATH_CACHE_CONTROL_SIZE, or without memory; the static path keeps the one that it had
 * @note It is set before cerver_start ().
 * @since 2.0.4
 */
CERVER_EXPORT u8 http_static_path_set_cache_control (
	HttpStaticPath *static_path, const char *cache_control
);

/**
 * @brief Sets whether a file is sent from the one next to it with ".gz" at the end of its name, the default is false.
 *
 * A request that accepts gzip gets the compressed file, with the Content-Type of the original and its own entity tag;
 * any other one gets the original. Both have "Vary: Accept-Encoding". The compressed file is not used when it does not
 * exist, when it is older than the original, or when its own request would not be answered with it: a hidden file, one
 * of a route or a link to the outside. When it can not be opened the original is sent. A file without its original is
 * not found.
 *
 * @param[in,out] static_path the static path, NULL is ignored
 * @param[in] precompressed true to use them
 * @note cerver does not compress the files: they are created when the application is built, like with "gzip -k".
 * @note It is set before cerver_start ().
 * @since 2.0.4
 */
CERVER_EXPORT void http_static_path_set_precompressed (
	HttpStaticPath *static_path, const bool precompressed
);

/**
 * @brief Adds a directory whose files are served when they are requested.
 *
 * The routes are first: a file is not served when its path inside the directory, the one of the url or the real one of
 * a symbolic link, is the one of any route that the listener serves with an endpoint for the method of the request (a
 * HEAD also takes the GET). It is also so for a param or a wildcard when a more specific route has the path with other
 * methods. In a disk that does not distinguish upper and lower case letters, the path is compared without the case of
 * its letters (ASCII). The request is answered as one without a file.
 *
 * In another listener, only an endpoint without params has its file: a param or a wildcard that the listener of the
 * request does not serve does not hide the files there.
 *
 * A url with an empty segment, "." or ".." is never the one of a file, and a hidden file is only served with
 * http_static_path_set_hidden_files ().
 *
 * @note A file can have more names than the ones that are compared, like a hard link or its path inside another static
 * path that also has it: to protect it with all of them, set the authentication in every static path that has it
 * (http_static_path_set_auth ()).
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] static_path the path, copied; an absolute path is recommended
 * @return the new static path, that the HttpCerver owns; NULL for a NULL argument or if it could not be allocated
 */
CERVER_EXPORT HttpStaticPath *http_cerver_static_path_add (
	HttpCerver *http_cerver, const char *static_path
);

/**
 * @brief Removes a directory from the static paths and releases it.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] static_path the path, compared with the paths of the static paths
 * @retval 0 the static path was removed
 * @retval 1 a NULL argument or the path is not a static path
 */
CERVER_EXPORT u8 http_receive_public_path_remove (
	HttpCerver *http_cerver, const char *static_path
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
