/**
 * @file cerver/http/core/public.h
 * @brief The static paths of a CerverHttp: the directories whose files are served, with their authentication.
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

/**
 * @brief A directory whose files the cerver serves, with its authentication.
 */
typedef struct HttpStaticPath {

	/** @brief The path of the directory. */
	String *path;

	/** @brief How the requests of its files authenticate. */
	CerverHttpRouteAuthType auth_type;

	/** @brief Decodes the data of a bearer JWT from its claims, for the request of a file. */
	CerverHttpDecodeData decode_data;
	/** @brief Releases the decoded data after the request. */
	void (*delete_decoded_data)(void *);

	/** @brief The method of HTTP_ROUTE_AUTH_TYPE_CUSTOM. */
	HttpAuthenticationHandler authentication_handler;

	/**
	 * @brief The hidden files are also served, see cerver_http_static_path_set_hidden_files ().
	 *
	 * @since 3.0b-31
	 */
	bool hidden_files;

} HttpStaticPath;

/** @brief The only hidden name that is served without cerver_http_static_path_set_hidden_files () (RFC 8615). */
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
CERVER_EXPORT void cerver_http_static_path_set_auth (
	HttpStaticPath *static_path, CerverHttpRouteAuthType auth_type
);

/**
 * @brief Sets how the data of the bearer JWT of a static path (HTTP_ROUTE_AUTH_TYPE_BEARER) is decoded, and how it
 * is released after the request.
 *
 * @param[in,out] static_path the static path, NULL is ignored
 * @param[in] decode_data decodes the claims of the token
 * @param[in] delete_decoded_data releases the decoded data
 * @since 3.0b-7 decode_data is a CerverHttpDecodeData: it takes the claims as a value of the JSON of cerver.
 */
CERVER_EXPORT void cerver_http_static_path_set_decode_data (
	HttpStaticPath *static_path,
	CerverHttpDecodeData decode_data,
	void (*delete_decoded_data)(void *)
);

/**
 * @brief Sets the method that authenticates the requests of a static path with HTTP_ROUTE_AUTH_TYPE_CUSTOM.
 *
 * @param[in,out] static_path the static path, NULL is ignored
 * @param[in] authentication_handler returns 0 when the request is authenticated and 1 on error
 */
CERVER_EXPORT void cerver_http_static_path_set_authentication_handler (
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
 * @note A file that a handler sends, like with cerver_http_response_send_file (), is not checked.
 *
 * @param[in,out] static_path the static path, NULL is ignored
 * @param[in] hidden_files true to serve them
 * @since 3.0b-31
 */
CERVER_EXPORT void cerver_http_static_path_set_hidden_files (
	HttpStaticPath *static_path, const bool hidden_files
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
 * cerver_http_static_path_set_hidden_files ().
 *
 * @note A file can have more names than the ones that are compared, like a hard link or its path inside another static
 * path that also has it: to protect it with all of them, set the authentication in every static path that has it
 * (cerver_http_static_path_set_auth ()).
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] static_path the path, copied; an absolute path is recommended
 * @return the new static path, that the CerverHttp owns; NULL for a NULL argument or if it could not be allocated
 */
CERVER_EXPORT HttpStaticPath *cerver_http_static_path_add (
	CerverHttp *http_cerver, const char *static_path
);

/**
 * @brief Removes a directory from the static paths and releases it.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] static_path the path, compared with the paths of the static paths
 * @retval 0 the static path was removed
 * @retval 1 a NULL argument or the path is not a static path
 * @since 3.0b-12 it replaces http_receive_public_path_remove ().
 */
CERVER_EXPORT u8 cerver_http_static_path_remove (
	CerverHttp *http_cerver, const char *static_path
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
