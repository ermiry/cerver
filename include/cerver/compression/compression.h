/**
 * @file cerver/compression/compression.h
 * @brief The compression of cerver: its own deflate (RFC 1951) and gzip (RFC 1952).
 */

#ifndef _CERVER_COMPRESSION_H_
#define _CERVER_COMPRESSION_H_

/**
 * @defgroup compression Compression
 * @brief The compressor and the decompressor of deflate streams, the gzip format over them, and
 * the Zstandard format.
 *
 * Nothing here needs another library. The streams are read and written in pieces, each connection or each
 * message with its own state; a decompressor has a limit of its output, so a small input can not fill the memory.
 * @{
 */

#include "cerver/compression/deflate.h"
#include "cerver/compression/gzip.h"
#include "cerver/compression/inflate.h"
#include "cerver/compression/zstd.h"

/** @} */

#endif
