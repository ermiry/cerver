/**
 * @file cerver/http/http2/headers.h
 * @brief The header fields of the messages of HTTP/2 (RFC 9113 section 8): what makes the fields of a request
 * valid, and how the status and the headers of a response become a header block.
 */

#ifndef _CERVER_HTTP_HTTP2_HEADERS_H_
#define _CERVER_HTTP_HTTP2_HEADERS_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/hpack.h"

/**
 * @defgroup http_http2_headers Headers
 * @ingroup http_http2
 * @brief The fields of a request and of a response of HTTP/2.
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of what makes the fields of a message malformed (RFC 9113 section 8.1.1): the number,
 * the name, the string and the description of each error. A malformed message is a PROTOCOL_ERROR of its stream.
 *
 * @since 3.0b-22
 */
#define HTTP2_FIELDS_ERROR_MAP(XX)																					\
	XX(0,	NONE,				None,				No error)															\
	XX(1,	NAME,				Name,				A name is empty or has an upper case letter or a byte that is not valid)	\
	XX(2,	VALUE,				Value,				A value has a CR or LF or NUL or starts or ends with a space)		\
	XX(3,	PSEUDO_UNKNOWN,		Pseudo Unknown,		A pseudo-header is not one of its message)							\
	XX(4,	PSEUDO_REPEATED,	Pseudo Repeated,	A pseudo-header is repeated)										\
	XX(5,	PSEUDO_LATE,		Pseudo Late,		A pseudo-header comes after a regular field)						\
	XX(6,	PSEUDO_MISSING,		Pseudo Missing,		A pseudo-header that the message needs is missing or empty)		\
	XX(7,	PSEUDO_FORBIDDEN,	Pseudo Forbidden,	A pseudo-header that the method does not take is present)			\
	XX(8,	CONNECTION,			Connection,			A field of a connection of HTTP/1.1 is present)						\
	XX(9,	TE,					TE,					The TE field has a value other than trailers)						\
	XX(10,	CONTENT_LENGTH,		Content Length,		The content-length is not a number or is repeated with another value)	\
	XX(11,	STATUS,				Status,				The status is not a number of three digits from 100)

/**
 * @brief An error of the fields of a request, one `HTTP2_FIELDS_ERROR_<name>` for each row of
 * #HTTP2_FIELDS_ERROR_MAP.
 *
 * @since 3.0b-22
 */
typedef enum Http2FieldsError {

	#define XX(num, name, string, description) HTTP2_FIELDS_ERROR_##name = num,
	HTTP2_FIELDS_ERROR_MAP (XX)
	#undef XX

} Http2FieldsError;

/**
 * @brief Returns the string of an error of the fields of a request.
 *
 * @param[in] error the error
 * @return the string of its row in #HTTP2_FIELDS_ERROR_MAP, or "Undefined" for a value out of the table; a static
 * string that must not be freed
 * @since 3.0b-22
 */
CERVER_PUBLIC const char *http2_fields_error_to_string (
	const Http2FieldsError error
);

/**
 * @brief Returns the description of an error of the fields of a request.
 *
 * @param[in] error the error
 * @return the description of its row in #HTTP2_FIELDS_ERROR_MAP, or "Undefined" for a value out of the table; a
 * static string that must not be freed
 * @since 3.0b-22
 */
CERVER_PUBLIC const char *http2_fields_error_description (
	const Http2FieldsError error
);

/**
 * @brief The X-macro table of what a field of a request is: the number, the name and the string of each kind. The
 * pseudo-headers are the ones of RFC 9113 section 8.3.1 and the `:protocol` of RFC 8441 section 4.
 *
 * @since 3.0b-22
 */
#define HTTP2_FIELD_KIND_MAP(XX)					\
	XX(0,	REGULAR,	Regular)					\
	XX(1,	METHOD,		Method)						\
	XX(2,	SCHEME,		Scheme)						\
	XX(3,	AUTHORITY,	Authority)					\
	XX(4,	PATH,		Path)						\
	XX(5,	PROTOCOL,	Protocol)

/**
 * @brief The kind of a field of a request, one `HTTP2_FIELD_KIND_<name>` for each row of #HTTP2_FIELD_KIND_MAP.
 *
 * @since 3.0b-22
 */
typedef enum Http2FieldKind {

	#define XX(num, name, string) HTTP2_FIELD_KIND_##name = num,
	HTTP2_FIELD_KIND_MAP (XX)
	#undef XX

} Http2FieldKind;

/** @brief The kinds of #HTTP2_FIELD_KIND_MAP. */
#define HTTP2_FIELD_KINDS						6

/**
 * @brief What the fields of a request said so far, to check each one against the ones before it.
 *
 * @since 3.0b-22
 */
typedef struct Http2RequestFields {

	/** @brief The pseudo-headers that were found, by their kind. */
	bool found[HTTP2_FIELD_KINDS];

	/** @brief A regular field was found: a pseudo-header can not follow. */
	bool regular;

	/** @brief The method is CONNECT. */
	bool connect;

	/** @brief The request has a content-length. */
	bool has_content_length;
	/** @brief The value of its content-length. */
	u64 content_length;

	/** @brief The fields that were checked. */
	unsigned int count;

} Http2RequestFields;

/**
 * @brief Starts the check of the fields of a request.
 *
 * @param[out] fields the state of the check
 * @since 3.0b-22
 */
CERVER_PUBLIC void http2_request_fields_init (Http2RequestFields *fields);

/**
 * @brief Checks the next field of a request, in the order of its header block (RFC 9113 sections 8.2 and 8.3):
 * its name in lower case and its value without the bytes that end a line of HTTP/1.1, the pseudo-headers of a
 * request once each and before the regular fields, no field of a connection of HTTP/1.1 (`connection`,
 * `proxy-connection`, `keep-alive`, `transfer-encoding`, `upgrade`), a `te` that is only `trailers`, and a
 * `content-length` that is a number.
 *
 * @param[in,out] fields the state of the check
 * @param[in] field the field, as its decoder gave it
 * @param[out] kind what the field is; it can be NULL
 * @return HTTP2_FIELDS_ERROR_NONE for a field that is valid, its error otherwise: the request is malformed
 * @since 3.0b-22
 */
CERVER_PUBLIC Http2FieldsError http2_request_fields_check (
	Http2RequestFields *fields, const Http2HpackField *field, Http2FieldKind *kind
);

/**
 * @brief Ends the check of the fields of a request: the pseudo-headers that its method needs (RFC 9113 sections
 * 8.3.1 and 8.5, RFC 8441 section 4).
 *
 * A request has `:method`, `:scheme` and a `:path` that is not empty. A CONNECT request has `:method` and
 * `:authority` and neither `:scheme` nor `:path`; the extended one, with `:protocol`, has all of them. `:protocol`
 * is only of a CONNECT request, and only when the cerver said that it takes it.
 *
 * @param[in] fields the state of the check, after its last field
 * @param[in] connect_protocol the cerver sent SETTINGS_ENABLE_CONNECT_PROTOCOL
 * @retval HTTP2_FIELDS_ERROR_NONE the request has its pseudo-headers
 * @retval HTTP2_FIELDS_ERROR_PSEUDO_MISSING one that it needs is missing
 * @retval HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN one that it can not have is present
 * @since 3.0b-22
 */
CERVER_PUBLIC Http2FieldsError http2_request_fields_end (
	const Http2RequestFields *fields, const bool connect_protocol
);

/**
 * @brief Checks a field of the trailers of a request: a regular field, never a pseudo-header (RFC 9113 section
 * 8.1), with the rules of the names, the values and the fields of a connection of http2_request_fields_check ().
 *
 * @param[in] field the field
 * @return HTTP2_FIELDS_ERROR_NONE for a field that is valid, its error otherwise
 * @since 3.0b-22
 */
CERVER_PUBLIC Http2FieldsError http2_trailer_field_check (
	const Http2HpackField *field
);

/**
 * @brief What the fields of the head of a response said so far, to check each one against the ones before it.
 *
 * @since 3.0b-25
 */
typedef struct Http2ResponseFields {

	/** @brief The value of its `:status`, 0 until it is found. */
	unsigned int status;

	/** @brief A regular field was found: the `:status` can not follow. */
	bool regular;

	/** @brief The response has a content-length. */
	bool has_content_length;
	/** @brief The value of its content-length. */
	u64 content_length;

	/** @brief The fields that were checked. */
	unsigned int count;

} Http2ResponseFields;

/**
 * @brief Starts the check of the fields of the head of a response.
 *
 * @param[out] fields the state of the check
 * @since 3.0b-25
 */
CERVER_PUBLIC void http2_response_fields_init (Http2ResponseFields *fields);

/**
 * @brief Checks the next field of the head of a response, in the order of its header block (RFC 9113 sections 8.2
 * and 8.3.2): its `:status` once and before the regular fields, with three digits from 100, no other pseudo-header,
 * and the regular fields with the rules of http2_request_fields_check ().
 *
 * @param[in,out] fields the state of the check
 * @param[in] field the field, as its decoder gave it
 * @return HTTP2_FIELDS_ERROR_NONE for a field that is valid, its error otherwise: the response is malformed
 * @since 3.0b-25
 */
CERVER_PUBLIC Http2FieldsError http2_response_fields_check (
	Http2ResponseFields *fields, const Http2HpackField *field
);

/**
 * @brief Ends the check of the fields of the head of a response: it has its `:status`.
 *
 * @param[in] fields the state of the check, after its last field
 * @retval HTTP2_FIELDS_ERROR_NONE the response has its `:status`
 * @retval HTTP2_FIELDS_ERROR_PSEUDO_MISSING it does not
 * @since 3.0b-25
 */
CERVER_PUBLIC Http2FieldsError http2_response_fields_end (
	const Http2ResponseFields *fields
);

/**
 * @brief Adds a header of a request to the block of an encoder, with its name in lower case.
 *
 * The fields of a connection of HTTP/1.1 are left out, like in http2_response_head_encode (), and so is a `TE` that
 * asks for more than the trailers (RFC 9113 section 8.2.2). A header whose value should not be in a table of the
 * connection is never indexed (RFC 7541 section 7.1.3): `Authorization`, `Proxy-Authorization` and `Cookie`.
 *
 * @param[in,out] encoder the encoder of the connection, after http2_hpack_encoder_begin ()
 * @param[in] name the name of the header, up to #HTTP_HEADER_NAME_MAX bytes
 * @param[in] name_length its length
 * @param[in] value the value of the header; NULL only with a length of 0
 * @param[in] value_length its length
 * @retval 0 the header was added, or it is one that is left out
 * @retval 1 a NULL encoder, a name that is empty or too long, a NULL value with a length, or the block could not
 * grow
 * @since 3.0b-25
 */
CERVER_PUBLIC u8 http2_request_field_encode (
	Http2HpackEncoder *encoder,
	const char *name, const size_t name_length, const char *value, const size_t value_length
);

/**
 * @brief Adds the head of a response to the block of an encoder: its `:status`, and the headers of its lists with
 * their names in lower case, in their order.
 *
 * The fields of a connection of HTTP/1.1 are left out (RFC 9113 section 8.2.2): `Connection`, `Proxy-Connection`,
 * `Keep-Alive`, `Transfer-Encoding` and `Upgrade`. A header whose value should not be in a table of the connection
 * is never indexed (RFC 7541 section 7.1.3): `Set-Cookie`, `Authorization` and `Proxy-Authorization`.
 *
 * @param[in,out] encoder the encoder of the connection, after http2_hpack_encoder_begin ()
 * @param[in] status the status of the response, from 100 to 999
 * @param[in] lists the lists of headers of the response, in the order that they are sent; a NULL one is skipped
 * @param[in] n_lists the number of lists
 * @retval 0 the head was added
 * @retval 1 a NULL encoder, a status out of its range, or the block could not grow
 * @since 3.0b-22
 */
CERVER_PUBLIC u8 http2_response_head_encode (
	Http2HpackEncoder *encoder, const unsigned int status,
	const HttpHeaders *const *lists, const unsigned int n_lists
);

/**
 * @brief Adds the trailers of a response to the block of an encoder: the headers of a list with their names in
 * lower case, in their order, without a `:status` (RFC 9113 section 8.1).
 *
 * The fields of a connection of HTTP/1.1 are left out, like in http2_response_head_encode ().
 *
 * @param[in,out] encoder the encoder of the connection, after http2_hpack_encoder_begin ()
 * @param[in] trailers the trailers of the response
 * @retval 0 the trailers were added
 * @retval 1 a NULL argument, or the block could not grow
 * @since 3.0b-22
 */
CERVER_PUBLIC u8 http2_response_trailers_encode (
	Http2HpackEncoder *encoder, const HttpHeaders *trailers
);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
