/**
 * @internal
 * @file cerver/http/requests/internal.h
 * @brief The HttpRequest: the request of a context, with its url, its params, its headers, its body and its parts,
 * and the methods that the parts of HTTP use to read it.
 */

#ifndef _CERVER_HTTP_REQUESTS_INTERNAL_H_
#define _CERVER_HTTP_REQUESTS_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/string.h"

#include "cerver/collections/dlist.h"

#include "cerver/config.h"

#include "cerver/network/network.h"

#include "cerver/http/core/custom.h"
#include "cerver/http/core/utils.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/requests/content.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/multipart.h"

#include "cerver/json/json.h"

/**
 * @defgroup http_request_internal Request internals
 * @ingroup http_requests
 * @brief A request and its getters.
 *
 * The getters take a request that is not NULL unless they say otherwise; what they return belongs to the request.
 * @{
 */

/** @brief The size of the directory of the uploads of a request, with its terminator. */
#define REQUEST_DIRNAME_SIZE			512

/** @brief The size of the chunks of the arena of a request that was not created in the arena of its thread. */
#define REQUEST_ARENA_CHUNK_SIZE		(1 << 10)

/** @brief The longest X-Request-Id that is accepted; a longer one is replaced with a new id. */
#define HTTP_REQUEST_ID_LENGTH			64
/** @brief The size of the id of a request, with its terminator. */
#define HTTP_REQUEST_ID_SIZE			(HTTP_REQUEST_ID_LENGTH + 1)

/** @brief The length of a trace id: 32 hexadecimal digits. */
#define HTTP_REQUEST_TRACE_ID_LENGTH	32
/** @brief The size of a trace id and its terminator. */
#define HTTP_REQUEST_TRACE_ID_SIZE		(HTTP_REQUEST_TRACE_ID_LENGTH + 1)

/** @brief The length of a UUID v4, "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx". */
#define HTTP_REQUEST_ID_UUID_LENGTH		36

/** @brief The size of the longest address of a client (an IPv6 with its zone) and its terminator, the same as HTTP_CLIENT_IP_SIZE. */
#define HTTP_REQUEST_CLIENT_IP_SIZE		NETWORK_ADDRESS_STRING_SIZE

#ifdef __cplusplus
extern "C" {
#endif

struct Arena;

/**
 * @brief Creates the data of an application from the claims of the token of a request.
 *
 * A route, an endpoint, a group or a static path with a bearer authentication calls it once its token was
 * verified; what it returns is HttpRequest::decoded_data.
 *
 * @param[in] claims the claims of the token, an object of the JSON of cerver; it is valid only during the call, so
 * what is needed of it is copied
 * @return the data of the application, NULL for none
 * @note The handler of a route with a bearer also has the claims of its request, for as long as the request
 * lives: http_request_claims ().
 * @since 3.0b-7
 */
typedef void *(*HttpDecodeData) (const CerverJsonValue *claims);

/**
 * @brief A route param: a slice of the url of the request.
 *
 * Its percent-decoded value is created in the arena of the request when it is requested.
 */
typedef struct HttpRequestParam {

	/** @brief The param in the url, it does not end with '\0'. */
	const char *value;
	/** @brief The length of #value. */
	size_t len;

	/** @brief The percent-decoded value, NULL until it is requested. */
	String *decoded;

} HttpRequestParam;

/**
 * @brief What the TLS of the connection of a request knows of it, set by the loop of the connection before the
 * request is handled; its pointers belong to the connection.
 *
 * @since 3.0b-24
 */
typedef struct HttpRequestTls {

	/** @brief The request came in a connection with TLS. */
	bool secure;

	/** @brief The request started in the early data of its client (0-RTT), that someone could have sent again. */
	bool early_data;

	/** @brief The name that the client asked for (SNI), NULL without one. */
	const char *server_name;

	/** @brief The certificate of the client that its TLS verified, NULL without one. */
	struct TlsCertificate *client_certificate;

} HttpRequestTls;

/**
 * @brief A request.
 */
struct _HttpRequest {

	/** @brief The method. */
	CerverHttpMethod method;

	/** @brief The path of the url. */
	String *url;
	/** @brief The query of the url. */
	String *query;

	/**
	 * @brief The query params, as a list of key value pairs: NULL until http_request_get_query_params () creates it
	 * from #query_pairs.
	 *
	 * @warning Since 2.1b-19 the field is not set when the request is parsed: read it with its getter.
	 */
	DoubleList *query_params;

	/** @brief The route params. */
	unsigned int n_params;
	/** @brief The values of the route params. */
	HttpRequestParam *params;
	/** @brief The names of the route params, the ones of the matched endpoint. */
	char *const *params_names;

	/** @brief The header whose value is being received. */
	CerverHttpHeader next_header;
	/** @brief The known headers, by CerverHttpHeader; NULL for a header that the request does not have. */
	String *headers[HTTP_HEADERS_SIZE];

	/** @brief The custom headers. */
	size_t n_custom_headers;
	/** @brief The first custom header, they live in the arena of the request. */
	HttpCustomHeader *custom_headers;
	/** @brief The custom header that is being received. */
	HttpCustomHeader *current_custom_header;

	/** @brief The claims of its bearer token once it was verified; they live in the arena of the request. */
	const CerverJsonValue *claims;

	/** @brief The decoded data of its JWT. */
	void *decoded_data;
	/** @brief Releases #decoded_data. */
	void (*delete_decoded_data)(void *);

	/** @brief The data of a custom authentication handler. */
	void *custom_data;
	/** @brief Releases #custom_data. */
	void (*delete_custom_data)(void *);

	/** @brief The body, for a body that is not multipart. */
	String *body;

	/** @brief The parts of a multipart body. */
	DoubleList *multi_parts;
	/** @brief The part that is being received. */
	MultiPart *current_part;
	/** @brief The next part of the iterator of the parts. */
	ListElement *next_part;

	/** @brief The parts that are files. */
	unsigned int n_files;
	/** @brief The parts that are values. */
	unsigned int n_values;

	/** @brief The length that the directory of its uploads needed, see http_request_set_dirname (). */
	int dirname_len;
	/** @brief The directory of its uploads, generated by the uploads dirname generator. */
	char dirname[REQUEST_DIRNAME_SIZE];

	/**
	 * @brief The values of a x-www-form-urlencoded body, as a list of key value pairs: NULL until
	 * http_request_get_body_values () creates it from #body_pairs.
	 *
	 * @warning Since 2.1b-19 the field is not set when the request is parsed: read it with its getter.
	 */
	DoubleList *body_values;

	/** @brief The document of its body, in the arena of the request; NULL until http_request_json () reads it. */
	CerverJsonDocument *json;
	/** @brief How http_request_json () read its body, with CERVER_JSON_ERROR_NONE for a body that is a document. */
	CerverJsonError json_error;
	/** @brief Its body was already read by http_request_json (). */
	bool json_read;

	/** @brief Its uploaded files are kept when it ends. */
	bool keep_files;

	/** @brief Its id when the cerver identifies its requests, "" if it does not. */
	char id[HTTP_REQUEST_ID_SIZE];
	/**
	 * @brief The trace id of its traceparent, "" without a valid one, see cerver_http_set_trace_context ().
	 *
	 * @since 3.0b-33
	 */
	char trace_id[HTTP_REQUEST_TRACE_ID_SIZE];

	/** @brief The address of the client: the peer, or the one forwarded by a trusted proxy. */
	char client_ip[HTTP_REQUEST_CLIENT_IP_SIZE];

	/**
	 * @brief The arena of its thread, when the request lives there.
	 *
	 * The request, its url, its query and its headers are released with the arena, so none of them must be used
	 * after the route handler returns.
	 */
	struct Arena *arena;

	/** @brief The arena of a request that was not created in an arena: it holds its params, its custom headers and their strings. */
	struct Arena *own_arena;

	/**
	 * @brief Its url, its query and its headers are views of the copy of its head, in its arena (HttpRequest::arena or
	 * HttpRequest::own_arena): they are released with it.
	 *
	 * @since 3.0b-9
	 */
	bool strings_in_arena;

	/**
	 * @brief The query params, decoded, in the arena of the request: the getters of a value read them without
	 * allocating.
	 *
	 * @since 3.0b-10
	 */
	struct KeyValuePair *query_pairs;
	/**
	 * @brief The pairs of #query_pairs.
	 *
	 * @since 3.0b-10
	 */
	size_t n_query_pairs;

	/**
	 * @brief The values of a x-www-form-urlencoded body, decoded, in the arena of the request, like #query_pairs.
	 *
	 * @since 3.0b-10
	 */
	struct KeyValuePair *body_pairs;
	/**
	 * @brief The pairs of #body_pairs.
	 *
	 * @since 3.0b-10
	 */
	size_t n_body_pairs;

	/**
	 * @brief What its TLS knows, all empty for a request in the clear.
	 *
	 * @since 3.0b-24
	 */
	HttpRequestTls tls;

};

/** @brief A request, see struct _HttpRequest. */
typedef struct _HttpRequest HttpRequest;

/**
 * @brief Returns the arena where the params and the custom headers of a request are created.
 *
 * @param[in,out] http_request the request
 * @return the arena of its thread, or its own one, created the first time; NULL if it could not be created
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE struct Arena *http_request_get_arena (
	HttpRequest *http_request
);

/**
 * @brief Allocates an empty request.
 *
 * @return the new request, released with http_request_delete (); NULL if it could not be allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpRequest *http_request_new (void);

/**
 * @brief Creates an empty request in an arena, see HttpRequest::arena.
 *
 * @param[in] arena the arena
 * @return the new request, NULL if it could not be allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpRequest *http_request_new_arena (struct Arena *arena);

/**
 * @brief Releases the body of a request before the request itself, once nothing reads it anymore: its buffer
 * goes back to the ones that are used again. A request without a body is not changed.
 *
 * @param[in,out] http_request the request
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_body_release (HttpRequest *http_request);

/**
 * @brief Releases a request: its strings, its lists, its data with their delete methods and its own arena.
 *
 * @param[in] http_request the request, it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_delete (
	HttpRequest *http_request
);

/**
 * @brief Creates an empty request, like http_request_new ().
 *
 * @return the new request, NULL if it could not be allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpRequest *http_request_create (void);

/**
 * @brief Ends a request: its uploaded files are removed unless they are kept.
 *
 * @param[in,out] http_request the request, it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_destroy (
	HttpRequest *http_request
);

/**
 * @brief Returns the method of a request (GET, POST, ...).
 *
 * @param[in] http_request the request
 * @return the method
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE CerverHttpMethod http_request_get_method (
	const HttpRequest *http_request
);

/**
 * @brief Returns the id of a request: its X-Request-Id or a new UUID v4.
 *
 * @param[in] http_request the request
 * @return the id when the cerver identifies its requests (cerver_http_set_request_id ()), "" otherwise
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_request_get_id (
	const HttpRequest *http_request
);

/**
 * @brief Copies the trace id of a traceparent: `<version>-<trace id>-<parent id>-<flags>`, in lowercase.
 *
 * The version ff, an id with only zeros and a version 00 with something else after its flags are not valid; a higher
 * version is read like the 00.
 *
 * @param[in] value the traceparent, it can be NULL
 * @param[in] length its length
 * @param[out] trace_id where the trace id is written, #HTTP_REQUEST_TRACE_ID_SIZE bytes; "" when it is not valid
 * @return true if it is valid
 * @note For the internal methods of cerver.
 * @since 3.0b-33
 */
CERVER_PRIVATE bool http_request_trace_id_parse (
	const char *value, const size_t length, char *trace_id
);

/**
 * @brief Sets the trace id of a request from its traceparent; one that the request has twice is ignored.
 *
 * @param[in,out] http_request the request
 * @note For the internal methods of cerver.
 * @since 3.0b-33
 */
CERVER_PRIVATE void http_request_resolve_trace_id (HttpRequest *http_request);

/**
 * @brief Returns the address of the client that sent a request.
 *
 * @param[in] http_request the request
 * @return the peer, or the address forwarded by a trusted proxy (cerver_http_set_trusted_proxies ())
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_request_get_client_ip (
	const HttpRequest *http_request
);

/**
 * @brief Sets the id of a request: its X-Request-Id if it is valid, or a new UUID v4.
 *
 * @param[in,out] http_request the request; its id is "" if a new one could not be generated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_resolve_id (
	HttpRequest *http_request
);

/**
 * @brief Returns whether a value can be the id of a request: up to #HTTP_REQUEST_ID_LENGTH characters of
 * [A-Za-z0-9._-].
 *
 * @param[in] value the value
 * @param[in] length its length
 * @return true for a valid id, false for a NULL or an empty value
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_request_id_is_valid (
	const char *value, const size_t length
);

/**
 * @brief Writes a new UUID v4 from the random bytes of the kernel.
 *
 * @param[out] id the buffer, of at least #HTTP_REQUEST_ID_UUID_LENGTH + 1 bytes
 * @retval 0 the id was written
 * @retval 1 a NULL buffer or the random bytes failed
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u8 http_request_id_generate (char *id);

/**
 * @brief Returns the path of the url of a request.
 *
 * @param[in] http_request the request
 * @return the path
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_request_get_url (
	const HttpRequest *http_request
);

/**
 * @brief Returns the query of the url of a request.
 *
 * @param[in] http_request the request
 * @return the query, NULL if it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_request_get_query (
	const HttpRequest *http_request
);

/**
 * @brief Returns the query params of a request.
 *
 * @param[in] http_request the request
 * @return the list of KeyValuePair, NULL if it has none
 * @note The list is created the first time that it is asked for, with a copy of each pair: a handler that only
 * reads some values reads them with http_request_query_params_get_value (), that does not allocate.
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const DoubleList *http_request_get_query_params (
	const HttpRequest *http_request
);

/**
 * @brief Returns how many route params a request has.
 *
 * @param[in] http_request the request
 * @return the params
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const unsigned int http_request_get_n_params (
	const HttpRequest *http_request
);

/**
 * @brief Returns a route param of a request by its index, percent-decoded.
 *
 * @param[in] http_request the request
 * @param[in] idx the index
 * @return the value, that lives only while the route handler runs; NULL for an index out of range
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_request_get_param_at_idx (
	const HttpRequest *http_request, const unsigned int idx
);

/**
 * @brief Returns the route param with a name of the matched route (":id" is "id"), percent-decoded.
 *
 * @param[in] http_request the request
 * @param[in] name the name
 * @return the value, that lives only while the route handler runs; NULL for a NULL name or a missing param
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_request_get_param (
	const HttpRequest *http_request, const char *name
);

/**
 * @brief Returns the name of a route param by its index.
 *
 * @param[in] http_request the request
 * @param[in] idx the index
 * @return the name, NULL if it has no name or for an index out of range
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_request_get_param_name_at_idx (
	const HttpRequest *http_request, const unsigned int idx
);

/**
 * @brief Returns the value of a known header of a request.
 *
 * @param[in] http_request the request
 * @param[in] header the header
 * @return the value, NULL if the request does not have it or for a value out of the table
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_request_get_header (
	const HttpRequest *http_request, const CerverHttpHeader header
);

/**
 * @brief Adds a custom header with its name to a request, as the one whose value is being received.
 *
 * @param[in,out] http_request the request
 * @param[in] header the name
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_set_current_custom_header (
	HttpRequest *http_request, const char *header
);

/**
 * @brief Sets the value of the custom header that is being received.
 *
 * @param[in,out] http_request the request
 * @param[in] header_value the value
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_set_current_custom_header_value (
	HttpRequest *http_request, const char *header_value
);

/**
 * @brief Returns the custom header of a request with a name, compared without case.
 *
 * @param[in] http_request the request
 * @param[in] header the name
 * @return the custom header, NULL if it is not found
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpCustomHeader *http_request_custom_header_find (
	const HttpRequest *http_request, const char *header
);

/**
 * @brief Returns how many custom headers a request has.
 *
 * @param[in] http_request the request
 * @return the custom headers
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE size_t http_request_get_custom_headers_count (
	const HttpRequest *http_request
);

/**
 * @brief Returns the value of a header of a request with a name, compared without case like the HTTP parser does.
 *
 * A custom header is looked for first, and then a known header with the name.
 *
 * @param[in] http_request the request
 * @param[in] header the name
 * @return the value, NULL for a NULL name or a missing header
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_request_get_custom_header (
	const HttpRequest *http_request, const char *header
);

/**
 * @brief Returns the content type of a request from its Content-Type, compared exactly with the mimes.
 *
 * @param[in] http_request the request
 * @return the content type, HTTP_CONTENT_TYPE_NONE without a Content-Type or with an unknown one
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE CerverHttpContentType http_request_get_content_type (
	const HttpRequest *http_request
);

/**
 * @brief Returns the Content-Type of a request.
 *
 * @param[in] http_request the request
 * @return the value, NULL if it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_request_get_content_type_string (
	const HttpRequest *http_request
);

/**
 * @internal
 * @brief Returns whether the value of a Content-Type has a mime, compared without case and without parameters.
 *
 * @param[in] value the value of the Content-Type, it must not be NULL
 * @param[in] mime the mime, its parameters are not compared; it must not be NULL
 * @return true for the mime alone or followed by its parameters
 */
CERVER_HIDDEN bool http_content_type_has_mime (const char *value, const char *mime);

/**
 * @brief Returns whether the Content-Type of a request is "application/json", like cerver_http_content_type_is_json ().
 *
 * @param[in] http_request the request
 * @return true for json, false without a Content-Type
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_request_content_type_is_json (
	const HttpRequest *http_request
);

/**
 * @brief Reads the Range of a request.
 *
 * @param[in] http_request the request
 * @param[out] bytes_range the range
 * @return true when the request has a valid bytes range, false otherwise
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_request_get_bytes_range (
	const HttpRequest *http_request, CerverHttpBytesRange *bytes_range
);

/**
 * @brief Returns the claims of the bearer token of a request, once the bearer authentication of its route
 * verified it.
 *
 * @param[in] http_request the request
 * @return the claims, an object of the JSON of cerver that lives as long as the request; NULL for a NULL request
 * and for one whose route did not verify a bearer
 * @note For the internal methods of cerver.
 * @since 3.0b-8
 */
CERVER_PRIVATE const CerverJsonValue *http_request_claims (
	const HttpRequest *http_request
);

/**
 * @brief Returns the decoded data of a request, created by the decode data method of its route
 * (http_route_set_decode_data ()).
 *
 * @param[in] http_request the request
 * @return the data, NULL if it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const void *http_request_get_decoded_data (
	const HttpRequest *http_request
);

/**
 * @brief Sets the decoded data of a request.
 *
 * @param[in,out] http_request the request
 * @param[in] decoded_data the data
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_set_decoded_data (
	HttpRequest *http_request, void *decoded_data
);

/**
 * @brief Sets how the decoded data of a request is released.
 *
 * @param[in,out] http_request the request
 * @param[in] delete_decoded_data releases the data, NULL to keep it
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_set_delete_decoded_data (
	HttpRequest *http_request, void (*delete_decoded_data)(void *)
);

/**
 * @brief Releases the decoded data of a request with free ().
 *
 * @param[in,out] http_request the request
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_set_default_delete_decoded_data (
	HttpRequest *http_request
);

/**
 * @brief Returns the custom data of a request, that the application can set and read at any time.
 *
 * @param[in] http_request the request
 * @return the data, NULL if it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const void *http_request_get_custom_data (
	const HttpRequest *http_request
);

/**
 * @brief Sets the custom data of a request.
 *
 * @param[in,out] http_request the request
 * @param[in] custom_data the data
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_set_custom_data (
	HttpRequest *http_request, void *custom_data
);

/**
 * @brief Sets how the custom data of a request is released.
 *
 * @param[in,out] http_request the request
 * @param[in] delete_custom_data releases the data, NULL to keep it
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_set_delete_custom_data (
	HttpRequest *http_request, void (*delete_custom_data)(void *)
);

/**
 * @brief Releases the custom data of a request with free ().
 *
 * @param[in,out] http_request the request
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_set_default_delete_custom_data (
	HttpRequest *http_request
);

/**
 * @brief Returns the body of a request that is not multipart.
 *
 * @param[in] http_request the request
 * @return the body, NULL if it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_request_get_body (
	const HttpRequest *http_request
);

/**
 * @brief Returns the body of a request as a JSON value, read with the JSON of cerver.
 *
 * The body is read once, with the defaults of cerver_json_parse (): the next calls answer what the first one
 * did. Its document lives in the arena of the request, so a body that fits in a chunk of that arena is read
 * without a call to malloc (), and it is released with the request. The body itself is not changed.
 *
 * @param[in] http_request the request
 * @param[out] error why the body is not a value and where, with CERVER_JSON_ERROR_NONE when it is; it can be
 * NULL
 * @return the value of the body, read with the methods of cerver/json/value.h; NULL when the body is not valid
 * JSON, for a request without a body (CERVER_JSON_ERROR_END, an empty text) and for a NULL request
 * (CERVER_JSON_ERROR_ARGUMENTS)
 * @warning The value is released when the handler of the request returns, like its url and its headers.
 * @threadsafety Only from the thread that handles the request.
 * @note For the internal methods of cerver.
 * @since 3.0b-6
 */
CERVER_PRIVATE const CerverJsonValue *http_request_json (
	const HttpRequest *http_request, CerverJsonError *error
);

/**
 * @brief Returns the part that is being received, for the uploads generators.
 *
 * @param[in] http_request the request
 * @return the part, NULL if there is none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const MultiPart *http_request_get_current_mpart (
	const HttpRequest *http_request
);

/**
 * @brief Returns how many parts of a request are files.
 *
 * @param[in] http_request the request
 * @return the files
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE unsigned int http_request_get_n_files (
	const HttpRequest *http_request
);

/**
 * @brief Returns how many parts of a request are values.
 *
 * @param[in] http_request the request
 * @return the values
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE unsigned int http_request_get_n_values (
	const HttpRequest *http_request
);

/**
 * @brief Returns the length that the directory of the uploads of a request needed.
 *
 * @param[in] http_request the request
 * @return the length, see http_request_set_dirname ()
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE int http_request_get_dirname_len (
	const HttpRequest *http_request
);

/**
 * @brief Returns the directory of the uploads of a request, generated by the uploads dirname generator.
 *
 * @param[in] http_request the request
 * @return the directory, empty if it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_request_get_dirname (
	const HttpRequest *http_request
);

/**
 * @brief Sets the directory of the uploads of a request from a format; the uploads dirname generators call it.
 *
 * @param[in] http_request the request, NULL is ignored
 * @param[in] format the printf () format of the directory, NULL is ignored
 * @param[in] ... the arguments of the format
 * @note The length is what the format needed: a directory of REQUEST_DIRNAME_SIZE - 1 characters is kept whole, and
 * the cerver does not use one whose length is #REQUEST_DIRNAME_SIZE or more (it was cut).
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_set_dirname (
	const HttpRequest *http_request, const char *format, ...
) CERVER_PRINTF_FORMAT (2, 3);

/**
 * @brief Returns the values of a x-www-form-urlencoded body.
 *
 * @param[in] http_request the request
 * @return the list of KeyValuePair, NULL if it has none
 * @note The list is created the first time that it is asked for, like the one of http_request_get_query_params ();
 * http_request_body_get_value () does not allocate.
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const DoubleList *http_request_get_body_values (
	const HttpRequest *http_request
);

/**
 * @brief Logs the known headers that a request has.
 *
 * @param[in] http_request the request, NULL prints nothing
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_headers_print (
	const HttpRequest *http_request
);

/**
 * @brief Logs every known header, with "NULL" for the ones that the request does not have.
 *
 * @param[in] http_request the request, NULL prints nothing
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_headers_print_full (
	const HttpRequest *http_request
);

/**
 * @brief Prints the query params of a request to stdout.
 *
 * @param[in] http_request the request, NULL prints nothing
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_query_params_print (
	const HttpRequest *http_request
);

/**
 * @brief Returns the value of a query param of a request.
 *
 * @param[in] http_request the request
 * @param[in] key the key
 * @return the value, NULL for a NULL argument, a request without query params or a missing key
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_request_query_params_get_value (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Returns the part of a request with a name.
 *
 * @param[in] http_request the request
 * @param[in] key the name of the part
 * @return the part, that must not be deleted; NULL for a NULL argument or a missing part
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const MultiPart *http_request_multi_parts_get (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Returns the value of the part of a request with a name.
 *
 * @param[in] http_request the request
 * @param[in] key the name of the part
 * @return the value, that must not be deleted; NULL for a NULL argument or a missing part
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_request_multi_parts_get_value (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Returns the sanitized original filename of the part of a request with a name.
 *
 * @param[in] http_request the request
 * @param[in] key the name of the part
 * @return the filename, that must not be deleted; NULL for a NULL argument or a missing part
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_request_multi_parts_get_filename (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Returns the saved filename of the part of a request with a name.
 *
 * @param[in] http_request the request
 * @param[in] key the name of the part
 * @return the saved filename, that must not be deleted; NULL for a NULL argument or a missing part
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_request_multi_parts_get_saved_filename (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Starts the iterator of the parts of a request.
 *
 * @param[in] http_request the request
 * @return true when the request has parts, false otherwise
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_request_multi_parts_iter_start (
	const HttpRequest *http_request
);

/**
 * @brief Returns the next part of the iterator.
 *
 * @param[in] http_request the request
 * @return the part, NULL after the last one
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const MultiPart *http_request_multi_parts_iter_get_next (
	const HttpRequest *http_request
);

/**
 * @brief Returns the sanitized original filenames of the parts of a request.
 *
 * @param[in] http_request the request
 * @return a new list of the filenames, that belong to the parts; deleted with
 * http_request_multi_parts_all_filenames_delete (); NULL for a NULL request or one without parts
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE DoubleList *http_request_multi_parts_get_all_filenames (
	const HttpRequest *http_request
);

/**
 * @brief Returns the saved filenames of the parts of a request.
 *
 * @param[in] http_request the request
 * @return a new list of the saved filenames, that belong to the parts; deleted with
 * http_request_multi_parts_all_filenames_delete (); NULL for a NULL request or one without parts
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE DoubleList *http_request_multi_parts_get_all_saved_filenames (
	const HttpRequest *http_request
);

/**
 * @brief Deletes a list of http_request_multi_parts_get_all_filenames () or
 * http_request_multi_parts_get_all_saved_filenames (), without the filenames.
 *
 * @param[in] all_filenames the list, it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_multi_parts_all_filenames_delete (
	DoubleList *all_filenames
);

/**
 * @brief Keeps the uploaded files of a request when it ends.
 *
 * They are only deleted when the cerver deletes the uploads when they are done
 * (cerver_http_set_uploads_delete_when_done ()).
 *
 * @param[in,out] http_request the request, NULL is ignored
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_multi_part_keep_files (
	HttpRequest *http_request
);

/**
 * @brief Removes every saved file of the parts of a request.
 *
 * @param[in] http_request the request, NULL is ignored
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_multi_part_discard_files (
	const HttpRequest *http_request
);

/**
 * @brief Prints the parts of a request to stdout.
 *
 * @param[in] http_request the request, NULL prints nothing
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_multi_parts_print (
	const HttpRequest *http_request
);

/**
 * @brief Prints the files of the parts of a request to stdout.
 *
 * @param[in] http_request the request, NULL prints nothing
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_multi_parts_files_print (
	const HttpRequest *http_request
);

/**
 * @brief Returns the value of a key of the x-www-form-urlencoded body of a request.
 *
 * @param[in] http_request the request
 * @param[in] key the key
 * @return the value, that must not be deleted; NULL for a missing key or a request without body values
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_request_body_get_value (
	const HttpRequest *http_request, const char *key
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
