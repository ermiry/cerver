/**
 * @file cerver/http/routes/tree.h
 * @brief The routes tree of an HTTP cerver: its groups, its endpoints, their settings and how a url is matched.
 */

#ifndef _CERVER_HTTP_TREE_H_
#define _CERVER_HTTP_TREE_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/routes/middleware.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/routes/validator.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/settings.h"

#include "cerver/jwt/jwt.h"

/**
 * @defgroup http_routes Routes
 * @ingroup http
 * @brief The routes of an HTTP cerver: the groups and the endpoints of the routes tree, their middlewares and
 * validators.
 */

/**
 * @defgroup http_routes_tree_values Values
 * @ingroup http_routes
 * @brief The limits and the characters of the paths of the routes tree.
 * @{
 */

/** @brief The most params of a route; a route with more is a registration error. */
#define HTTP_TREE_DEFAULT_MAX_PARAMS			16

/** @brief The size of the first registration error that the tree keeps. */
#define HTTP_TREE_ERROR_SIZE					256

/** @brief The size of the Allow header of a node. */
#define HTTP_TREE_ALLOW_SIZE					HTTP_ROUTE_METHODS_STRING_SIZE

/** @brief The separator of the segments of a path. */
#define HTTP_TREE_PATH_SEPARATOR				'/'

/** @brief The prefix of a param segment, like `:id`. */
#define HTTP_TREE_PARAM_PREFIX					':'

/** @brief The prefix of a wildcard segment, like `*path`, only in the last segment. */
#define HTTP_TREE_WILDCARD_PREFIX				'*'

/** @brief The start of the validator of a param, like `:id<objectid>`. */
#define HTTP_TREE_VALIDATOR_START				'<'

/** @brief The end of the validator of a param. */
#define HTTP_TREE_VALIDATOR_END					'>'

/** @} */

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpReceive;

struct _HttpTree;

/**
 * @defgroup http_routes_trailing_slash Trailing slash
 * @ingroup http_routes
 * @brief How a path with a trailing slash is matched.
 * @{
 */

/**
 * @brief The X-macro table of the trailing slash policies: the number, the name, the string and the description
 * of each one.
 */
#define HTTP_TRAILING_SLASH_MAP(XX)																								\
	XX(0,	NONE, 			None,			Undefined)																				\
	XX(1,	TOLERANT, 		Tolerant,		A path with a trailing slash matches the same route as the path without it)				\
	XX(2,	STRICT, 		Strict,			A path with a trailing slash does not match a route without it)							\
	XX(3,	REDIRECT, 		Redirect,		A path with a trailing slash is redirected with 308 to the path without it)

/**
 * @brief The trailing slash policy, one `HTTP_TRAILING_SLASH_<name>` for each row of #HTTP_TRAILING_SLASH_MAP.
 */
typedef enum CerverHttpTrailingSlash {

	#define XX(num, name, string, description) HTTP_TRAILING_SLASH_##name = num,
	HTTP_TRAILING_SLASH_MAP (XX)
	#undef XX

	/** @brief The number of policies, the first value that is not valid. */
	HTTP_TRAILING_SLASH_MAX

} CerverHttpTrailingSlash;

/**
 * @brief Returns the string of a trailing slash policy.
 *
 * @param[in] trailing_slash the policy
 * @return the string of its row in #HTTP_TRAILING_SLASH_MAP, or the one of HTTP_TRAILING_SLASH_NONE for a value out
 * of the table; a static string that must not be freed
 */
CERVER_PUBLIC const char *cerver_http_trailing_slash_to_string (
	const CerverHttpTrailingSlash trailing_slash
);

/**
 * @brief Returns the description of a trailing slash policy.
 *
 * @param[in] trailing_slash the policy
 * @return the description of its row in #HTTP_TRAILING_SLASH_MAP, or the one of HTTP_TRAILING_SLASH_NONE for a
 * value out of the table; a static string that must not be freed
 */
CERVER_PUBLIC const char *cerver_http_trailing_slash_description (
	const CerverHttpTrailingSlash trailing_slash
);

/** @brief The default trailing slash policy of a tree. */
#define HTTP_TREE_DEFAULT_TRAILING_SLASH		HTTP_TRAILING_SLASH_TOLERANT

/** @} */

/**
 * @defgroup http_routes_settings Settings
 * @ingroup http_routes
 * @brief The settings that a group passes to its subgroups and endpoints; each one is inherited from the nearest
 * group that set it.
 * @{
 */

/**
 * @brief The size of the name of a pool of threads (http/core/pool.h), with its end.
 *
 * @since 3.0b-5
 */
#define HTTP_POOL_NAME_SIZE							32

/** @} */

/**
 * @defgroup http_routes_endpoint Endpoints
 * @ingroup http_routes
 * @brief The handler of a method in a path, and its settings.
 *
 * The settings of an endpoint and of its groups are resolved when the cerver starts; the setters ignore a NULL
 * endpoint.
 * @{
 */

/**
 * @brief Returns the complete path of an endpoint.
 *
 * @param[in] endpoint the endpoint
 * @return the path, NULL for a NULL endpoint
 */
CERVER_EXPORT const String *cerver_http_endpoint_get_path (
	const CerverHttpEndpoint *endpoint
);

/**
 * @brief Returns the method of an endpoint.
 *
 * @param[in] endpoint the endpoint
 * @return the method, REQUEST_METHOD_UNDEFINED for a NULL endpoint
 */
CERVER_EXPORT CerverHttpMethod cerver_http_endpoint_get_method (
	const CerverHttpEndpoint *endpoint
);

/**
 * @brief Sets the modifier of an endpoint.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] modifier the modifier
 */
CERVER_EXPORT void cerver_http_endpoint_set_modifier (
	CerverHttpEndpoint *endpoint, const CerverHttpRouteModifier modifier
);

/**
 * @brief Sets the authentication type of an endpoint.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] auth_type the authentication type
 */
CERVER_EXPORT void cerver_http_endpoint_set_auth (
	CerverHttpEndpoint *endpoint, const CerverHttpRouteAuthType auth_type
);

/**
 * @brief Sets the methods that decode the data of the JWT of a request and release it.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] decode_data the method that decodes the data, from the claims of the token
 * @param[in] delete_decoded_data the method that releases it, NULL so it is not freed
 * @warning With CERVER_HANDLER_TYPE_EVENTS decode_data runs in an I/O thread, that reads no other connection
 * until it returns: it must not wait.
 * @since 3.0b-7 decode_data is a CerverHttpDecodeData: it takes the claims as a value of the JSON of cerver.
 */
CERVER_EXPORT void cerver_http_endpoint_set_decode_data (
	CerverHttpEndpoint *endpoint,
	CerverHttpDecodeData decode_data, void (*delete_decoded_data)(void *)
);

/**
 * @brief Decodes the data of the JWT of a request into a json string, released with free ().
 *
 * @param[in,out] endpoint the endpoint
 */
CERVER_EXPORT void cerver_http_endpoint_set_decode_data_into_json (
	CerverHttpEndpoint *endpoint
);

/**
 * @brief Sets the authentication handler of an endpoint with HTTP_ROUTE_AUTH_TYPE_CUSTOM.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] authentication_handler the handler, it returns 0 on success and 1 on error
 */
CERVER_EXPORT void cerver_http_endpoint_set_authentication_handler (
	CerverHttpEndpoint *endpoint, const HttpAuthenticationHandler authentication_handler
);

/**
 * @brief Sets whether the authentication handler of an endpoint needs the body of the request, like
 * http_route_set_authentication_with_body ().
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] authentication_with_body true to authenticate after the body was received
 */
CERVER_EXPORT void cerver_http_endpoint_set_authentication_with_body (
	CerverHttpEndpoint *endpoint, const bool authentication_with_body
);

/**
 * @brief Sets the custom data of an endpoint.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] custom_data the custom data, the endpoint owns it
 * @param[in] delete_custom_data releases it when the endpoint is deleted, NULL to keep it
 * @note A different custom data releases the one that the endpoint had with its delete; the same one is kept.
 */
CERVER_EXPORT void cerver_http_endpoint_set_custom_data (
	CerverHttpEndpoint *endpoint, void *custom_data, void (*delete_custom_data)(void *)
);

/**
 * @brief Returns the custom data of an endpoint, or the one that it inherits from its groups.
 *
 * @param[in] endpoint the endpoint
 * @return the custom data, NULL for a NULL endpoint; the inherited one is known after the cerver starts
 */
CERVER_EXPORT const void *cerver_http_endpoint_get_custom_data (
	const CerverHttpEndpoint *endpoint
);

/**
 * @brief Sets the max body size of the requests of an endpoint.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] max_body_size the size in bytes, 0 uses the one of the cerver
 */
CERVER_EXPORT void cerver_http_endpoint_set_max_body_size (
	CerverHttpEndpoint *endpoint, const size_t max_body_size
);

/**
 * @brief Sets the max size of each file of the multipart requests of an endpoint; a bigger one is answered
 * with 413.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] max_file_size the size in bytes, 0 uses the one of the cerver (cerver_http_set_max_file_size ())
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_endpoint_set_max_file_size (
	CerverHttpEndpoint *endpoint, const size_t max_file_size
);

/**
 * @brief Sets the max parts of the multipart requests of an endpoint; a request with more is answered with 413.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] max_multipart_parts the parts, 0 uses the ones of the cerver (cerver_http_set_max_multipart_parts ())
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_endpoint_set_max_multipart_parts (
	CerverHttpEndpoint *endpoint, const unsigned int max_multipart_parts
);

/**
 * @brief Sets the methods that take the parts of the multipart requests of an endpoint while their body arrives:
 * cerver saves none of their files and keeps none of their values (#CerverHttpPartHandlers).
 *
 * The limits of the endpoint still apply: its max parts, its max file size (for the bytes of each part with a
 * filename) and its max body size.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] handlers the methods, they are copied; NULL for cerver to take the parts again
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_endpoint_set_part_handlers (
	CerverHttpEndpoint *endpoint, const CerverHttpPartHandlers *handlers
);

/**
 * @brief Sets whether an endpoint answers the CORS preflights and adds the Access-Control-Allow-Origin of a
 * whitelisted origin to its responses.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] cors true to enable it
 */
CERVER_EXPORT void cerver_http_endpoint_set_cors (
	CerverHttpEndpoint *endpoint, const bool cors
);

/**
 * @brief Sets whether the 200 responses to GET and HEAD of an endpoint have an entity tag, and are answered with
 * 304 when it matches.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] etag true to enable it
 */
CERVER_EXPORT void cerver_http_endpoint_set_etag (
	CerverHttpEndpoint *endpoint, const bool etag
);

/**
 * @brief Sets whether the responses of an endpoint are compressed with gzip when the request accepts it.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] compression true to enable it
 */
CERVER_EXPORT void cerver_http_endpoint_set_compression (
	CerverHttpEndpoint *endpoint, const bool compression
);

/**
 * @brief Sets the smallest body of the responses of an endpoint that is compressed.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] min_size the size in bytes, 0 uses the one of the cerver (cerver_http_set_compression_min_size ())
 * @note It only applies to an endpoint whose responses are compressed (cerver_http_endpoint_set_compression ()).
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_endpoint_set_compression_min_size (
	CerverHttpEndpoint *endpoint, const size_t min_size
);

/**
 * @brief Sets the level of the compression of the responses of an endpoint.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] level from #HTTP_COMPRESSION_MIN_LEVEL to #HTTP_COMPRESSION_MAX_LEVEL; 0 uses the one of the cerver
 * (cerver_http_set_compression_level ())
 * @retval 0 the level was set
 * @retval 1 a NULL endpoint or a level out of that range, that is not set
 * @since 3.0b-13
 */
CERVER_EXPORT u8 cerver_http_endpoint_set_compression_level (
	CerverHttpEndpoint *endpoint, const int level
);

/**
 * @brief Sets the pool of threads that handles the requests of an endpoint (http/core/pool.h), with
 * CERVER_HANDLER_TYPE_EVENTS: its handler, its middlewares and its custom authentication run in the threads of
 * that pool.
 *
 * The pool is found when the cerver starts: a name that no pool of the cerver has is an error of the routes and
 * the cerver does not start.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] name the name of the pool, copied: "default" for the thpool of the cerver, "loop" for the event loop
 * that reads the request (#HTTP_POOL_LOOP_NAME: its handler must never wait); NULL for none, the endpoint takes the
 * one of its groups or the one of its cerver (cerver_http_set_handlers_pool ()). A name of more than
 * #HTTP_POOL_NAME_SIZE - 1 bytes is an error of the routes
 * @since 3.0b-5
 */
CERVER_EXPORT void cerver_http_endpoint_set_pool (
	CerverHttpEndpoint *endpoint, const char *name
);

/**
 * @brief Serves an endpoint only in one listener of its cerver (cerver_listener_add ()), over the one that its
 * groups set; by default an endpoint is served in every listener.
 *
 * In any other listener the endpoint does not exist. A request for it is answered, in this order: by another route
 * that the listener serves and that matches the path (a param or a wildcard behind it); with 204 to an OPTIONS and
 * with 405 to any other method when the listener serves another method of the same path, with an Allow header that
 * only has the methods that the listener serves (the 405, with cerver_http_set_method_not_allowed ()); and with the
 * 404 of cerver_http_set_not_found_handler () in any other case, never with the catch all handler and before the
 * authentication of the endpoint.
 *
 * The listener is resolved when the routes are compiled, that the cerver does when it starts: an id that no
 * listener of the cerver has then is an error of the routes and the cerver does not start.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] listener_id the id that cerver_listener_add () returned, or #CERVER_LISTENER_MAIN for the main address
 * of the cerver
 * @note There is only one tree of routes: the same method of a path can not have a handler in each listener.
 * @note An endpoint can not go back to every listener once one of its groups set a listener.
 * @note The health and the ready routes, the admin routes and the static paths are served in every listener.
 * @note With static paths, the file of a path is not served in a listener that does not serve the endpoint without
 * params of that path and of the method of the request (a GET, that also takes the HEAD requests without an endpoint
 * of their own), like a GET of "/report.json": it is answered as said above. An endpoint of another method does not
 * hide the file: with only a POST of "/report.json" in another listener, its GET is the file in every listener. A
 * param or a wildcard that the listener does not serve does not hide the files, and neither does a literal after a
 * param, like "/users/:id/report.json": the file is served, and without one a protected static path authenticates
 * first and it can answer 401.
 * @warning Add the listeners of the cerver (cerver_listener_add ()) before its routes are compiled:
 * the error of an id that did not exist in a call of cerver_http_routes_compile () is kept, like
 * every error of the routes, and the cerver does not start even if the listener is added after
 * it.
 * @warning Without memory for the params of a request, its path is not matched with the routes:
 * it is answered with the catch all handler, or with its file, also when its route is of another
 * listener.
 * @warning With HTTP_TRAILING_SLASH_REDIRECT, a path with a trailing slash of a route that has
 * another method that the listener serves is answered with 308, and the redirected request with
 * 404 or 405.
 * @since 3.0b-20
 */
CERVER_EXPORT void cerver_http_endpoint_set_listener (
	CerverHttpEndpoint *endpoint, const u32 listener_id
);

/**
 * @brief Sets the request timeout of the requests of an endpoint: the milliseconds to receive a complete request
 * (its headers and its body), and the most that a deferred response waits; a slower one is answered with 408.
 *
 * It applies once the request was matched with the endpoint, counted from the start of the request: until then
 * its headers have the request timeout of the cerver.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] request_timeout the milliseconds, 0 uses the one of the cerver
 * (cerver_http_set_request_timeout_milliseconds ())
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_request_timeout_milliseconds (
	CerverHttpEndpoint *endpoint, const unsigned int request_timeout
);

/**
 * @brief Sets the send timeout of the responses of an endpoint: the most milliseconds that all the sends of a
 * response take together, like cerver_http_set_send_timeout_milliseconds ().
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] send_timeout the milliseconds, 0 uses the one of the cerver (cerver_http_set_send_timeout_milliseconds ())
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_send_timeout_milliseconds (
	CerverHttpEndpoint *endpoint, const unsigned int send_timeout
);

/**
 * @brief Adds an origin that an endpoint accepts: the first one replaces the whitelist of the cerver
 * (cerver_http_add_origin_to_whitelist ()) for its CORS and for the Origin check of a WebSocket endpoint.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] origin the origin, like "https://cerver.ermiry.com", copied; a longer one than
 * #HTTP_ORIGIN_VALUE_SIZE - 1 bytes is truncated
 * @retval 0 the origin was added
 * @retval 1 a NULL argument, the endpoint already has #HTTP_ORIGINS_SIZE origins or no memory
 * @since 3.0b-14
 */
CERVER_EXPORT u8 cerver_http_endpoint_add_origin (
	CerverHttpEndpoint *endpoint, const char *origin
);

/**
 * @brief Sets the key that verifies the JWT of the bearer authentication of an endpoint, instead of the public key
 * of the cerver (cerver_http_auth_set_jwt_pub_key_filename ()).
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] key the key, created with cerver_jwt_key_create_pem (), cerver_jwt_key_create_jwk () or
 * cerver_jwt_key_create_secret () (jwt/key.h); the endpoint owns it from now on, also when the endpoint is NULL
 * (the key is released)
 * @note A token signed with another algorithm than the one of the key is rejected.
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_jwt_key (
	CerverHttpEndpoint *endpoint, CerverJwtKey *key
);

/**
 * @brief Sets the max size of the JWT of the bearer authentication of an endpoint.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] max_size the bytes of a token, 0 (or more than #CERVER_JWT_SIZE_MAX) for #CERVER_JWT_SIZE_MAX
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_jwt_max_size (
	CerverHttpEndpoint *endpoint, const size_t max_size
);

/**
 * @brief Sets whether the JWT of the bearer authentication of an endpoint needs its "exp".
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] require true to reject a token without it
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_jwt_require_expiration (
	CerverHttpEndpoint *endpoint, const bool require
);

/**
 * @brief Sets the leeway of the times ("exp", "nbf" and "iat") of the JWT of the bearer authentication of an
 * endpoint.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] leeway_seconds the seconds
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_jwt_leeway_seconds (
	CerverHttpEndpoint *endpoint, const unsigned int leeway_seconds
);

/**
 * @brief Sets the "iss" that the JWT of the bearer authentication of an endpoint needs.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] issuer the issuer, copied; NULL accepts any, also when its cerver or its groups ask for one
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_jwt_issuer (
	CerverHttpEndpoint *endpoint, const char *issuer
);

/**
 * @brief Sets the "sub" that the JWT of the bearer authentication of an endpoint needs.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] subject the subject, copied; NULL accepts any, also when its cerver or its groups ask for one
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_jwt_subject (
	CerverHttpEndpoint *endpoint, const char *subject
);

/**
 * @brief Sets the "aud" that the JWT of the bearer authentication of an endpoint needs.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] audience the audience, copied; NULL accepts any, also when its cerver or its groups ask for one
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_jwt_audience (
	CerverHttpEndpoint *endpoint, const char *audience
);

/**
 * @brief Sets the directory where the files of the multipart requests of an endpoint are saved, instead of the
 * one of the cerver (cerver_http_set_uploads_path ()).
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] uploads_path the directory, copied; NULL keeps the files of its requests in none: its parts must have
 * handlers (cerver_http_endpoint_set_part_handlers ())
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_uploads_path (
	CerverHttpEndpoint *endpoint, const char *uploads_path
);

/**
 * @brief Sets the method that names the directory of the uploads of each multipart request of an endpoint,
 * inside its uploads path, instead of the one of the cerver (cerver_http_set_uploads_dirname_generator ()).
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] dirname_generator the method, NULL saves the files in the uploads path itself
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_uploads_dirname_generator (
	CerverHttpEndpoint *endpoint, const CerverHttpHandler dirname_generator
);

/**
 * @brief Sets the method that names each file of the multipart requests of an endpoint, instead of the one of
 * the cerver (cerver_http_set_uploads_filename_generator ()).
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] filename_generator the method, NULL keeps the name that the client sent
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_endpoint_set_uploads_filename_generator (
	CerverHttpEndpoint *endpoint, const CerverHttpHandler filename_generator
);

/**
 * @brief Adds a before middleware to an endpoint, after the ones of its groups.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] middleware the middleware
 * @retval 0 the middleware was added
 * @retval 1 a NULL argument or it could not be added
 */
CERVER_EXPORT u8 cerver_http_endpoint_add_before (
	CerverHttpEndpoint *endpoint, const HttpBeforeMiddleware middleware
);

/**
 * @brief Adds an after middleware to an endpoint; the ones of the endpoint run before the ones of its groups.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] middleware the middleware
 * @retval 0 the middleware was added
 * @retval 1 a NULL argument or it could not be added
 */
CERVER_EXPORT u8 cerver_http_endpoint_add_after (
	CerverHttpEndpoint *endpoint, const HttpAfterMiddleware middleware
);

/** @} */

/**
 * @defgroup http_routes_web_socket WebSocket endpoints
 * @ingroup http_routes
 * @brief The settings of the WebSocket connections of an endpoint.
 * @{
 */

/**
 * @brief Makes a GET endpoint take WebSocket connections (RFC 6455) with the methods of the handlers.
 *
 * A request without an upgrade goes to its handler, or it is answered with 426 when it has none.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] handlers the handlers, copied; NULL changes nothing
 */
CERVER_EXPORT void cerver_http_endpoint_set_web_socket (
	CerverHttpEndpoint *endpoint, const CerverHttpWebSocketHandlers *handlers
);

/**
 * @brief Sets the most bytes of a message (and of each frame); a larger one closes the connection with 1009.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] max_message the bytes, 0 for #CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_MESSAGE (the default)
 */
CERVER_EXPORT void cerver_http_endpoint_set_web_socket_max_message (
	CerverHttpEndpoint *endpoint, const size_t max_message
);

/**
 * @brief Sets the subprotocols of an endpoint, in the order of preference of the server.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] protocols the subprotocols, copied
 * @param[in] n_protocols the number of subprotocols
 * @retval 0 the subprotocols were set
 * @retval 1 a NULL endpoint or they could not be set (see cerver_http_web_socket_settings_set_protocols ())
 */
CERVER_EXPORT u8 cerver_http_endpoint_set_web_socket_protocols (
	CerverHttpEndpoint *endpoint, const char * const *protocols, const unsigned int n_protocols
);

/**
 * @brief Enables or disables permessage-deflate (RFC 7692) with the default options.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] compression true to enable it
 */
CERVER_EXPORT void cerver_http_endpoint_set_web_socket_compression (
	CerverHttpEndpoint *endpoint, const bool compression
);

/**
 * @brief Sets the options of permessage-deflate of an endpoint.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] options the options, copied
 */
CERVER_EXPORT void cerver_http_endpoint_set_web_socket_compression_options (
	CerverHttpEndpoint *endpoint, const CerverHttpWebSocketDeflateOptions *options
);

/**
 * @brief Sets whether the Origin of the upgrade must be in the origins whitelist; 403 if it is not.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] origin_check true to check it
 */
CERVER_EXPORT void cerver_http_endpoint_set_web_socket_origin_check (
	CerverHttpEndpoint *endpoint, const bool origin_check
);

/**
 * @brief Sets the milliseconds without receiving anything before a ping, and the ones to wait for its pong.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] ping_interval the milliseconds before a ping, 0 disables them
 * @param[in] pong_timeout the milliseconds to wait for the pong
 */
CERVER_EXPORT void cerver_http_endpoint_set_web_socket_ping_milliseconds (
	CerverHttpEndpoint *endpoint, const unsigned int ping_interval, const unsigned int pong_timeout
);

/**
 * @brief Sets the milliseconds that the closing handshake waits for the peer.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] close_timeout the milliseconds
 */
CERVER_EXPORT void cerver_http_endpoint_set_web_socket_close_timeout_milliseconds (
	CerverHttpEndpoint *endpoint, const unsigned int close_timeout
);

/**
 * @brief Sets the milliseconds of each send of a WebSocket connection.
 *
 * @param[in,out] endpoint the endpoint
 * @param[in] send_timeout the milliseconds, 0 uses the send timeout of the HTTP cerver
 */
CERVER_EXPORT void cerver_http_endpoint_set_web_socket_send_timeout_milliseconds (
	CerverHttpEndpoint *endpoint, const unsigned int send_timeout
);

/** @} */

/**
 * @defgroup http_routes_group Groups
 * @ingroup http_routes
 * @brief A prefix with the settings that its endpoints and subgroups inherit.
 *
 * A registration error (an invalid path or method, a missing handler) returns NULL and is kept in the tree: the
 * cerver does not start. The setters ignore a NULL group.
 * @{
 */

/**
 * @brief Creates a top level group in an HTTP cerver.
 *
 * @param[in,out] http_cerver the HTTP cerver, it owns the group
 * @param[in] prefix the prefix, "" or "/" (or NULL) for the root
 * @return the group, NULL for a NULL cerver or on error (the error is kept in the tree and the cerver does not
 * start)
 */
CERVER_EXPORT CerverHttpGroup *cerver_http_group_create (
	CerverHttp *http_cerver, const char *prefix
);

/**
 * @brief Creates a group inside another one.
 *
 * @param[in,out] parent the parent group, it owns the new one
 * @param[in] prefix the prefix, relative to the one of the parent
 * @return the group, NULL for a NULL parent or on error (the error is kept in the tree and the cerver does not
 * start)
 */
CERVER_EXPORT CerverHttpGroup *cerver_http_group_subgroup_add (
	CerverHttpGroup *parent, const char *prefix
);

/**
 * @brief Returns the complete prefix of a group.
 *
 * @param[in] group the group
 * @return the prefix, NULL for a NULL group
 */
CERVER_EXPORT const String *cerver_http_group_get_prefix (
	const CerverHttpGroup *group
);

/**
 * @brief Adds an endpoint to a group.
 *
 * ":name" is a param, ":name<validator>" a param with a validator, and "*name" (only in the last segment) matches
 * the rest of the path.
 *
 * @param[in,out] group the group, it owns the endpoint
 * @param[in] method the request method
 * @param[in] path the path, relative to the prefix of the group
 * @param[in] handler the handler, required
 * @return the endpoint, NULL for a NULL group or on error (the error is kept in the tree and the cerver does not
 * start)
 */
CERVER_EXPORT CerverHttpEndpoint *cerver_http_group_route_add (
	CerverHttpGroup *group,
	const CerverHttpMethod method, const char *path, const HttpHandler handler
);

/**
 * @brief Adds the endpoint of a method in the path of the group itself, like GET /api/users.
 *
 * @param[in,out] group the group, it owns the endpoint
 * @param[in] method the request method
 * @param[in] handler the handler, required
 * @return the endpoint, NULL for a NULL group or on error (the error is kept in the tree and the cerver does not
 * start)
 */
CERVER_EXPORT CerverHttpEndpoint *cerver_http_group_root_add (
	CerverHttpGroup *group,
	const CerverHttpMethod method, const HttpHandler handler
);

/**
 * @brief Adds a GET endpoint to a group, like cerver_http_group_route_add ().
 *
 * @param[in,out] group the group
 * @param[in] path the path, relative to the prefix of the group
 * @param[in] handler the handler
 * @return the endpoint, NULL on error
 */
CERVER_EXPORT CerverHttpEndpoint *cerver_http_group_get (
	CerverHttpGroup *group, const char *path, const HttpHandler handler
);

/**
 * @brief Adds a POST endpoint to a group, like cerver_http_group_route_add ().
 *
 * @param[in,out] group the group
 * @param[in] path the path, relative to the prefix of the group
 * @param[in] handler the handler
 * @return the endpoint, NULL on error
 */
CERVER_EXPORT CerverHttpEndpoint *cerver_http_group_post (
	CerverHttpGroup *group, const char *path, const HttpHandler handler
);

/**
 * @brief Adds a PUT endpoint to a group, like cerver_http_group_route_add ().
 *
 * @param[in,out] group the group
 * @param[in] path the path, relative to the prefix of the group
 * @param[in] handler the handler
 * @return the endpoint, NULL on error
 */
CERVER_EXPORT CerverHttpEndpoint *cerver_http_group_put (
	CerverHttpGroup *group, const char *path, const HttpHandler handler
);

/**
 * @brief Adds a PATCH endpoint to a group, like cerver_http_group_route_add ().
 *
 * @param[in,out] group the group
 * @param[in] path the path, relative to the prefix of the group
 * @param[in] handler the handler
 * @return the endpoint, NULL on error
 */
CERVER_EXPORT CerverHttpEndpoint *cerver_http_group_patch (
	CerverHttpGroup *group, const char *path, const HttpHandler handler
);

/**
 * @brief Adds a DELETE endpoint to a group, like cerver_http_group_route_add ().
 *
 * @param[in,out] group the group
 * @param[in] path the path, relative to the prefix of the group
 * @param[in] handler the handler
 * @return the endpoint, NULL on error
 */
CERVER_EXPORT CerverHttpEndpoint *cerver_http_group_delete_route (
	CerverHttpGroup *group, const char *path, const HttpHandler handler
);

/**
 * @brief Sets the modifier that the endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] modifier the modifier
 */
CERVER_EXPORT void cerver_http_group_set_modifier (
	CerverHttpGroup *group, const CerverHttpRouteModifier modifier
);

/**
 * @brief Sets the authentication type that the endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] auth_type the authentication type
 */
CERVER_EXPORT void cerver_http_group_set_auth (
	CerverHttpGroup *group, const CerverHttpRouteAuthType auth_type
);

/**
 * @brief Sets the methods that decode and release the data of the JWT, inherited by the endpoints of a group.
 *
 * @param[in,out] group the group
 * @param[in] decode_data the method that decodes the data, from the claims of the token
 * @param[in] delete_decoded_data the method that releases it, NULL so it is not freed
 * @warning With CERVER_HANDLER_TYPE_EVENTS decode_data runs in an I/O thread, that reads no other connection
 * until it returns: it must not wait.
 * @since 3.0b-7 decode_data is a CerverHttpDecodeData: it takes the claims as a value of the JSON of cerver.
 */
CERVER_EXPORT void cerver_http_group_set_decode_data (
	CerverHttpGroup *group,
	CerverHttpDecodeData decode_data, void (*delete_decoded_data)(void *)
);

/**
 * @brief Decodes the data of the JWT into a json string (released with free ()) in the endpoints of a group.
 *
 * @param[in,out] group the group
 */
CERVER_EXPORT void cerver_http_group_set_decode_data_into_json (
	CerverHttpGroup *group
);

/**
 * @brief Sets the authentication handler that the endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] authentication_handler the handler, it returns 0 on success and 1 on error
 */
CERVER_EXPORT void cerver_http_group_set_authentication_handler (
	CerverHttpGroup *group, const HttpAuthenticationHandler authentication_handler
);

/**
 * @brief Sets whether the authentication of the endpoints of a group needs the body of the request.
 *
 * @param[in,out] group the group
 * @param[in] authentication_with_body true to authenticate after the body was received
 */
CERVER_EXPORT void cerver_http_group_set_authentication_with_body (
	CerverHttpGroup *group, const bool authentication_with_body
);

/**
 * @brief Sets the custom data that the endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] custom_data the custom data, the group owns it
 * @param[in] delete_custom_data releases it when the group is deleted, NULL to keep it
 * @note A different custom data releases the one that the group had with its delete; the same one is kept.
 */
CERVER_EXPORT void cerver_http_group_set_custom_data (
	CerverHttpGroup *group, void *custom_data, void (*delete_custom_data)(void *)
);

/**
 * @brief Sets the max body size that the endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] max_body_size the size in bytes, 0 uses the one of the cerver
 */
CERVER_EXPORT void cerver_http_group_set_max_body_size (
	CerverHttpGroup *group, const size_t max_body_size
);

/**
 * @brief Sets the max size of each file that the endpoints of a group inherit, like
 * cerver_http_endpoint_set_max_file_size ().
 *
 * @param[in,out] group the group
 * @param[in] max_file_size the size in bytes, 0 uses the one of the cerver
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_group_set_max_file_size (
	CerverHttpGroup *group, const size_t max_file_size
);

/**
 * @brief Sets the max parts of a multipart request that the endpoints of a group inherit, like
 * cerver_http_endpoint_set_max_multipart_parts ().
 *
 * @param[in,out] group the group
 * @param[in] max_multipart_parts the parts, 0 uses the ones of the cerver
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_group_set_max_multipart_parts (
	CerverHttpGroup *group, const unsigned int max_multipart_parts
);

/**
 * @brief Sets the methods that take the parts of the multipart requests that the endpoints of a group inherit,
 * like cerver_http_endpoint_set_part_handlers ().
 *
 * @param[in,out] group the group
 * @param[in] handlers the methods, they are copied; NULL for cerver to take the parts
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_group_set_part_handlers (
	CerverHttpGroup *group, const CerverHttpPartHandlers *handlers
);

/**
 * @brief Sets the CORS that the endpoints of a group inherit, like cerver_http_endpoint_set_cors ().
 *
 * @param[in,out] group the group
 * @param[in] cors true to enable it
 */
CERVER_EXPORT void cerver_http_group_set_cors (
	CerverHttpGroup *group, const bool cors
);

/**
 * @brief Sets the entity tags that the endpoints of a group inherit, like cerver_http_endpoint_set_etag ().
 *
 * @param[in,out] group the group
 * @param[in] etag true to enable them
 */
CERVER_EXPORT void cerver_http_group_set_etag (
	CerverHttpGroup *group, const bool etag
);

/**
 * @brief Sets the compression that the endpoints of a group inherit, like cerver_http_endpoint_set_compression ().
 *
 * @param[in,out] group the group
 * @param[in] compression true to enable it
 */
CERVER_EXPORT void cerver_http_group_set_compression (
	CerverHttpGroup *group, const bool compression
);

/**
 * @brief Sets the smallest body that is compressed that the endpoints of a group inherit, like
 * cerver_http_endpoint_set_compression_min_size ().
 *
 * @param[in,out] group the group
 * @param[in] min_size the size in bytes, 0 uses the one of the cerver
 * @since 3.0b-13
 */
CERVER_EXPORT void cerver_http_group_set_compression_min_size (
	CerverHttpGroup *group, const size_t min_size
);

/**
 * @brief Sets the level of the compression that the endpoints of a group inherit, like
 * cerver_http_endpoint_set_compression_level ().
 *
 * @param[in,out] group the group
 * @param[in] level from #HTTP_COMPRESSION_MIN_LEVEL to #HTTP_COMPRESSION_MAX_LEVEL; 0 uses the one of the cerver
 * @retval 0 the level was set
 * @retval 1 a NULL group or a level out of that range, that is not set
 * @since 3.0b-13
 */
CERVER_EXPORT u8 cerver_http_group_set_compression_level (
	CerverHttpGroup *group, const int level
);

/**
 * @brief Sets the pool of threads that the endpoints of a group inherit, like cerver_http_endpoint_set_pool ().
 *
 * @param[in,out] group the group
 * @param[in] name the name of the pool, copied: "default" for the thpool of the cerver, "loop" for the event loop
 * that reads each request (#HTTP_POOL_LOOP_NAME); NULL for none
 * @since 3.0b-5
 */
CERVER_EXPORT void cerver_http_group_set_pool (
	CerverHttpGroup *group, const char *name
);

/**
 * @brief Serves the endpoints of a group and of its subgroups only in one listener of its cerver, like
 * cerver_http_endpoint_set_listener (); by default they are served in every listener.
 *
 * The nearest one that set a listener counts: the endpoint, then its group, then each parent group. The listener
 * is resolved when the routes are compiled, that the cerver does when it starts: an id that no listener of the
 * cerver has then is an error of the routes and the cerver does not start, also in a group without endpoints and in
 * one whose endpoints all set their own.
 *
 * @param[in,out] group the group
 * @param[in] listener_id the id that cerver_listener_add () returned, or #CERVER_LISTENER_MAIN for the main address
 * of the cerver
 * @note A param or a wildcard that a listener does not serve does not hide the files of the static paths there,
 * see cerver_http_endpoint_set_listener ().
 * @warning Add the listeners of the cerver before its routes are compiled, see
 * cerver_http_endpoint_set_listener ().
 * @since 3.0b-20
 */
CERVER_EXPORT void cerver_http_group_set_listener (
	CerverHttpGroup *group, const u32 listener_id
);

/**
 * @brief Sets the request timeout that the endpoints of a group inherit, like
 * cerver_http_endpoint_set_request_timeout_milliseconds ().
 *
 * @param[in,out] group the group
 * @param[in] request_timeout the milliseconds, 0 uses the one of the cerver
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_request_timeout_milliseconds (
	CerverHttpGroup *group, const unsigned int request_timeout
);

/**
 * @brief Sets the send timeout that the endpoints of a group inherit, like
 * cerver_http_endpoint_set_send_timeout_milliseconds ().
 *
 * @param[in,out] group the group
 * @param[in] send_timeout the milliseconds, 0 uses the one of the cerver
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_send_timeout_milliseconds (
	CerverHttpGroup *group, const unsigned int send_timeout
);

/**
 * @brief Adds an origin that the endpoints of a group accept, like cerver_http_endpoint_add_origin (): the origins
 * of an endpoint or of an inner group replace these ones.
 *
 * @param[in,out] group the group
 * @param[in] origin the origin, copied
 * @retval 0 the origin was added
 * @retval 1 a NULL argument, the group already has #HTTP_ORIGINS_SIZE origins or no memory
 * @since 3.0b-14
 */
CERVER_EXPORT u8 cerver_http_group_add_origin (
	CerverHttpGroup *group, const char *origin
);

/**
 * @brief Sets the key that verifies the JWT of the endpoints of a group, like cerver_http_endpoint_set_jwt_key ().
 *
 * @param[in,out] group the group
 * @param[in] key the key, the group owns it from now on, also when the group is NULL (the key is released)
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_jwt_key (
	CerverHttpGroup *group, CerverJwtKey *key
);

/**
 * @brief Sets the max size of the JWT that the endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] max_size the bytes of a token, 0 (or more than #CERVER_JWT_SIZE_MAX) for #CERVER_JWT_SIZE_MAX
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_jwt_max_size (
	CerverHttpGroup *group, const size_t max_size
);

/**
 * @brief Sets whether the JWT of the endpoints of a group needs its "exp".
 *
 * @param[in,out] group the group
 * @param[in] require true to reject a token without it
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_jwt_require_expiration (
	CerverHttpGroup *group, const bool require
);

/**
 * @brief Sets the leeway of the times of the JWT that the endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] leeway_seconds the seconds
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_jwt_leeway_seconds (
	CerverHttpGroup *group, const unsigned int leeway_seconds
);

/**
 * @brief Sets the "iss" that the JWT of the endpoints of a group needs.
 *
 * @param[in,out] group the group
 * @param[in] issuer the issuer, copied; NULL accepts any
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_jwt_issuer (
	CerverHttpGroup *group, const char *issuer
);

/**
 * @brief Sets the "sub" that the JWT of the endpoints of a group needs.
 *
 * @param[in,out] group the group
 * @param[in] subject the subject, copied; NULL accepts any
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_jwt_subject (
	CerverHttpGroup *group, const char *subject
);

/**
 * @brief Sets the "aud" that the JWT of the endpoints of a group needs.
 *
 * @param[in,out] group the group
 * @param[in] audience the audience, copied; NULL accepts any
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_jwt_audience (
	CerverHttpGroup *group, const char *audience
);

/**
 * @brief Sets the directory of the uploads that the endpoints of a group inherit, like
 * cerver_http_endpoint_set_uploads_path ().
 *
 * @param[in,out] group the group
 * @param[in] uploads_path the directory, copied
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_uploads_path (
	CerverHttpGroup *group, const char *uploads_path
);

/**
 * @brief Sets the method that names the directory of the uploads of a request that the endpoints of a group
 * inherit, like cerver_http_endpoint_set_uploads_dirname_generator ().
 *
 * @param[in,out] group the group
 * @param[in] dirname_generator the method, NULL for none
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_uploads_dirname_generator (
	CerverHttpGroup *group, const CerverHttpHandler dirname_generator
);

/**
 * @brief Sets the method that names each uploaded file that the endpoints of a group inherit, like
 * cerver_http_endpoint_set_uploads_filename_generator ().
 *
 * @param[in,out] group the group
 * @param[in] filename_generator the method, NULL keeps the name that the client sent
 * @since 3.0b-14
 */
CERVER_EXPORT void cerver_http_group_set_uploads_filename_generator (
	CerverHttpGroup *group, const CerverHttpHandler filename_generator
);

/**
 * @brief Adds a before middleware to a group; the ones of the outer groups run first.
 *
 * @param[in,out] group the group
 * @param[in] middleware the middleware
 * @retval 0 the middleware was added
 * @retval 1 a NULL argument or it could not be added
 */
CERVER_EXPORT u8 cerver_http_group_add_before (
	CerverHttpGroup *group, const HttpBeforeMiddleware middleware
);

/**
 * @brief Adds an after middleware to a group; the after middlewares run in the opposite order of the before ones.
 *
 * @param[in,out] group the group
 * @param[in] middleware the middleware
 * @retval 0 the middleware was added
 * @retval 1 a NULL argument or it could not be added
 */
CERVER_EXPORT u8 cerver_http_group_add_after (
	CerverHttpGroup *group, const HttpAfterMiddleware middleware
);

/**
 * @brief Adds a WebSocket endpoint (GET) to a group, without a handler for the requests without an upgrade.
 *
 * @param[in,out] group the group
 * @param[in] path the path, relative to the prefix of the group
 * @param[in] handlers the handlers, copied; NULL inherits the ones of its groups
 * @return the endpoint, NULL for a NULL group or on error (the error is kept in the tree and the cerver does not
 * start)
 */
CERVER_EXPORT CerverHttpEndpoint *cerver_http_group_web_socket_add (
	CerverHttpGroup *group, const char *path, const CerverHttpWebSocketHandlers *handlers
);

/**
 * @brief Sets the WebSocket handlers that the WebSocket endpoints of a group inherit; the other endpoints of the
 * group are not changed.
 *
 * @param[in,out] group the group
 * @param[in] handlers the handlers, copied; NULL changes nothing
 */
CERVER_EXPORT void cerver_http_group_set_web_socket (
	CerverHttpGroup *group, const CerverHttpWebSocketHandlers *handlers
);

/**
 * @brief Sets the max message that the WebSocket endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] max_message the bytes, 0 for #CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_MESSAGE
 */
CERVER_EXPORT void cerver_http_group_set_web_socket_max_message (
	CerverHttpGroup *group, const size_t max_message
);

/**
 * @brief Sets the subprotocols that the WebSocket endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] protocols the subprotocols, copied
 * @param[in] n_protocols the number of subprotocols
 * @retval 0 the subprotocols were set
 * @retval 1 a NULL group or they could not be set
 */
CERVER_EXPORT u8 cerver_http_group_set_web_socket_protocols (
	CerverHttpGroup *group, const char * const *protocols, const unsigned int n_protocols
);

/**
 * @brief Enables or disables permessage-deflate with the default options in the WebSocket endpoints of a group.
 *
 * @param[in,out] group the group
 * @param[in] compression true to enable it
 */
CERVER_EXPORT void cerver_http_group_set_web_socket_compression (
	CerverHttpGroup *group, const bool compression
);

/**
 * @brief Sets the options of permessage-deflate that the WebSocket endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] options the options, copied
 */
CERVER_EXPORT void cerver_http_group_set_web_socket_compression_options (
	CerverHttpGroup *group, const CerverHttpWebSocketDeflateOptions *options
);

/**
 * @brief Sets the check of the Origin that the WebSocket endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] origin_check true to check it
 */
CERVER_EXPORT void cerver_http_group_set_web_socket_origin_check (
	CerverHttpGroup *group, const bool origin_check
);

/**
 * @brief Sets the pings that the WebSocket endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] ping_interval the milliseconds before a ping, 0 disables them
 * @param[in] pong_timeout the milliseconds to wait for the pong
 */
CERVER_EXPORT void cerver_http_group_set_web_socket_ping_milliseconds (
	CerverHttpGroup *group, const unsigned int ping_interval, const unsigned int pong_timeout
);

/**
 * @brief Sets the close timeout that the WebSocket endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] close_timeout the milliseconds
 */
CERVER_EXPORT void cerver_http_group_set_web_socket_close_timeout_milliseconds (
	CerverHttpGroup *group, const unsigned int close_timeout
);

/**
 * @brief Sets the send timeout that the WebSocket endpoints of a group inherit.
 *
 * @param[in,out] group the group
 * @param[in] send_timeout the milliseconds, 0 uses the send timeout of the HTTP cerver
 */
CERVER_EXPORT void cerver_http_group_set_web_socket_send_timeout_milliseconds (
	CerverHttpGroup *group, const unsigned int send_timeout
);

/** @} */

/**
 * @defgroup http_routes_tree Tree
 * @ingroup http_routes
 * @brief The routes tree: its nodes, how it is compiled and how a url is matched.
 * @{
 */

/**
 * @brief Checks the syntax of a path relative to a group.
 *
 * @param[in] path the path
 * @param[out] error where the reason is written when it is not valid
 * @param[in] error_size the size of error
 * @retval 0 the path is valid
 * @retval 1 it is not (a NULL path, a path that starts with "//", a segment that is not valid)
 * @since 3.0b-14 it replaces http_tree_path_validate ().
 */
CERVER_PUBLIC u8 cerver_http_tree_path_validate (
	const char *path, char *error, const size_t error_size
);

/**
 * @brief Prints the compiled routes tree.
 *
 * @param[in] tree the tree, nothing is printed before it is compiled
 * @since 3.0b-14 it replaces http_tree_print ().
 */
CERVER_PUBLIC void cerver_http_tree_print (const struct _HttpTree *tree);

/**
 * @brief Returns the number of endpoints in the compiled tree.
 *
 * @param[in] tree the tree
 * @return the number of endpoints, 0 for a NULL tree
 * @since 3.0b-14 it replaces http_tree_get_n_endpoints ().
 */
CERVER_PUBLIC size_t cerver_http_tree_get_n_endpoints (const struct _HttpTree *tree);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
