/**
 * @internal
 * @file cerver/http/requests/multipart.h
 * @brief The parts of a multipart body, their files and their values (cerver/http/parser/multipart.h reads the body).
 * A handler reads them with the methods of a CerverHttpPart of cerver/http/requests/request.h.
 */

#ifndef _CERVER_HTTP_MULTIPART_H_
#define _CERVER_HTTP_MULTIPART_H_

#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>

#include "cerver/types/string.h"

#include "cerver/collections/dlist.h"

#include "cerver/config.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/headers/header.h"

/**
 * @defgroup http_multipart Multipart
 * @ingroup http_requests
 * @brief The parts of a multipart/form-data body.
 *
 * The getters of a part take a part that is not NULL.
 * @{
 */

/** @brief The size of the boundary of a body, with its leading "--" and its terminator. */
#define HTTP_MULTI_PART_BOUNDARY_MAX_SIZE				128
/**
 * @brief The size of the id of a boundary of WebKit.
 *
 * @note cerver does not use it.
 */
#define HTTP_MULTI_PART_WEBKIT_BOUNDARY_ID_SIZE			16

/**
 * @brief The size of a temporary header of a part.
 *
 * @note cerver does not use it.
 */
#define HTTP_MULTI_PART_TEMP_HEADER_SIZE				32

/** @brief The size of the directory of the uploads of a request, with the uploads path. */
#define HTTP_MULTI_PART_DIRNAME_SIZE					1024
/** @brief The size of the filename that a generator gives to a part. */
#define HTTP_MULTI_PART_GENERATED_FILENAME_SIZE			512
/** @brief The size of the path where the file of a part is saved. */
#define HTTP_MULTI_PART_SAVED_FILENAME_SIZE				1024
/**
 * @brief The bytes that a header value, the filename or the value of a part take in the arena of its request the
 * first time; they double each time that they do not fit.
 *
 * @since 3.0b-16
 */
#define HTTP_MULTI_PART_TEXT_INITIAL_SIZE				64

/** @brief The size of the destination that http_multi_part_move_file_generate_destination () generates. */
#define HTTP_MULTI_PART_GENERATED_DESTINATION_SIZE		512

/** @brief The numbers that are tried when a saved filename already exists ("name-1.png", ...). */
#define HTTP_MULTI_PART_FILENAME_NUMBERS				(1 << 6)

/** @brief The room of the number that is added to a saved name that already exists ("-64"), with its '\0'. */
#define HTTP_MULTI_PART_FILENAME_NUMBER_SIZE			4

/**
 * @brief The max bytes of the name of a saved file, without its directories: what the file system takes, without the
 * room of the number that is added to a name that already exists.
 */
#define HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE				(NAME_MAX - HTTP_MULTI_PART_FILENAME_NUMBER_SIZE)

/** @brief The longest extension, with its dot, that a saved name that is cut keeps. */
#define HTTP_MULTI_PART_SAVED_EXTENSION_MAX_SIZE		16

/** @brief The name of a file whose name is empty after it was sanitized, or that refers to a directory. */
#define HTTP_MULTI_PART_DEFAULT_FILENAME				"file"

struct Arena;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief What a part has: a file or a value.
 */
typedef enum MultiPartType {

	/** @brief The headers of the part have not been read. */
	MULTI_PART_TYPE_NONE						= 0,
	/** @brief A file. */
	MULTI_PART_TYPE_FILE						= 1,
	/** @brief A value. */
	MULTI_PART_TYPE_VALUE						= 2

} MultiPartType;

/**
 * @brief The headers of a part that are kept.
 */
typedef enum MultiPartHeader {

	/** @brief Content-Disposition. */
	MULTI_PART_HEADER_CONTENT_DISPOSITION		= 0,
	/** @brief Content-Length. */
	MULTI_PART_HEADER_CONTENT_LENGTH			= 1,
	/** @brief Content-Type. */
	MULTI_PART_HEADER_CONTENT_TYPE				= 2,

	/** @brief Any other header, that is not kept. */
	MULTI_PART_HEADER_INVALID					= 4

} MultiPartHeader;

/** @brief The headers of a part. */
#define MULTI_PART_HEADERS_SIZE					4

/**
 * @brief The value of a header of a part, in the arena of its request: it grows to take the whole value, only
 * limited by the max request size.
 *
 * @since 3.0b-16
 */
typedef struct MultiPartHeaderValue {

	/** @brief The bytes of the value, with a '\0' after them; NULL until a byte is added. */
	char *value;
	/** @brief The bytes in #value. */
	int len;
	/** @brief The bytes that #value can take, its '\0' included. */
	int size;

} MultiPartHeaderValue;

/**
 * @brief A part of a multipart body.
 */
struct _MultiPart {

	/** @brief What the part has. */
	MultiPartType type;

	/** @brief The header whose value is being received. */
	MultiPartHeader next_header;
	/** @brief The headers of the part, by MultiPartHeader, in the arena of its request. */
	MultiPartHeaderValue headers[MULTI_PART_HEADERS_SIZE];

	/** @brief The name of the header that is being received. */
	HttpHeader temp_header;

	/** @brief The params of its Content-Disposition, as key value pairs. */
	DoubleList *params;

	/** @brief The name of the part, taken from #params; it must not be deleted. */
	const String *name;
	/** @brief The filename as the client sent it, taken from #params; it must not be deleted. */
	const String *original_filename;

	/** @brief The length of #filename. */
	int filename_len;
	/** @brief The bytes that #filename can take, its '\0' included. */
	int filename_size;
	/** @brief The sanitized original filename, in the arena of its request; NULL until it is read. */
	char *filename;

	/** @brief The length of #generated_filename. */
	int generated_filename_len;
	/** @brief The filename that the uploads filename generator gave to the part. */
	char generated_filename[HTTP_MULTI_PART_GENERATED_FILENAME_SIZE];

	/** @brief The fd of the file that is being written, -1 when there is none. */
	int fd;
	/** @brief A file input without a file, its data is ignored. */
	bool discard;
	/** @brief The receives that it took to read the file. */
	u32 n_reads;
	/** @brief The bytes written to the file. */
	u64 total_wrote;

	/** @brief The length of #saved_filename. */
	int saved_filename_len;
	/** @brief Where the file got saved: the uploads path, the directory of the request and the filename. */
	char saved_filename[HTTP_MULTI_PART_SAVED_FILENAME_SIZE];

	/** @brief The file was moved with http_multi_part_move_file (). */
	bool moved_file;

	/** @brief The length of #value. */
	int value_len;
	/** @brief The bytes that #value can take, its '\0' included. */
	int value_size;
	/** @brief The value of a part that is not a file, in the arena of its request; NULL until a byte is read. */
	char *value;

	/** @brief The errno of the open () or write () that failed to save the file, 0 if the file was saved completely. */
	int error;

};

/** @brief A part of a multipart body, see struct _MultiPart. */
typedef struct _MultiPart MultiPart;

/**
 * @brief Allocates an empty part.
 *
 * @return the new part, NULL if it could not be allocated
 * @note For the internal methods of cerver: the parts come from a pool.
 */
CERVER_PRIVATE void *http_multi_part_new (void);

/**
 * @brief Releases a part and its params.
 *
 * @param[in] multi_part_ptr the part, it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_multi_part_delete (
	void *multi_part_ptr
);

/**
 * @brief Empties a part to be used again; an open file is closed.
 *
 * Its header values, its filename and its value are in the arena of its request: they are only forgotten.
 *
 * @param[in,out] multi_part the part, it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_multi_part_reset (
	MultiPart *multi_part
);

/**
 * @brief Adds bytes to a header value, the filename or the value of a part, in the arena of its request: it grows
 * when they do not fit, always with a '\0' after them.
 *
 * @param[in,out] arena the arena of the request
 * @param[in,out] text the bytes, NULL the first time
 * @param[in,out] len the bytes in text
 * @param[in,out] size the bytes that text can take
 * @param[in] bytes the bytes to add
 * @param[in] length the bytes to add
 * @retval 0 they were added
 * @retval 1 there is no arena or no memory, or the text would not fit in an int; text did not change
 * @note For the internal methods of cerver.
 * @since 3.0b-16
 */
CERVER_PRIVATE unsigned int http_multi_part_text_append (
	struct Arena *arena, char **text, int *len, int *size,
	const char *bytes, const size_t length
);

/**
 * @brief Returns whether a part has something: a file part with a name, a filename or a saved filename; a value part
 * with a name or a value.
 *
 * @param[in] multi_part the part
 * @return true if it is not empty, false for a part of type MULTI_PART_TYPE_NONE
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_multi_part_is_not_empty (
	const MultiPart *multi_part
);

/**
 * @brief Returns the type of a part.
 *
 * @param[in] multi_part the part
 * @return its type
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE MultiPartType http_multi_part_get_type (
	const MultiPart *multi_part
);

/**
 * @brief Returns whether a part is of type MULTI_PART_TYPE_FILE.
 *
 * @param[in] multi_part the part
 * @return true for a file
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_multi_part_is_file (
	const MultiPart *multi_part
);

/**
 * @brief Returns whether a part is of type MULTI_PART_TYPE_VALUE.
 *
 * @param[in] multi_part the part
 * @return true for a value
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_multi_part_is_value (
	const MultiPart *multi_part
);

/**
 * @brief Returns the name of a part.
 *
 * @param[in] multi_part the part
 * @return the name, that belongs to the part; NULL if it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const String *http_multi_part_get_name (
	const MultiPart *multi_part
);

/**
 * @brief Returns the sanitized original filename of a part.
 *
 * @param[in] multi_part the part
 * @return the filename, in the arena of its request, "" when it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_multi_part_get_filename (
	const MultiPart *multi_part
);

/**
 * @brief Returns the length of the sanitized original filename of a part.
 *
 * @param[in] multi_part the part
 * @return the length
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE int http_multi_part_get_filename_len (
	const MultiPart *multi_part
);

/**
 * @brief Returns the filename that the uploads filename generator gave to a part.
 *
 * @param[in] multi_part the part
 * @return the filename, that belongs to the part; empty if it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_multi_part_get_generated_filename (
	const MultiPart *multi_part
);

/**
 * @brief Returns the length of the generated filename of a part.
 *
 * @param[in] multi_part the part
 * @return the length
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE int http_multi_part_get_generated_filename_len (
	const MultiPart *multi_part
);

/**
 * @brief Sets the generated filename of a part from a format; the uploads filename generators call it.
 *
 * @param[in] multi_part the part, NULL is ignored
 * @param[in] format the printf () format of the filename, NULL is ignored
 * @param[in] ... the arguments of the format
 * @note A filename that does not fit is truncated and its length is the one that was kept; a format that fails
 * leaves it empty, so the sanitized filename is used.
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_multi_part_set_generated_filename (
	const MultiPart *multi_part, const char *format, ...
) CERVER_PRINTF_FORMAT (2, 3);

/**
 * @brief Returns the receives that it took to read the file of a part.
 *
 * @param[in] multi_part the part
 * @return the receives
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u32 http_multi_part_get_n_reads (
	const MultiPart *multi_part
);

/**
 * @brief Returns the bytes written to the file of a part.
 *
 * @param[in] multi_part the part
 * @return the bytes
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u64 http_multi_part_get_total_wrote (
	const MultiPart *multi_part
);

/**
 * @brief Returns the errno of the open () or write () that failed to save the file of a part.
 *
 * @param[in] multi_part the part
 * @return the errno, 0 if the file was saved completely
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE int http_multi_part_get_error (
	const MultiPart *multi_part
);

/**
 * @brief Returns the path where the file of a part was saved.
 *
 * @param[in] multi_part the part
 * @return the path, that belongs to the part; empty if it was not saved
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_multi_part_get_saved_filename (
	const MultiPart *multi_part
);

/**
 * @brief Returns the length of the saved filename of a part.
 *
 * @param[in] multi_part the part
 * @return the length
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE int http_multi_part_get_saved_filename_len (
	const MultiPart *multi_part
);

/**
 * @brief Returns whether the file of a part was moved with http_multi_part_move_file ().
 *
 * @param[in] multi_part the part
 * @return true if it was moved
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_multi_part_get_moved_file (
	const MultiPart *multi_part
);

/**
 * @brief Returns the value of a part that is not a file.
 *
 * @param[in] multi_part the part
 * @return the value, in the arena of its request, "" when it has none
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE const char *http_multi_part_get_value (
	const MultiPart *multi_part
);

/**
 * @brief Returns the length of the value of a part.
 *
 * @param[in] multi_part the part
 * @return the length
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE int http_multi_part_get_value_len (
	const MultiPart *multi_part
);

/**
 * @brief Moves the saved file of a part to a destination path.
 *
 * @param[in,out] mpart the part, it is marked as moved
 * @param[in] destination_path the destination
 * @retval 0 the file was moved
 * @retval 1 a NULL argument, the file could not be moved, or it was already moved
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE unsigned int http_multi_part_move_file (
	MultiPart *mpart, const char *destination_path
);

/**
 * @brief Works like http_multi_part_move_file () with a destination generated from a format.
 *
 * @param[in,out] mpart the part
 * @param[in] format the printf () format of the destination, truncated to
 * #HTTP_MULTI_PART_GENERATED_DESTINATION_SIZE - 1 characters
 * @param[in] ... the arguments of the format
 * @retval 0 the file was moved
 * @retval 1 a NULL argument, the file could not be moved, or it was already moved
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE unsigned int http_multi_part_move_file_generate_destination (
	MultiPart *mpart, const char *format, ...
) CERVER_PRINTF_FORMAT (2, 3);

/**
 * @brief Logs the headers of a part.
 *
 * @param[in] mpart the part, NULL prints nothing
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_multi_part_headers_print (
	const MultiPart *mpart
);

/**
 * @brief Prints the values of a part to stdout.
 *
 * @param[in] mpart the part, NULL prints nothing
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_multi_part_print (
	const MultiPart *mpart
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
