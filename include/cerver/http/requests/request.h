/**
 * @file cerver/http/requests/request.h
 * @brief The HttpRequest: what a handler gets of a request, its url, its params, its headers, its body and its parts.
 */

#ifndef _CERVER_HTTP_REQUEST_H_
#define _CERVER_HTTP_REQUEST_H_

#include <stdbool.h>
#include <stddef.h>

#include <sys/types.h>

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

/**
 * @defgroup http_request Request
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

/** @brief The length of a UUID v4, "xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx". */
#define HTTP_REQUEST_ID_UUID_LENGTH		36

/** @brief The length of a trace id: 32 hexadecimal digits. */
#define HTTP_REQUEST_TRACE_ID_LENGTH	32
/** @brief The size of a trace id and its terminator. */
#define HTTP_REQUEST_TRACE_ID_SIZE		(HTTP_REQUEST_TRACE_ID_LENGTH + 1)

/** @brief The size of the longest address of a client (an IPv6 with its zone) and its terminator, the same as HTTP_CLIENT_IP_SIZE. */
#define HTTP_REQUEST_CLIENT_IP_SIZE		NETWORK_ADDRESS_STRING_SIZE

#ifdef __cplusplus
extern "C" {
#endif

struct Arena;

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

struct TlsCertificate;

/**
 * @brief What the TLS of its connection tells of a request; empty in a plain connection.
 *
 * @since 2.1b-22
 */
typedef struct HttpRequestTls {

	/** @brief The connection uses TLS. */
	bool secure;
	/** @brief The name that the client asked for (SNI), NULL without it; it lives with the connection. */
	const char *server_name;
	/** @brief The request arrived as early data of TLS 1.3 (0-RTT): it can be a replay (RFC 8470). */
	bool early_data;
	/** @brief The certificate that the client presented and that verified, NULL without one; it lives with the connection. */
	struct TlsCertificate *client_certificate;

} HttpRequestTls;

/**
 * @brief The version of the protocol of a request.
 *
 * @since 2.1b-31
 */
typedef enum HttpProtocolVersion {

	/** @brief The request has no version yet: nothing of it was parsed. */
	HTTP_PROTOCOL_VERSION_NONE			= 0,
	/** @brief HTTP/1.0. */
	HTTP_PROTOCOL_VERSION_1_0			= 1,
	/** @brief HTTP/1.1. */
	HTTP_PROTOCOL_VERSION_1_1			= 2,
	/** @brief HTTP/2: the request of a stream, never the one of a parser of HTTP/1.x. */
	HTTP_PROTOCOL_VERSION_2				= 3

} HttpProtocolVersion;

/**
 * @brief A request.
 */
struct _HttpRequest {

	/** @brief The method. */
	HttpRequestMethod method;

	/**
	 * @brief What the TLS of the connection tells: SNI, the early data and the certificate of the client.
	 *
	 * @since 2.1b-22
	 */
	HttpRequestTls tls;

	/** @brief The path of the url. */
	String *url;
	/** @brief The query of the url. */
	String *query;

	/**
	 * @brief The query params, as a list of key value pairs: NULL until http_request_get_query_params () creates it
	 * from #query_pairs.
	 *
	 * @warning Since 2.1b-19 the field is not set when the request is parsed: read it with its getter.
	 * @deprecated Since 2.1b-43 the compiler warns when it is used: read a value with http_request_query_params_get_value (),
	 * or the list with http_request_get_query_params ().
	 */
	DoubleList *query_params DEPRECATED_FIELD (
		"it is NULL until http_request_get_query_params () creates it, use http_request_query_params_get_value ()"
	);

	/** @brief The route params. */
	unsigned int n_params;
	/** @brief The values of the route params. */
	HttpRequestParam *params;
	/** @brief The names of the route params, the ones of the matched endpoint. */
	char *const *params_names;

	/** @brief The header whose value is being received. */
	http_header next_header;
	/** @brief The known headers, by http_header; NULL for a header that the request does not have. */
	String *headers[HTTP_HEADERS_SIZE];

	/** @brief The custom headers. */
	size_t n_custom_headers;
	/** @brief The first custom header, they live in the arena of the request. */
	HttpCustomHeader *custom_headers;
	/** @brief The custom header that is being received. */
	HttpCustomHeader *current_custom_header;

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
	 * @deprecated Since 2.1b-43 the compiler warns when it is used: read a value with http_request_body_get_value (),
	 * or the list with http_request_get_body_values ().
	 */
	DoubleList *body_values DEPRECATED_FIELD (
		"it is NULL until http_request_get_body_values () creates it, use http_request_body_get_value ()"
	);

	/** @brief Its uploaded files are kept when it ends. */
	bool keep_files;

	/** @brief Its id when the cerver identifies its requests, "" if it does not. */
	char id[HTTP_REQUEST_ID_SIZE];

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
	 * @brief The query params, decoded, in the arena of the request: the getters of a value read them without
	 * allocating.
	 *
	 * @since 2.1b-19
	 */
	struct KeyValuePair *query_pairs;
	/**
	 * @brief The pairs of #query_pairs.
	 *
	 * @since 2.1b-19
	 */
	size_t n_query_pairs;

	/**
	 * @brief The values of a x-www-form-urlencoded body, decoded, in the arena of the request, like #query_pairs.
	 *
	 * @since 2.1b-19
	 */
	struct KeyValuePair *body_pairs;
	/**
	 * @brief The pairs of #body_pairs.
	 *
	 * @since 2.1b-19
	 */
	size_t n_body_pairs;

	/**
	 * @brief The version of the protocol that the request came in, set when its head is complete.
	 *
	 * @since 2.1b-31
	 */
	HttpProtocolVersion version;

	/**
	 * @brief The scheme that a request of HTTP/2 said (its `:scheme`), in the arena of the request; NULL for a
	 * request of HTTP/1.x, whose scheme is the one of its connection.
	 *
	 * @since 2.1b-31
	 */
	const char *scheme;

	/**
	 * @brief The trailers of the request, the fields that came after its body; NULL without them. They are not
	 * the request's own: they live as long as it does.
	 *
	 * @since 2.1b-31
	 */
	const HttpHeaders *trailers;

	/**
	 * @brief The receive of the connection that the request came in, that reads the body of a request whose
	 * handler asks for it by pieces; NULL for a request that was not received. Only cerver reads it.
	 *
	 * @since 2.1b-31
	 */
	struct _HttpReceive *receive;

	/**
	 * @brief The trace id of its traceparent, "" without a valid one, see http_cerver_set_trace_context ().
	 *
	 * @since 2.0.4
	 */
	char trace_id[HTTP_REQUEST_TRACE_ID_SIZE];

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
 */
CERVER_PUBLIC HttpRequest *http_request_new (void);

/**
 * @brief Creates an empty request in an arena, see HttpRequest::arena.
 *
 * @param[in] arena the arena
 * @return the new request, NULL if it could not be allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpRequest *http_request_new_arena (struct Arena *arena);

/**
 * @brief Releases a request: its strings, its lists, its data with their delete methods and its own arena.
 *
 * @param[in] http_request the request, it can be NULL
 */
CERVER_PUBLIC void http_request_delete (
	HttpRequest *http_request
);

/**
 * @brief Creates an empty request, like http_request_new ().
 *
 * @return the new request, NULL if it could not be allocated
 */
CERVER_PUBLIC HttpRequest *http_request_create (void);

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
 */
CERVER_EXPORT HttpRequestMethod http_request_get_method (
	const HttpRequest *http_request
);

/**
 * @brief Returns the id of a request: its X-Request-Id or a new UUID v4.
 *
 * @param[in] http_request the request
 * @return the id when the cerver identifies its requests (http_cerver_set_request_id ()), "" otherwise
 */
CERVER_EXPORT const char *http_request_get_id (
	const HttpRequest *http_request
);

/**
 * @brief Returns the trace id of a request, the one of its traceparent (W3C Trace Context).
 *
 * @param[in] http_request the request, it can be NULL
 * @return 32 hexadecimal digits that belong to the request; NULL when the cerver does not use the trace context
 * (http_cerver_set_trace_context ()), or without a valid traceparent
 * @note The client chooses it, like the id of a request: use it to search, never as a proof of who it is.
 * @since 2.0.4
 */
CERVER_EXPORT const char *http_request_get_trace_id (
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
 * @since 2.0.4
 */
CERVER_PRIVATE bool http_request_trace_id_parse (
	const char *value, const size_t length, char *trace_id
);

/**
 * @brief Sets the trace id of a request from its traceparent; one that the request has twice is ignored.
 *
 * @param[in,out] http_request the request
 * @note For the internal methods of cerver.
 * @since 2.0.4
 */
CERVER_PRIVATE void http_request_resolve_trace_id (HttpRequest *http_request);

/**
 * @brief Returns the address of the client that sent a request.
 *
 * @param[in] http_request the request
 * @return the peer, or the address forwarded by a trusted proxy (http_cerver_set_trusted_proxies ())
 */
CERVER_EXPORT const char *http_request_get_client_ip (
	const HttpRequest *http_request
);

/**
 * @brief Returns the version of the protocol that a request came in.
 *
 * A handler answers the requests of every version the same way; this tells them apart for what depends on the
 * protocol, like what a log says.
 *
 * @param[in] http_request the request
 * @return the version, #HTTP_PROTOCOL_VERSION_2 for the request of a stream of HTTP/2
 * @since 2.1b-31
 */
CERVER_EXPORT HttpProtocolVersion http_request_get_protocol_version (
	const HttpRequest *http_request
);

/**
 * @brief Returns the scheme of a request.
 *
 * @param[in] http_request the request
 * @return the `:scheme` of a request of HTTP/2; for a request of HTTP/1.x, "https" when its connection has TLS
 * and "http" when it does not; a string that the request owns or a static one
 * @since 2.1b-31
 */
CERVER_EXPORT const char *http_request_get_scheme (
	const HttpRequest *http_request
);

/**
 * @brief Returns the number of trailers of a request: the fields that its client sent after its body, the ones
 * of a chunked body in HTTP/1.1 and the header block that ends its stream in HTTP/2.
 *
 * @param[in] http_request the request
 * @return the number of trailers, 0 without them
 * @since 2.1b-31
 */
CERVER_EXPORT unsigned int http_request_get_trailers_count (
	const HttpRequest *http_request
);

/**
 * @brief Returns the value of a trailer of a request.
 *
 * @param[in] http_request the request
 * @param[in] name the name of the trailer, in any case
 * @param[out] length the length of the value, it can be NULL
 * @return the value of the first trailer with that name, terminated like the line of a header and not with a
 * '\0' (use its length); NULL when the request has no trailer with that name
 * @since 2.1b-31
 */
CERVER_EXPORT const char *http_request_get_trailer (
	const HttpRequest *http_request, const char *name, size_t *length
);

/**
 * @brief Returns whether the handler of a request reads its body by pieces: its endpoint asked for it with
 * http_endpoint_set_body_streaming () and the connection of the request can give its body that way.
 *
 * @param[in] http_request the request
 * @return true when the body is read with http_request_body_read (); false when the request has its body like
 * any other (http_request_get_body ()), also for a request without a body
 * @since 2.1b-31
 */
CERVER_EXPORT bool http_request_body_is_streaming (
	const HttpRequest *http_request
);

/**
 * @brief Reads bytes of the body of a request whose handler reads it by pieces, and waits for them while its
 * client has not sent them, up to the time that the cerver gives to a request
 * (http_cerver_set_request_timeout ()).
 *
 * The handler calls it until it returns 0. A client only sends as fast as the handler reads: in HTTP/2 the
 * window of the stream of the request is given back with what was read. The trailers of the request are there
 * after it returned 0.
 *
 * @param[in,out] http_request the request, inside its handler
 * @param[out] buffer where the bytes are copied
 * @param[in] size the bytes that the buffer takes
 * @return the bytes that were read; 0 when the body ended; -1 on error, with errno: EINVAL for a request whose
 * body is not streamed or a NULL argument, ETIMEDOUT when no bytes arrived in time, ECONNRESET for a client that
 * left or reset its request, EFBIG for a body over the max body size of its endpoint, EBADMSG for a body that is
 * not valid (it does not match its Content-Length, or its chunks are not valid), ECANCELED when its cerver stopped
 * and the time that it gave to its connections to end (cerver_set_drain_timeout ()) is over,
 * ENOMEM without memory to receive it
 * @threadsafety Only the thread that handles the request reads its body.
 * @since 2.1b-31
 */
CERVER_EXPORT ssize_t http_request_body_read (
	HttpRequest *http_request, void *buffer, const size_t size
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
 * @brief Returns the certificate that the client of a request presented with TLS (mTLS) and that verified.
 *
 * @param[in] http_request the request
 * @return the certificate, owned by the connection; NULL without TLS, without one, or one that did not verify
 * @since 2.1b-22
 */
CERVER_EXPORT const struct TlsCertificate *http_request_get_client_certificate (
	const HttpRequest *http_request
);

/**
 * @brief Returns whether a value can be the id of a request: up to #HTTP_REQUEST_ID_LENGTH characters of
 * [A-Za-z0-9._-].
 *
 * @param[in] value the value
 * @param[in] length its length
 * @return true for a valid id, false for a NULL or an empty value
 */
CERVER_PUBLIC bool http_request_id_is_valid (
	const char *value, const size_t length
);

/**
 * @brief Writes a new UUID v4 from the random bytes of the kernel.
 *
 * @param[out] id the buffer, of at least #HTTP_REQUEST_ID_UUID_LENGTH + 1 bytes
 * @retval 0 the id was written
 * @retval 1 a NULL buffer or the random bytes failed
 */
CERVER_PUBLIC u8 http_request_id_generate (char *id);

/**
 * @brief Returns the path of the url of a request.
 *
 * @param[in] http_request the request
 * @return the path
 */
CERVER_EXPORT const String *http_request_get_url (
	const HttpRequest *http_request
);

/**
 * @brief Returns the query of the url of a request.
 *
 * @param[in] http_request the request
 * @return the query, NULL if it has none
 */
CERVER_EXPORT const String *http_request_get_query (
	const HttpRequest *http_request
);

/**
 * @brief Returns the query params of a request.
 *
 * @param[in] http_request the request
 * @return the list of KeyValuePair, NULL if it has none or if one of its pairs could not be allocated
 * @note The list is created the first time that it is asked for, with a copy of each pair: a handler that only
 * reads some values reads them with http_request_query_params_get_value (), that does not allocate.
 */
CERVER_EXPORT const DoubleList *http_request_get_query_params (
	const HttpRequest *http_request
);

/**
 * @brief Returns how many route params a request has.
 *
 * @param[in] http_request the request
 * @return the params
 */
CERVER_EXPORT unsigned int http_request_get_n_params (
	const HttpRequest *http_request
);

/**
 * @brief Returns a route param of a request by its index, percent-decoded.
 *
 * @param[in] http_request the request
 * @param[in] idx the index
 * @return the value, that lives only while the route handler runs; NULL for an index out of range
 */
CERVER_EXPORT const String *http_request_get_param_at_idx (
	const HttpRequest *http_request, const unsigned int idx
);

/**
 * @brief Returns the route param with a name of the matched route (":id" is "id"), percent-decoded.
 *
 * @param[in] http_request the request
 * @param[in] name the name
 * @return the value, that lives only while the route handler runs; NULL for a NULL name or a missing param
 */
CERVER_EXPORT const String *http_request_get_param (
	const HttpRequest *http_request, const char *name
);

/**
 * @brief Returns the name of a route param by its index.
 *
 * @param[in] http_request the request
 * @param[in] idx the index
 * @return the name, NULL if it has no name or for an index out of range
 */
CERVER_EXPORT const char *http_request_get_param_name_at_idx (
	const HttpRequest *http_request, const unsigned int idx
);

/**
 * @brief Returns the value of a known header of a request.
 *
 * @param[in] http_request the request
 * @param[in] header the header
 * @return the value, NULL if the request does not have it or for a value out of the table
 */
CERVER_EXPORT const String *http_request_get_header (
	const HttpRequest *http_request, const http_header header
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
 */
CERVER_EXPORT size_t http_request_get_custom_headers_count (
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
 */
CERVER_EXPORT const char *http_request_get_custom_header (
	const HttpRequest *http_request, const char *header
);

/**
 * @brief Returns the content type of a request from its Content-Type, like http_content_type_with_mime ().
 *
 * @param[in] http_request the request
 * @return the content type, HTTP_CONTENT_TYPE_NONE without a Content-Type or with an unknown one
 */
CERVER_EXPORT ContentType http_request_get_content_type (
	const HttpRequest *http_request
);

/**
 * @brief Returns the Content-Type of a request.
 *
 * @param[in] http_request the request
 * @return the value, NULL if it has none
 */
CERVER_EXPORT const String *http_request_get_content_type_string (
	const HttpRequest *http_request
);

/**
 * @brief Returns whether the Content-Type of a request is "application/json", like http_content_type_is_json ().
 *
 * @param[in] http_request the request
 * @return true for json, false without a Content-Type
 */
CERVER_EXPORT bool http_request_content_type_is_json (
	const HttpRequest *http_request
);

/**
 * @brief Reads the Range of a request.
 *
 * @param[in] http_request the request
 * @param[out] bytes_range the range
 * @return true when the request has a valid bytes range, false otherwise
 */
CERVER_EXPORT bool http_request_get_bytes_range (
	const HttpRequest *http_request, BytesRange *bytes_range
);

/**
 * @brief Returns the decoded data of a request, created by the decode data method of its route
 * (http_route_set_decode_data ()).
 *
 * @param[in] http_request the request
 * @return the data, NULL if it has none
 */
CERVER_EXPORT const void *http_request_get_decoded_data (
	const HttpRequest *http_request
);

/**
 * @brief Sets the decoded data of a request.
 *
 * @param[in,out] http_request the request
 * @param[in] decoded_data the data
 */
CERVER_EXPORT void http_request_set_decoded_data (
	HttpRequest *http_request, void *decoded_data
);

/**
 * @brief Sets how the decoded data of a request is released.
 *
 * @param[in,out] http_request the request
 * @param[in] delete_decoded_data releases the data, NULL to keep it
 */
CERVER_EXPORT void http_request_set_delete_decoded_data (
	HttpRequest *http_request, void (*delete_decoded_data)(void *)
);

/**
 * @brief Releases the decoded data of a request with free ().
 *
 * @param[in,out] http_request the request
 */
CERVER_EXPORT void http_request_set_default_delete_decoded_data (
	HttpRequest *http_request
);

/**
 * @brief Returns the custom data of a request, that the application can set and read at any time.
 *
 * @param[in] http_request the request
 * @return the data, NULL if it has none
 */
CERVER_EXPORT const void *http_request_get_custom_data (
	const HttpRequest *http_request
);

/**
 * @brief Sets the custom data of a request.
 *
 * @param[in,out] http_request the request
 * @param[in] custom_data the data
 */
CERVER_EXPORT void http_request_set_custom_data (
	HttpRequest *http_request, void *custom_data
);

/**
 * @brief Sets how the custom data of a request is released.
 *
 * @param[in,out] http_request the request
 * @param[in] delete_custom_data releases the data, NULL to keep it
 */
CERVER_EXPORT void http_request_set_delete_custom_data (
	HttpRequest *http_request, void (*delete_custom_data)(void *)
);

/**
 * @brief Releases the custom data of a request with free ().
 *
 * @param[in,out] http_request the request
 */
CERVER_EXPORT void http_request_set_default_delete_custom_data (
	HttpRequest *http_request
);

/**
 * @brief Returns the body of a request that is not multipart.
 *
 * @param[in] http_request the request
 * @return the body, NULL if it has none
 */
CERVER_EXPORT const String *http_request_get_body (
	const HttpRequest *http_request
);

/**
 * @brief Returns the part that is being received, for the uploads generators.
 *
 * @param[in] http_request the request
 * @return the part, NULL if there is none
 */
CERVER_EXPORT const MultiPart *http_request_get_current_mpart (
	const HttpRequest *http_request
);

/**
 * @brief Returns how many parts of a request are files.
 *
 * @param[in] http_request the request
 * @return the files
 */
CERVER_EXPORT unsigned int http_request_get_n_files (
	const HttpRequest *http_request
);

/**
 * @brief Returns how many parts of a request are values.
 *
 * @param[in] http_request the request
 * @return the values
 */
CERVER_EXPORT unsigned int http_request_get_n_values (
	const HttpRequest *http_request
);

/**
 * @brief Returns the length that the directory of the uploads of a request needed.
 *
 * @param[in] http_request the request
 * @return the length, see http_request_set_dirname ()
 */
CERVER_EXPORT int http_request_get_dirname_len (
	const HttpRequest *http_request
);

/**
 * @brief Returns the directory of the uploads of a request, generated by the uploads dirname generator.
 *
 * @param[in] http_request the request
 * @return the directory, empty if it has none
 */
CERVER_EXPORT const char *http_request_get_dirname (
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
 */
CERVER_PUBLIC void http_request_set_dirname (
	const HttpRequest *http_request, const char *format, ...
) CERVER_PRINTF_FORMAT (2, 3);

/**
 * @brief Returns the values of a x-www-form-urlencoded body.
 *
 * @param[in] http_request the request
 * @return the list of KeyValuePair, NULL if it has none or if one of its pairs could not be allocated
 * @note The list is created the first time that it is asked for, like the one of http_request_get_query_params ();
 * http_request_body_get_value () does not allocate.
 */
CERVER_EXPORT const DoubleList *http_request_get_body_values (
	const HttpRequest *http_request
);

/**
 * @brief Logs the known headers that a request has.
 *
 * @param[in] http_request the request, NULL prints nothing
 */
CERVER_PUBLIC void http_request_headers_print (
	const HttpRequest *http_request
);

/**
 * @brief Logs every known header, with "NULL" for the ones that the request does not have.
 *
 * @param[in] http_request the request, NULL prints nothing
 */
CERVER_PUBLIC void http_request_headers_print_full (
	const HttpRequest *http_request
);

/**
 * @brief Prints the query params of a request to stdout.
 *
 * @param[in] http_request the request, NULL prints nothing
 */
CERVER_PUBLIC void http_request_query_params_print (
	const HttpRequest *http_request
);

/**
 * @brief Returns the value of a query param of a request.
 *
 * @param[in] http_request the request
 * @param[in] key the key
 * @return the value, NULL for a NULL argument, a request without query params or a missing key
 */
CERVER_EXPORT const String *http_request_query_params_get_value (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Returns the part of a request with a name.
 *
 * @param[in] http_request the request
 * @param[in] key the name of the part
 * @return the part, that must not be deleted; NULL for a NULL argument or a missing part
 */
CERVER_EXPORT const MultiPart *http_request_multi_parts_get (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Returns the value of the part of a request with a name.
 *
 * @param[in] http_request the request
 * @param[in] key the name of the part
 * @return the value, that must not be deleted; NULL for a NULL argument or a missing part
 */
CERVER_EXPORT const char *http_request_multi_parts_get_value (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Returns the sanitized original filename of the part of a request with a name.
 *
 * @param[in] http_request the request
 * @param[in] key the name of the part
 * @return the filename, that must not be deleted; NULL for a NULL argument or a missing part
 */
CERVER_EXPORT const char *http_request_multi_parts_get_filename (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Returns the saved filename of the part of a request with a name.
 *
 * @param[in] http_request the request
 * @param[in] key the name of the part
 * @return the saved filename, that must not be deleted; NULL for a NULL argument or a missing part
 */
CERVER_EXPORT const char *http_request_multi_parts_get_saved_filename (
	const HttpRequest *http_request, const char *key
);

/**
 * @brief Starts the iterator of the parts of a request.
 *
 * @param[in] http_request the request
 * @return true when the request has parts, false otherwise
 */
CERVER_EXPORT bool http_request_multi_parts_iter_start (
	const HttpRequest *http_request
);

/**
 * @brief Returns the next part of the iterator.
 *
 * @param[in] http_request the request
 * @return the part, NULL after the last one
 */
CERVER_EXPORT const MultiPart *http_request_multi_parts_iter_get_next (
	const HttpRequest *http_request
);

/**
 * @brief Returns the sanitized original filenames of the parts of a request.
 *
 * @param[in] http_request the request
 * @return a new list of the filenames, that belong to the parts; deleted with
 * http_request_multi_parts_all_filenames_delete (); NULL for a NULL request or one without parts
 */
CERVER_EXPORT DoubleList *http_request_multi_parts_get_all_filenames (
	const HttpRequest *http_request
);

/**
 * @brief Returns the saved filenames of the parts of a request.
 *
 * @param[in] http_request the request
 * @return a new list of the saved filenames, that belong to the parts; deleted with
 * http_request_multi_parts_all_filenames_delete (); NULL for a NULL request or one without parts
 */
CERVER_EXPORT DoubleList *http_request_multi_parts_get_all_saved_filenames (
	const HttpRequest *http_request
);

/**
 * @brief Deletes a list of http_request_multi_parts_get_all_filenames () or
 * http_request_multi_parts_get_all_saved_filenames (), without the filenames.
 *
 * @param[in] all_filenames the list, it can be NULL
 */
CERVER_EXPORT void http_request_multi_parts_all_filenames_delete (
	DoubleList *all_filenames
);

/**
 * @brief Keeps the uploaded files of a request when it ends.
 *
 * Without it they are deleted when the cerver deletes the uploads when they are done
 * (http_cerver_set_uploads_delete_when_done ()), and when a before middleware stops their request: its handler
 * never got them, and the middleware that wants them calls this before it returns HTTP_MIDDLEWARE_RESULT_STOP.
 *
 * @param[in,out] http_request the request, NULL is ignored
 */
CERVER_EXPORT void http_request_multi_part_keep_files (
	HttpRequest *http_request
);

/**
 * @brief Removes every saved file of the parts of a request, except the ones that were moved.
 *
 * @param[in] http_request the request, NULL is ignored
 */
CERVER_PUBLIC void http_request_multi_part_discard_files (
	const HttpRequest *http_request
);

/**
 * @brief Prints the parts of a request to stdout.
 *
 * @param[in] http_request the request, NULL prints nothing
 */
CERVER_PUBLIC void http_request_multi_parts_print (
	const HttpRequest *http_request
);

/**
 * @brief Prints the files of the parts of a request to stdout.
 *
 * @param[in] http_request the request, NULL prints nothing
 */
CERVER_PUBLIC void http_request_multi_parts_files_print (
	const HttpRequest *http_request
);

/**
 * @brief Returns the value of a key of the x-www-form-urlencoded body of a request.
 *
 * @param[in] http_request the request
 * @param[in] key the key
 * @return the value, that must not be deleted; NULL for a missing key or a request without body values
 */
CERVER_EXPORT const String *http_request_body_get_value (
	const HttpRequest *http_request, const char *key
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
