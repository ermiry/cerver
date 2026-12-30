/**
 * @file cerver/http/routes/internal.h
 * @internal
 * @brief The internals of the routes tree: the settings, the endpoints, the groups, the nodes and the tree, and the
 * methods that the parts of HTTP use to build the tree and to match a url with it.
 */

#ifndef _CERVER_HTTP_ROUTES_INTERNAL_H_
#define _CERVER_HTTP_ROUTES_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/routes/middleware.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/routes/validator.h"
#include "cerver/http/security/origin.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/settings.h"

#include "cerver/jwt/jwt.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;

struct _HttpGroup;
struct _HttpTree;

struct HttpPool;

/**
 * @defgroup http_routes_internal Routes internals
 * @ingroup http_routes
 * @brief The settings, the endpoints, the groups and the nodes of the routes tree, and how it is built and matched.
 * @{
 */

/** @brief The modifier was set. */
#define HTTP_ROUTE_SETTING_MODIFIER					(1 << 0)
/** @brief The authentication type was set. */
#define HTTP_ROUTE_SETTING_AUTH_TYPE				(1 << 1)
/** @brief The methods that decode the data of the JWT were set. */
#define HTTP_ROUTE_SETTING_DECODE_DATA				(1 << 2)
/** @brief The authentication handler was set. */
#define HTTP_ROUTE_SETTING_AUTHENTICATION_HANDLER	(1 << 3)
/** @brief The authentication with the body was set. */
#define HTTP_ROUTE_SETTING_AUTHENTICATION_WITH_BODY	(1 << 4)
/** @brief The custom data was set. */
#define HTTP_ROUTE_SETTING_CUSTOM_DATA				(1 << 5)
/** @brief The max body size was set. */
#define HTTP_ROUTE_SETTING_MAX_BODY_SIZE			(1 << 6)
/** @brief The CORS was set. */
#define HTTP_ROUTE_SETTING_CORS						(1 << 7)
/** @brief The entity tags were set. */
#define HTTP_ROUTE_SETTING_ETAG						(1 << 8)
/** @brief The compression was set. */
#define HTTP_ROUTE_SETTING_COMPRESSION				(1 << 9)
/**
 * @brief The pool of threads was set.
 *
 * @since 3.0b-5
 */
#define HTTP_ROUTE_SETTING_POOL						(1 << 10)
/**
 * @brief The max size of an uploaded file was set.
 *
 * @since 3.0b-13
 */
#define HTTP_ROUTE_SETTING_MAX_FILE_SIZE			(1 << 11)
/**
 * @brief The max parts of a multipart body were set.
 *
 * @since 3.0b-13
 */
#define HTTP_ROUTE_SETTING_MAX_MULTIPART_PARTS		(1 << 12)
/**
 * @brief The smallest body that is compressed was set.
 *
 * @since 3.0b-13
 */
#define HTTP_ROUTE_SETTING_COMPRESSION_MIN_SIZE		(1 << 13)
/**
 * @brief The level of the compression was set.
 *
 * @since 3.0b-13
 */
#define HTTP_ROUTE_SETTING_COMPRESSION_LEVEL		(1 << 14)
/**
 * @brief The methods that take the parts of a multipart body were set.
 *
 * @since 3.0b-13
 */
#define HTTP_ROUTE_SETTING_PART_HANDLERS			(1 << 15)
/**
 * @brief The request timeout was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_SETTING_REQUEST_TIMEOUT			(1 << 16)
/**
 * @brief The send timeout was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_SETTING_SEND_TIMEOUT				(1 << 17)
/**
 * @brief The origins of the CORS were set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_SETTING_ORIGINS					(1 << 18)
/**
 * @brief The directory of the uploads was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_SETTING_UPLOADS_PATH				(1 << 19)
/**
 * @brief The method that names the directory of the uploads of a request was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_SETTING_UPLOADS_DIRNAME_GENERATOR	(1 << 20)
/**
 * @brief The method that names each uploaded file was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_SETTING_UPLOADS_FILENAME_GENERATOR	(1 << 21)
/**
 * @brief The listener was set.
 *
 * @since 3.0b-20
 */
#define HTTP_ROUTE_SETTING_LISTENER					(1 << 22)
/**
 * @brief What is asked of the certificate of the client was set.
 *
 * @since 3.0b-24
 */
#define HTTP_ROUTE_SETTING_CLIENT_CERTIFICATE		(1 << 23)
/**
 * @brief The priority of the responses was set.
 *
 * @since 3.0b-25
 */
#define HTTP_ROUTE_SETTING_PRIORITY					(1 << 24)
/**
 * @brief The limiter was set.
 *
 * @since 3.0b-31
 */
#define HTTP_ROUTE_SETTING_LIMITER					(1 << 25)

/**
 * @brief #HttpRouteSettings::body_streaming was set.
 *
 * @since 3.0b-36
 */
#define HTTP_ROUTE_SETTING_BODY_STREAMING			(1 << 26)

/**
 * @brief #HttpRouteSettings::compression_zstd was set.
 *
 * @since 3.0b-37
 */
#define HTTP_ROUTE_SETTING_COMPRESSION_ZSTD			(1 << 27)

/**
 * @brief The public key of the JWT was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_JWT_KEY							(1 << 0)
/**
 * @brief The max size of a token was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_JWT_MAX_SIZE						(1 << 1)
/**
 * @brief Whether a token needs its "exp" was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_JWT_REQUIRE_EXPIRATION			(1 << 2)
/**
 * @brief The leeway of the times of a token was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_JWT_LEEWAY						(1 << 3)
/**
 * @brief The "iss" that a token needs was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_JWT_ISSUER						(1 << 4)
/**
 * @brief The "sub" that a token needs was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_JWT_SUBJECT						(1 << 5)
/**
 * @brief The "aud" that a token needs was set.
 *
 * @since 3.0b-14
 */
#define HTTP_ROUTE_JWT_AUDIENCE						(1 << 6)

/**
 * @brief How a group or an endpoint verifies the JWT of its bearer authentication; each value is inherited on its
 * own, and what nobody set is the one of the cerver.
 *
 * @since 3.0b-14
 */
typedef struct HttpRouteJwt {

	/** @brief The HTTP_ROUTE_JWT_* flags of the values that were set. */
	unsigned int set;

	/** @brief The public key that verifies the tokens, owned by the settings that set it. */
	CerverJwtKey *key;

	/** @brief The max size of a token, in bytes. */
	size_t max_size;

	/** @brief A token without its "exp" is rejected. */
	bool require_expiration;

	/** @brief The seconds of leeway of "exp", "nbf" and "iat". */
	unsigned int leeway_seconds;

	/** @brief The "iss" that a token needs, NULL for any; owned by the settings that set it. */
	String *issuer;
	/** @brief The "sub" that a token needs, NULL for any; owned by the settings that set it. */
	String *subject;
	/** @brief The "aud" that a token needs, NULL for any; owned by the settings that set it. */
	String *audience;

} HttpRouteJwt;

/**
 * @brief The origins that a group or an endpoint accepts instead of the ones of its cerver.
 *
 * @since 3.0b-14
 */
typedef struct HttpRouteOrigins {

	/** @brief The origins of #origins. */
	u8 n_origins;
	/** @brief The origins, in the order that they were added. */
	HttpOrigin origins[HTTP_ORIGINS_SIZE];

} HttpRouteOrigins;

/**
 * @brief The settings of a group or an endpoint.
 */
struct _HttpRouteSettings {

	/** @brief The HTTP_ROUTE_SETTING_* flags of the settings that were set. */
	unsigned int set;

	/** @brief The modifier. */
	CerverHttpRouteModifier modifier;

	/** @brief The authentication type. */
	CerverHttpRouteAuthType auth_type;

	/** @brief Decodes the data of the JWT of a bearer authentication, from its claims. */
	CerverHttpDecodeData decode_data;
	/** @brief Releases the decoded data, NULL to keep it. */
	void (*delete_decoded_data)(void *);

	/** @brief The authentication handler of HTTP_ROUTE_AUTH_TYPE_CUSTOM. */
	HttpAuthenticationHandler authentication_handler;

	/** @brief The authentication handler needs the body of the request. */
	bool authentication_with_body;

	/** @brief The custom data, owned by the group or the endpoint that set it; the ones that inherit it only keep a reference. */
	void *custom_data;
	/** @brief Releases the custom data, NULL to keep it. */
	void (*delete_custom_data)(void *);

	/** @brief The max body size of a request, 0 uses the one of the cerver. */
	size_t max_body_size;

	/**
	 * @brief The handler takes the body of the request by pieces (cerver/http/requests/body.h).
	 *
	 * @since 3.0b-36
	 */
	bool body_streaming;

	/**
	 * @brief The max size of each file of a multipart request, 0 uses the one of the cerver.
	 *
	 * @since 3.0b-13
	 */
	size_t max_file_size;
	/**
	 * @brief The max parts of a multipart request, 0 uses the ones of the cerver.
	 *
	 * @since 3.0b-13
	 */
	unsigned int max_multipart_parts;
	/**
	 * @brief The methods that take the parts of a multipart body while it arrives; all NULL when cerver takes
	 * them: it saves the files and keeps the values.
	 *
	 * @since 3.0b-13
	 */
	CerverHttpPartHandlers part_handlers;

	/**
	 * @brief Answers the CORS preflight requests (OPTIONS) with the origins whitelist, and adds the
	 * Access-Control-Allow-Origin of a whitelisted origin to every response.
	 */
	bool cors;

	/**
	 * @brief The GET and HEAD responses with 200 have the entity tag of their body, and they are answered with 304
	 * when the If-None-Match of the request matches it.
	 */
	bool etag;

	/** @brief The responses are compressed with gzip when the request accepts it. */
	bool compression;
	/**
	 * @brief The smallest body, in bytes, that is compressed; 0 uses the one of the cerver.
	 *
	 * @since 3.0b-13
	 */
	size_t compression_min_size;
	/**
	 * @brief The level of the compression, 0 uses the one of the cerver.
	 *
	 * @since 3.0b-13
	 */
	int compression_level;

	/**
	 * @brief The responses that are compressed can use Zstandard; the one of the cerver when it was not set.
	 *
	 * @since 3.0b-37
	 */
	bool compression_zstd;

	/**
	 * @brief The milliseconds that a request has, from its first byte to the end of its response; 0 uses the
	 * request timeout of the cerver.
	 *
	 * @since 3.0b-14
	 */
	u64 request_timeout;
	/**
	 * @brief The milliseconds that a response has to be sent; 0 uses the send timeout of the cerver.
	 *
	 * @since 3.0b-14
	 */
	u64 send_timeout;
	/**
	 * @brief The priority of the responses in a connection of HTTP/2, only when it was set.
	 *
	 * @since 3.0b-25
	 */
	Http2Priority priority;

	/**
	 * @brief The origins of the CORS and of the Origin check of WebSocket, instead of the whitelist of the cerver;
	 * owned by the settings that set them.
	 *
	 * @since 3.0b-14
	 */
	HttpRouteOrigins *origins;

	/**
	 * @brief How the JWT of a bearer authentication is verified.
	 *
	 * @since 3.0b-14
	 */
	HttpRouteJwt jwt;

	/**
	 * @brief The directory of the uploads, instead of the one of the cerver; owned by the settings that set it.
	 *
	 * @since 3.0b-14
	 */
	String *uploads_path;
	/**
	 * @brief Names the directory of the uploads of a request, NULL for none.
	 *
	 * @since 3.0b-14
	 */
	CerverHttpHandler uploads_dirname_generator;
	/**
	 * @brief Names each uploaded file, NULL keeps the name that the client sent.
	 *
	 * @since 3.0b-14
	 */
	CerverHttpHandler uploads_filename_generator;

	/**
	 * @brief The name of the pool of threads that handles the requests (http/core/pool.h).
	 *
	 * @since 3.0b-5
	 */
	char pool_name[HTTP_POOL_NAME_SIZE];
	/**
	 * @brief The pool with that name, found when the cerver starts; NULL without a name: the default pool, the
	 * thpool of the cerver.
	 *
	 * @since 3.0b-5
	 */
	struct HttpPool *pool;

	/**
	 * @brief The only listener of the cerver that serves the routes; every listener serves them when it was not set.
	 *
	 * @since 3.0b-20
	 */
	u32 listener;

	/**
	 * @brief What is asked of the certificate of the client.
	 *
	 * @since 3.0b-24
	 */
	CerverHttpClientCertificate client_certificate;

	/**
	 * @brief The limiter of the requests, NULL without one.
	 *
	 * @since 3.0b-31
	 */
	struct CerverHttpLimiter *limiter;
	/**
	 * @brief The requests have no limits, not even the one of the cerver: the admin routes.
	 *
	 * @since 3.0b-31
	 */
	bool limiter_exempt;

	/** @brief The middlewares. */
	HttpMiddlewares middlewares;

	/** @brief The settings of the connections of a WebSocket endpoint (HTTP_ROUTE_MODIFIER_WEB_SOCKET), each one inherited on its own. */
	CerverHttpWebSocketSettings web_socket;

};

/** @brief The settings of a group or an endpoint, see struct _HttpRouteSettings. */
typedef struct _HttpRouteSettings HttpRouteSettings;

/**
 * @brief The handler of a method in a route path.
 */
struct _HttpEndpoint {

	/** @brief The complete path, like "/api/users/:id<objectid>". */
	String *path;

	/** @brief The request method. */
	CerverHttpMethod method;
	/** @brief The handler, NULL in a WebSocket endpoint without one. */
	HttpHandler handler;

	/** @brief The group of the endpoint. */
	struct _HttpGroup *group;

	/** @brief The settings of the endpoint itself. */
	HttpRouteSettings settings;

	/** @brief The settings with the inherited values, resolved when the cerver starts. */
	HttpRouteSettings resolved;

	/** @brief The number of params of the path. */
	unsigned int n_params;
	/** @brief The names of the params, NULL for a param without name. */
	char **params_names;

	/** @brief The stats of the requests. */
	HttpRouteStats *stats;
	/** @brief The stats of the uploaded files. */
	HttpRouteFileStats *file_stats;

	/**
	 * @brief The gateway that takes its requests, NULL for a handler of the application.
	 *
	 * @since 3.0b-43
	 */
	struct _CerverHttpGateway *gateway;

};

/** @brief The handler of a method in a route path, see struct _HttpEndpoint. */
typedef struct _HttpEndpoint HttpEndpoint;

/**
 * @brief Creates an endpoint with its complete path.
 *
 * @param[in] path the complete path, copied
 * @param[in] method the request method
 * @param[in] handler the handler
 * @return the new endpoint, NULL if it could not be allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpEndpoint *cerver_http_endpoint_create (
	const char *path, const CerverHttpMethod method, const HttpHandler handler
);

/**
 * @brief Releases an endpoint, its settings and the stats that it owns.
 *
 * @param[in] endpoint_ptr the endpoint, it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void cerver_http_endpoint_delete (void *endpoint_ptr);

/**
 * @brief Returns whether a listener of the cerver serves an endpoint, with its resolved settings.
 *
 * @param[in] endpoint the endpoint, it must not be NULL
 * @param[in] listener the id of the listener
 * @return true if neither the endpoint nor its groups set a listener, or if the one that they set is that one
 * @note For the internal methods of cerver.
 * @since 3.0b-20
 */
CERVER_PRIVATE bool cerver_http_endpoint_is_served (
	const HttpEndpoint *endpoint, const u32 listener
);

/**
 * @brief A prefix with the settings that its endpoints and subgroups inherit.
 */
struct _HttpGroup {

	/** @brief The complete prefix, like "/api/users", "/" for the root. */
	String *prefix;

	/** @brief The parent group, NULL for a top level one. */
	struct _HttpGroup *parent;
	/** @brief The tree of the group. */
	struct _HttpTree *tree;

	/** @brief The settings of the group. */
	HttpRouteSettings settings;

	/** @brief The subgroups, the group deletes them. */
	DoubleList *groups;
	/** @brief The endpoints, the group deletes them. */
	DoubleList *endpoints;

};

/** @brief A group of routes, see struct _HttpGroup. */
typedef struct _HttpGroup HttpGroup;

/**
 * @brief Releases a group, its subgroups, its endpoints and its settings.
 *
 * @param[in] group_ptr the group, it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void cerver_http_group_delete (void *group_ptr);

/**
 * @brief The type of a node of the routes tree.
 */
typedef enum HttpRouteNodeType {

	/** @brief Undefined. */
	HTTP_ROUTE_NODE_TYPE_NONE			= 0,
	/** @brief A segment with a fixed text. */
	HTTP_ROUTE_NODE_TYPE_STATIC			= 1,
	/** @brief A param segment, like `:id`. */
	HTTP_ROUTE_NODE_TYPE_PARAM			= 2,
	/** @brief A wildcard that matches the rest of the path, like `*path`. */
	HTTP_ROUTE_NODE_TYPE_WILDCARD		= 3,

	/** @brief The number of types, the first value that is not valid. */
	HTTP_ROUTE_NODE_TYPE_MAX			= 4

} HttpRouteNodeType;

/**
 * @brief What one listener of the cerver serves of a node of the routes tree.
 *
 * @since 3.0b-20
 */
typedef struct HttpRouteListener {

	/** @brief The listener serves an endpoint of the node. */
	bool served;

	/** @brief An endpoint that the listener serves answers CORS preflights. */
	bool cors;

	/** @brief The length of #allow. */
	size_t allow_len;
	/** @brief The methods that the listener serves, for the Allow header. */
	char allow[HTTP_TREE_ALLOW_SIZE];

} HttpRouteListener;

/**
 * @brief A segment of the routes tree.
 *
 * A segment of a url is matched with the static children first (a binary search), then with the params (the ones
 * with a validator first) and at last with the wildcard, so the order in which the routes were registered never
 * changes the result.
 */
struct _HttpRouteNode {

	/** @brief The type of the node. */
	HttpRouteNodeType type;

	/** @brief The text of a static segment, the name of the validator of a param (NULL without one). */
	String *segment;
	/** @brief The validator of a param, NULL without one. */
	const HttpParamValidator *validator;

	/** @brief The number of static children. */
	size_t n_statics;
	/** @brief The static children, sorted by their segment. */
	struct _HttpRouteNode **statics;

	/** @brief The number of param children. */
	size_t n_params;
	/** @brief The param children, the ones with a validator first. */
	struct _HttpRouteNode **params;

	/** @brief The wildcard child, NULL without one. */
	struct _HttpRouteNode *wildcard;

	/** @brief The number of endpoints of the node. */
	size_t n_endpoints;
	/** @brief The endpoint of each request method, NULL for the methods without one. */
	HttpEndpoint *endpoints[REQUEST_METHOD_SIZE];

	/** @brief The length of #allow. */
	size_t allow_len;
	/** @brief The methods that the path accepts, for the Allow header. */
	char allow[HTTP_TREE_ALLOW_SIZE];

	/** @brief An endpoint of the node answers CORS preflights. */
	bool cors;

	/**
	 * @brief An endpoint of the node is only served in one listener.
	 *
	 * @since 3.0b-20
	 */
	bool limited;
	/**
	 * @brief The number of #listeners.
	 *
	 * @since 3.0b-20
	 */
	u32 n_listeners;
	/**
	 * @brief What each listener serves of a #limited node, by its id; NULL in the others, that every listener
	 * serves complete.
	 *
	 * @since 3.0b-20
	 */
	HttpRouteListener *listeners;

};

/** @brief A segment of the routes tree, see struct _HttpRouteNode. */
typedef struct _HttpRouteNode HttpRouteNode;

/**
 * @brief The routes tree of an HTTP cerver.
 */
struct _HttpTree {

	/** @brief The HTTP cerver of the tree. */
	struct _HttpCerver *http_cerver;

	/** @brief The top level groups. */
	DoubleList *groups;

	/** @brief The custom param validators. */
	DoubleList *validators;

	/** @brief The root node, NULL until the tree is compiled. */
	HttpRouteNode *root;
	/** @brief The tree was compiled. */
	bool compiled;
	/** @brief The number of endpoints of the compiled tree. */
	size_t n_endpoints;

	/** @brief The most params of a route. */
	unsigned int max_params;
	/** @brief The trailing slash policy. */
	CerverHttpTrailingSlash trailing_slash;

	/** @brief A method without a handler is answered with 405 instead of the catch all handler. */
	bool method_not_allowed;
	/** @brief The handler of the 405 responses, NULL for the default one. */
	HttpHandler method_not_allowed_handler;

	/** @brief The middlewares of every endpoint. */
	HttpMiddlewares middlewares;

	/** @brief The registration errors; the cerver does not start if there is any. */
	size_t n_errors;
	/** @brief The first registration error, the one that is reported. */
	char error[HTTP_TREE_ERROR_SIZE];

};

/** @brief The routes tree of an HTTP cerver, see struct _HttpTree. */
typedef struct _HttpTree HttpTree;

/**
 * @brief Creates an empty routes tree with the default limits.
 *
 * @param[in] http_cerver the HTTP cerver
 * @return the new tree, NULL if it could not be allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpTree *http_tree_create (struct _HttpCerver *http_cerver);

/**
 * @brief Releases a routes tree, its groups, its endpoints, its validators and its nodes.
 *
 * @param[in] tree_ptr the tree, it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_tree_delete (void *tree_ptr);

/**
 * @brief Logs a registration error and keeps it in the tree; the first one is the one that is reported.
 *
 * @param[in,out] tree the tree, it can be NULL (then it is only logged)
 * @param[in] format the printf () format of the error
 * @param[in] ... the arguments of the format
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_tree_error (
	HttpTree *tree, const char *format, ...
) CERVER_PRINTF_FORMAT (2, 3);

/**
 * @brief Joins a path relative to a prefix, like "/api" and "users" in "/api/users".
 *
 * @param[in] prefix the prefix, it must not be NULL
 * @param[in] path the path, NULL or "" for the prefix itself
 * @return the new string, NULL if it could not be allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE String *http_tree_path_join (
	const char *prefix, const char *path
);

/**
 * @brief Adds a resolved endpoint to the routes tree.
 *
 * @param[in,out] tree the tree
 * @param[in] endpoint the endpoint
 * @retval 0 the endpoint was added
 * @retval 1 it was not added
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u8 http_tree_insert (
	HttpTree *tree, HttpEndpoint *endpoint
);

/**
 * @brief Finds the pool of threads of an endpoint with the name of its resolved settings: the cerver of the tree
 * must have it, an unknown name is an error of the tree.
 *
 * @param[in,out] tree the tree
 * @param[in,out] endpoint the endpoint, with its resolved settings
 * @retval 0 the pool was found, or the endpoint did not choose one
 * @retval 1 no pool has the name (the cerver does not start)
 * @note For the internal methods of cerver.
 * @since 3.0b-5
 */
CERVER_PRIVATE u8 http_tree_resolve_pool (
	HttpTree *tree, HttpEndpoint *endpoint
);

/**
 * @brief Builds the routes tree with the endpoints of the groups.
 *
 * @param[in,out] tree the tree
 * @retval 0 the tree was compiled
 * @retval 1 it was not, or it does not have one of its lists (the cerver does not start)
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u8 http_tree_compile (HttpTree *tree);

/**
 * @brief The result of matching a url with the routes tree.
 */
typedef struct HttpRouteMatch {

	/** @brief The node that matched. */
	const HttpRouteNode *node;

	/** @brief The params that were written. */
	unsigned int n_params;

} HttpRouteMatch;

/** @brief A route param of a request, a slice of its url; it is defined with the internals of a request. */
struct HttpRequestParam;

/**
 * @brief Matches a path with the routes tree.
 *
 * @param[in] tree the compiled tree
 * @param[in] path the path of the url
 * @param[in] path_len the length of the path
 * @param[out] params where the params are written, with max_params + 1 slots
 * @param[out] match the node and the number of params
 * @return true if a node with endpoints matched the path
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_tree_match (
	const HttpTree *tree,
	const char *path, const size_t path_len,
	struct HttpRequestParam *params, HttpRouteMatch *match
);

/**
 * @brief Takes a route that has a path.
 *
 * @param[in,out] args the ones of the visit
 * @param[in] node the node of the route, with endpoints
 * @param[in] literal whether the path of the route has no params
 * @param[in] path the path, with the upper and lower case letters of the literals of the route
 * @param[in] path_len the length of the path
 * @return true to stop the visit
 */
typedef bool (*HttpTreeNodeVisit)(
	void *args, const HttpRouteNode *node, const bool literal, const char *path, const size_t path_len
);

/**
 * @brief Visits every route that has a path, without its upper and lower case (ASCII): all of its literals, its
 * params and its wildcards, whatever their methods and their listeners, not only the one that a request uses. The path
 * "/" is never visited, no file has it.
 *
 * @param[in] tree the compiled tree
 * @param[in] original a copy of the path
 * @param[in,out] path the path, that is written as each route has it and is restored after its visit
 * @param[in] path_len the length of the path
 * @param[in] visit takes each route
 * @param[in,out] args the ones of the visit
 * @return true if a visit stopped it
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_tree_visit_path (
	const HttpTree *tree, const char *original, char *path, const size_t path_len,
	const HttpTreeNodeVisit visit, void *args
);

/**
 * @brief Matches a path with the routes that a listener serves, like http_tree_match () does with all of them: a
 * node that the listener does not serve is skipped, and the match continues with the params and the wildcard.
 *
 * @param[in] tree the compiled tree
 * @param[in] path the path of the url
 * @param[in] path_len the length of the path
 * @param[in] listener the id of the listener of the connection
 * @param[out] params where the params are written, with max_params + 1 slots
 * @param[out] match the node and the number of params
 * @param[out] hidden set to true when a node was skipped; it is not written otherwise
 * @param[out] literal the skipped node of a path without params, there is one at most; it is not written otherwise
 * @return true if a node with endpoints that the listener serves matched the path
 * @note For the internal methods of cerver.
 * @since 3.0b-20
 */
CERVER_PRIVATE bool http_tree_match_listener (
	const HttpTree *tree,
	const char *path, const size_t path_len, const u32 listener,
	struct HttpRequestParam *params, HttpRouteMatch *match,
	bool *hidden, const HttpRouteNode **literal
);

/**
 * @brief Returns the compiled endpoints as json.
 *
 * `{"n_endpoints": N, "endpoints": [{"method", "path", "auth", "modifier", "compatibility"}]}`
 *
 * @param[in] tree the tree
 * @return the json, allocated with malloc (); NULL if the tree is not compiled
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE char *http_tree_generate_json (const HttpTree *tree);

/**
 * @brief Clears the timeouts, the origins, the JWT and the uploads of settings that are created.
 *
 * @param[out] settings the settings
 * @note For the internal methods of cerver.
 * @since 3.0b-14
 */
CERVER_HIDDEN void http_route_settings_limits_init (HttpRouteSettings *settings);

/**
 * @brief Releases the origins, the key and the strings of the JWT and the directory of the uploads that the
 * settings own.
 *
 * @param[in,out] settings the settings of a group or an endpoint, never the resolved ones
 * @note For the internal methods of cerver.
 * @since 3.0b-14
 */
CERVER_HIDDEN void http_route_settings_limits_end (HttpRouteSettings *settings);

/**
 * @brief Takes from source the timeouts, the origins, the JWT values and the uploads that resolved does not have;
 * resolved keeps references to what source owns.
 *
 * @param[in,out] resolved the settings that are being resolved
 * @param[in] source the settings of a group
 * @param[in] missing the HTTP_ROUTE_SETTING_* flags that source has and resolved does not
 * @note For the internal methods of cerver.
 * @since 3.0b-14
 */
CERVER_HIDDEN void http_route_settings_limits_inherit (
	HttpRouteSettings *resolved, const HttpRouteSettings *source, const unsigned int missing
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
