/**
 * @file cerver/http/websockets/deflate.h
 * @brief The permessage-deflate extension (RFC 7692): its negotiation and the compression of the messages.
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_DEFLATE_H_
#define _CERVER_HTTP_WEBSOCKETS_DEFLATE_H_

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/websockets/codes.h"

/**
 * @defgroup http_websockets_deflate Compression
 * @ingroup http_websockets
 * @brief permessage-deflate, over the compression of cerver (cerver/compression/compression.h), or over zlib
 * when cerver was built with it (ZLIB=1).
 * @{
 */

/**
 * @brief The most bytes that zlib takes in a call: a larger message is sent without compression, and with zlib a
 * larger piece of a stream or of a message that is received is an error.
 */
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX				((size_t) UINT_MAX)

/** @brief The name of the extension (RFC 7692). */
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_NAME					"permessage-deflate"

/** @brief The smallest LZ77 window of the extension, 2^8 bytes. */
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_WINDOW_BITS			8

/** @brief The largest LZ77 window of the extension, 2^15 bytes. */
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_MAX_WINDOW_BITS			15

/**
 * @brief The smallest window of the compressor of cerver when it is built with zlib, that does not compress raw
 * deflate with a window of 2^8 (it takes 2^9): a peer that asks for it is declined. The compressor of cerver takes
 * #CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_WINDOW_BITS.
 */
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_MIN_COMPRESSION_BITS	9

/** @brief The default compression level. */
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_DEFAULT_LEVEL			6

/** @brief The default memory level. */
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_DEFAULT_MEMORY_LEVEL	8

/** @brief The default size of the smallest message that is compressed, a smaller one is sent without compression. */
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_DEFAULT_MIN_SIZE		(1 << 7)

/** @brief The size of a header value with every parameter of the extension. */
#define CERVER_HTTP_WEB_SOCKET_DEFLATE_HEADER_SIZE				(1 << 8)

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The memory that the compressions of some connections can take, and the one that they took.
 *
 * @since 3.0b-18
 */
typedef struct CerverHttpWebSocketDeflateBudget CerverHttpWebSocketDeflateBudget;

/**
 * @brief How cerver wants to use the extension, in the server or in the client.
 */
typedef struct CerverHttpWebSocketDeflateOptions {

	/** @brief The extension is only offered or accepted when it is enabled. */
	bool enabled;

	/** @brief The compression level, 0 to 9; -1 is the default one. */
	int level;

	/** @brief The memory level, 1 to 9: the size of the hash of the compressor and of its blocks. */
	int memory_level;

	/** @brief The most window bits that the compressor of cerver uses. */
	u8 window_bits;

	/**
	 * @brief Asks the peer to reset its compressor after each message, and resets the one of cerver too, so both
	 * sides keep less memory.
	 */
	bool no_context_takeover;

	/** @brief The messages smaller than this are sent without compression. */
	size_t min_size;
	/**
	 * @brief The budget that the compressions that are created with these options take their memory from, NULL
	 * for none; it is not owned by the options.
	 *
	 * @since 3.0b-18
	 */
	CerverHttpWebSocketDeflateBudget *budget;

} CerverHttpWebSocketDeflateOptions;

/**
 * @brief Sets the default options: disabled, with the default levels, the largest window and
 * #CERVER_HTTP_WEB_SOCKET_DEFLATE_DEFAULT_MIN_SIZE.
 *
 * @param[out] options the options, they can be NULL
 * @since 3.0b-21 (it was http_web_socket_deflate_options_init ())
 */
CERVER_PUBLIC void cerver_http_web_socket_deflate_options_init (
	CerverHttpWebSocketDeflateOptions *options
);

/**
 * @brief Returns whether cerver can compress: always, with its own compression or with zlib.
 *
 * @return true
 * @since 3.0b-21 (it was http_web_socket_deflate_available ())
 */
CERVER_PUBLIC bool cerver_http_web_socket_deflate_available (void);

/**
 * @brief Creates a budget for the memory of the compressions of some connections.
 *
 * When the compression of a new connection does not fit in what is left of the budget, the server answers its
 * offer with the parameters that take the least memory (no side keeps its context between two messages, and both
 * compress with a small window), and when it does not fit either the offer is declined, so the connection goes on
 * without compression. The connections that were already accepted are not touched. The budget is not exact:
 * the output of a compression grows with its messages and is not counted, and connections that are accepted at
 * the same time can pass the limit by their own cost. Only the server decides with it; the compressions of a
 * client are counted too.
 *
 * @param[in] limit the bytes, 0 is no limit
 * @return the new budget, released with cerver_http_web_socket_deflate_budget_delete (); NULL if it could not be allocated
 * @since 3.0b-18
 */
CERVER_PUBLIC CerverHttpWebSocketDeflateBudget *cerver_http_web_socket_deflate_budget_create (const size_t limit);

/**
 * @brief Releases the reference of the owner of a budget: its memory is released with the last compression that
 * was created with it.
 *
 * @param[in] budget the budget, it can be NULL
 * @warning It is called when no options with the budget are going to be used again to negotiate or to create a
 * compression.
 * @since 3.0b-18
 */
CERVER_PUBLIC void cerver_http_web_socket_deflate_budget_delete (CerverHttpWebSocketDeflateBudget *budget);

/**
 * @brief Sets the limit of a budget, for the connections that are accepted from now on.
 *
 * @param[in,out] budget the budget, it can be NULL
 * @param[in] limit the bytes, 0 is no limit
 * @threadsafety It can be called from any thread.
 * @since 3.0b-18
 */
CERVER_PUBLIC void cerver_http_web_socket_deflate_budget_set_limit (
	CerverHttpWebSocketDeflateBudget *budget, const size_t limit
);

/**
 * @brief Returns the limit of a budget.
 *
 * @param[in] budget the budget
 * @return the bytes, 0 for no limit or for a NULL budget
 * @since 3.0b-18
 */
CERVER_PUBLIC size_t cerver_http_web_socket_deflate_budget_limit (const CerverHttpWebSocketDeflateBudget *budget);

/**
 * @brief Returns the memory that the compressions that were created with a budget took from it.
 *
 * @param[in] budget the budget
 * @return the bytes, 0 for a NULL budget
 * @since 3.0b-18
 */
CERVER_PUBLIC size_t cerver_http_web_socket_deflate_budget_used (const CerverHttpWebSocketDeflateBudget *budget);

/**
 * @brief The parameters that were agreed for a connection.
 */
typedef struct CerverHttpWebSocketDeflateParameters {

	/** @brief The server resets its compressor after each message. */
	bool server_no_context_takeover;
	/** @brief The client resets its compressor after each message. */
	bool client_no_context_takeover;

	/** @brief The window bits of the compressor of the server, 15 when they were not limited. */
	u8 server_max_window_bits;
	/** @brief The window bits of the compressor of the client, 15 when they were not limited. */
	u8 client_max_window_bits;

	/** @brief The response says client_max_window_bits (only when the offer had it). */
	bool client_max_window_bits_set;

	/** @brief The response says server_max_window_bits. */
	bool server_max_window_bits_set;

} CerverHttpWebSocketDeflateParameters;

/**
 * @brief The server takes the first permessage-deflate offer of a Sec-WebSocket-Extensions value that is valid and
 * that it can use; the others are declined.
 *
 * @param[in] offers the value of the header of the request
 * @param[in] length the length of the value
 * @param[in] options the options of the server
 * @param[out] parameters the parameters of the offer that was accepted
 * @return true when an offer was accepted; false for a NULL argument, disabled options, or when no offer fits
 * in the budget of the options
 * @since 3.0b-21 (it was http_web_socket_deflate_negotiate ())
 */
CERVER_PUBLIC bool cerver_http_web_socket_deflate_negotiate (
	const char *offers, const size_t length,
	const CerverHttpWebSocketDeflateOptions *options,
	CerverHttpWebSocketDeflateParameters *parameters
);

/**
 * @brief Writes the value of the Sec-WebSocket-Extensions header of the response.
 *
 * @param[in] parameters the parameters that were agreed
 * @param[out] value where the value is written
 * @param[in] size the size of value
 * @return the length of the value, 0 for a NULL argument or when it does not fit
 * @since 3.0b-21 (it was http_web_socket_deflate_response ())
 */
CERVER_PUBLIC size_t cerver_http_web_socket_deflate_response (
	const CerverHttpWebSocketDeflateParameters *parameters,
	char *value, const size_t size
);

/**
 * @brief Writes the offer of a client.
 *
 * @param[in] options the options of the client
 * @param[out] value where the offer is written
 * @param[in] size the size of value
 * @return the length of the offer, 0 for a NULL argument or when it does not fit
 * @since 3.0b-21 (it was http_web_socket_deflate_offer ())
 */
CERVER_PUBLIC size_t cerver_http_web_socket_deflate_offer (
	const CerverHttpWebSocketDeflateOptions *options,
	char *value, const size_t size
);

/**
 * @brief The client validates the Sec-WebSocket-Extensions value of the response to its offer: a single
 * permessage-deflate with parameters that it can use.
 *
 * @param[in] value the value of the header of the response
 * @param[in] length the length of the value
 * @param[in] options the options of the client
 * @param[out] parameters the parameters of the response
 * @return true when the response is valid; false for a NULL argument or disabled options
 * @since 3.0b-21 (it was http_web_socket_deflate_accept ())
 */
CERVER_PUBLIC bool cerver_http_web_socket_deflate_accept (
	const char *value, const size_t length,
	const CerverHttpWebSocketDeflateOptions *options,
	CerverHttpWebSocketDeflateParameters *parameters
);

/**
 * @brief The compressor and the decompressor of a connection.
 */
typedef struct CerverHttpWebSocketDeflate {

	/** @brief The role of this side. */
	CerverHttpWebSocketRole role;

	/** @brief The parameters that were agreed. */
	CerverHttpWebSocketDeflateParameters parameters;

	/** @brief The compression level. */
	int level;
	/** @brief The memory level. */
	int memory_level;
	/** @brief The messages smaller than this are sent without compression. */
	size_t min_size;

	/**
	 * @brief The compressor (a CerverDeflate, or a stream of zlib), NULL until it is first used and, when it
	 * does not keep its context, between two messages.
	 */
	void *compressor;
	/**
	 * @brief The decompressor (a CerverInflate, or a stream of zlib), NULL until it is first used and, when the
	 * peer does not keep its context, between two messages.
	 */
	void *decompressor;

	/** @brief The output of the compressor, valid until its next call. */
	u8 *output;
	/** @brief The bytes of the output. */
	size_t output_size;
	/** @brief The size of the buffer of the output. */
	size_t output_capacity;

	/** @brief The output of the decompressor before it is given to the sink. */
	u8 *chunk;
	/** @brief The size of the buffer of the decompressor. */
	size_t chunk_size;

	/**
	 * @brief The last thing that the inflater took was a last block (BFINAL): it started again with its window and
	 * a message can end there without its tail.
	 */
	bool ended;

} CerverHttpWebSocketDeflate;

/**
 * @brief Returns the memory that the compression of a connection is counted with in a budget: its compressor,
 * its decompressor and their first buffers, with the windows that were agreed.
 *
 * @param[in] role the role of this side
 * @param[in] parameters the parameters that were agreed
 * @param[in] options the options, for their memory level
 * @return the bytes, an estimate (with zlib, of the same windows in the compression of cerver); 0 for a NULL
 * argument
 * @since 3.0b-18
 */
CERVER_PUBLIC size_t cerver_http_web_socket_deflate_cost (
	const CerverHttpWebSocketRole role,
	const CerverHttpWebSocketDeflateParameters *parameters,
	const CerverHttpWebSocketDeflateOptions *options
);

/**
 * @brief Creates the compressor and the decompressor of a connection; their states are created when they are
 * first used, and its cost is taken from the budget of the options now.
 *
 * The decompressor takes the window of the compressor of the peer only when the response has it, and the largest
 * one otherwise (RFC 7692 section 7.2.2).
 *
 * @param[in] role the role of this side
 * @param[in] parameters the parameters that were agreed, copied
 * @param[in] options the options, their levels and min size are copied
 * @return the new compression, released with cerver_http_web_socket_deflate_delete (); NULL for a NULL argument or if it
 * could not be allocated
 * @since 3.0b-21 (it was http_web_socket_deflate_create ())
 */
CERVER_PUBLIC CerverHttpWebSocketDeflate *cerver_http_web_socket_deflate_create (
	const CerverHttpWebSocketRole role,
	const CerverHttpWebSocketDeflateParameters *parameters,
	const CerverHttpWebSocketDeflateOptions *options
);

/**
 * @brief Releases a compression, its states and its buffers, and gives its cost back to its budget.
 *
 * @param[in] deflate the compression, it can be NULL
 * @warning Only a compression that cerver_http_web_socket_deflate_create () returned.
 * @since 3.0b-21 (it was http_web_socket_deflate_delete ())
 */
CERVER_PUBLIC void cerver_http_web_socket_deflate_delete (CerverHttpWebSocketDeflate *deflate);

/**
 * @brief Returns the most bytes that the output of a whole message takes, in one call of
 * cerver_http_web_socket_deflate_compress () or in several until its end.
 *
 * @param[in] deflate the compression
 * @param[in] size the bytes of the whole message
 * @return the most bytes of its output; 0 for a NULL compression
 * @warning It is not the bound of a call that does not end the message: the compressor can keep bytes for the
 * next one.
 * @since 3.0b-18
 */
CERVER_PUBLIC size_t cerver_http_web_socket_deflate_bound (const CerverHttpWebSocketDeflate *deflate, const size_t size);

/**
 * @brief Compresses the next bytes of a message.
 *
 * The output does not have the tail 00 00 FF FF at its end; after the message, a compressor that does not keep
 * its context (no context takeover) starts again from zero.
 *
 * @param[in,out] deflate the compression
 * @param[in] data the bytes, NULL only when size is 0
 * @param[in] size the number of bytes; with zlib, up to #CERVER_HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX
 * @param[in] end true with the last bytes of the message
 * @param[out] output the compressed bytes, valid until the next call
 * @param[out] output_size the number of compressed bytes
 * @retval 0 the bytes were compressed
 * @retval 1 a NULL argument, a level or a memory level out of range, a size out of range with zlib, or the
 * compressor could not be allocated
 * @since 3.0b-21 (it was http_web_socket_deflate_compress ())
 */
CERVER_PUBLIC u8 cerver_http_web_socket_deflate_compress (
	CerverHttpWebSocketDeflate *deflate,
	const void *data, const size_t size, const bool end,
	const u8 **output, size_t *output_size
);

/** @brief A result of cerver_http_web_socket_deflate_decompress (): the stream is not valid. */
#define CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID					1

/** @brief A result of cerver_http_web_socket_deflate_decompress (): the sink stopped it. */
#define CERVER_HTTP_WEB_SOCKET_INFLATE_STOPPED					2

/**
 * @brief A result of cerver_http_web_socket_deflate_decompress (): the decompressor failed (its memory), it is not
 * an error of the peer.
 */
#define CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED					3

/**
 * @brief Receives the decompressed bytes; it returns 0 to continue.
 */
typedef int (*CerverHttpWebSocketInflateSink)(void *data, const u8 *bytes, size_t size);

/**
 * @brief Decompresses the next bytes of a message; every decompressed piece goes to the sink, that can stop it.
 *
 * A block with BFINAL does not end the message (RFC 7692 section 7.2.3.4), other blocks can follow it, and a
 * message that ends inside a block is not valid. A distance that is bigger than the window that the peer agreed
 * to is not valid.
 *
 * @param[in,out] deflate the compression
 * @param[in] data the compressed bytes
 * @param[in] size the number of bytes
 * @param[in] end true with the last bytes of the message
 * @param[in] sink the method that receives the decompressed bytes
 * @param[in] sink_data the data of the sink
 * @retval 0 the bytes were decompressed
 * @retval CERVER_HTTP_WEB_SOCKET_INFLATE_INVALID the stream is not valid
 * @retval CERVER_HTTP_WEB_SOCKET_INFLATE_STOPPED the sink stopped it
 * @retval CERVER_HTTP_WEB_SOCKET_INFLATE_FAILED the decompressor failed: its memory, or a NULL argument
 * @warning The decompressed bytes have no limit here: the sink counts what it receives and stops a message that
 * is too big, as the receiver of a connection does.
 * @since 3.0b-21 (it was http_web_socket_deflate_decompress ())
 */
CERVER_PUBLIC u8 cerver_http_web_socket_deflate_decompress (
	CerverHttpWebSocketDeflate *deflate,
	const u8 *data, const size_t size, const bool end,
	CerverHttpWebSocketInflateSink sink, void *sink_data
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
