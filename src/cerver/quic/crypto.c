#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"

// the first room of a buffer: a flight without a large certificate
#define QUIC_CRYPTO_ROOM					4096
#define QUIC_CRYPTO_GROWTH					2

// the most bytes of the fields of a CRYPTO before its data: the type, the offset and a length of two bytes
#define QUIC_CRYPTO_HEADER_SIZE				11

// the lengths that fit in two bytes
#define QUIC_CRYPTO_FRAME_MAX				16383

#pragma region room

static size_t quic_crypto_room (const size_t size, const size_t needed) {

	size_t room = size ? size : QUIC_CRYPTO_ROOM;
	while (room < needed) room *= QUIC_CRYPTO_GROWTH;

	return room;

}

// the bytes that TLS has never move: their buffer is kept until it releases them
static u8 quic_crypto_reserve (QuicCrypto *crypto, const size_t needed) {

	u8 retval = 0;

	if (needed > crypto->size) {
		const size_t room = quic_crypto_room (crypto->size, needed);

		u8 *bytes = (u8 *) malloc (room);
		if (bytes) {
			const size_t held = quic_crypto_held (crypto);
			if (held) (void) memcpy (bytes, crypto->bytes, held);

			if (crypto->lent && !crypto->lent_bytes) crypto->lent_bytes = crypto->bytes;
			else free (crypto->bytes);

			crypto->bytes = bytes;
			crypto->size = room;
		}

		else retval = 1;
	}

	return retval;

}

#pragma endregion

#pragma region receive

size_t quic_crypto_held (const QuicCrypto *crypto) {

	return crypto->n_pieces ? crypto->pieces[crypto->n_pieces - 1].end : crypto->ready;

}

// adds a piece after a gap, joined with the ones that it touches; returns 1 without room for one more
static u8 quic_crypto_piece (QuicCrypto *crypto, size_t start, size_t end) {

	u8 retval = 0;

	size_t first = 0;
	while ((first < crypto->n_pieces) && (crypto->pieces[first].end < start)) first += 1;

	size_t last = first;
	while ((last < crypto->n_pieces) && (crypto->pieces[last].start <= end)) {
		if (crypto->pieces[last].start < start) start = crypto->pieces[last].start;
		if (crypto->pieces[last].end > end) end = crypto->pieces[last].end;
		last += 1;
	}

	const size_t joined = last - first;

	if (!joined && (crypto->n_pieces == QUIC_CRYPTO_PIECES_MAX)) retval = 1;

	else {
		(void) memmove (
			&crypto->pieces[first + 1], &crypto->pieces[last], (crypto->n_pieces - last) * sizeof (crypto->pieces[0])
		);

		crypto->pieces[first].start = start;
		crypto->pieces[first].end = end;
		crypto->n_pieces = crypto->n_pieces + 1 - joined;
	}

	return retval;

}

// the pieces that are not after a gap anymore are ready
static void quic_crypto_join (QuicCrypto *crypto) {

	size_t joined = 0;
	while ((joined < crypto->n_pieces) && (crypto->pieces[joined].start <= crypto->ready)) {
		if (crypto->pieces[joined].end > crypto->ready) crypto->ready = crypto->pieces[joined].end;
		joined += 1;
	}

	if (joined) {
		crypto->n_pieces -= joined;
		(void) memmove (&crypto->pieces[0], &crypto->pieces[joined], crypto->n_pieces * sizeof (crypto->pieces[0]));
	}

}

QuicError quic_crypto_receive (
	QuicCrypto *crypto, const u64 offset, const u8 *data, const size_t length, const size_t limit
) {

	QuicError error = QUIC_ERROR_NONE;

	// only what is after the bytes that are ready is new; the offset was checked with its frame, the sums fit
	const u64 known = crypto->read + crypto->ready;
	const u64 end = offset + length;

	if (length && (end > known)) {
		const u64 from = (offset > known) ? offset : known;

		if ((end - crypto->read) > limit) error = QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED;

		else {
			const size_t start = (size_t) (from - crypto->read);
			const size_t stop = (size_t) (end - crypto->read);

			if (quic_crypto_reserve (crypto, stop)) error = QUIC_ERROR_INTERNAL;
			else if (quic_crypto_piece (crypto, start, stop)) error = QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED;
			else {
				(void) memcpy (crypto->bytes + start, data + (from - offset), stop - start);
				quic_crypto_join (crypto);
			}
		}
	}

	return error;

}

size_t quic_crypto_lend (QuicCrypto *crypto, const u8 **bytes) {

	*bytes = crypto->bytes;
	crypto->lent = crypto->ready;

	return crypto->lent;

}

void quic_crypto_release (QuicCrypto *crypto) {

	if (crypto->lent) {
		const size_t used = crypto->lent;
		const size_t held = quic_crypto_held (crypto);

		(void) memmove (crypto->bytes, crypto->bytes + used, held - used);

		crypto->read += used;
		crypto->ready -= used;
		for (size_t i = 0; i < crypto->n_pieces; i++) {
			crypto->pieces[i].start -= used;
			crypto->pieces[i].end -= used;
		}

		crypto->lent = 0;
		free (crypto->lent_bytes);
		crypto->lent_bytes = NULL;
	}

}

#pragma endregion

#pragma region send

// CRYPTO has no flow control: what goes out never passes what cerver holds while a packet before it is lost
static u64 quic_crypto_send_limit (const QuicCrypto *crypto) {

	const u64 limit = crypto->output.base + QUIC_CRYPTO_MAX_SIZE;

	return (crypto->output.end < limit) ? crypto->output.end : limit;

}

bool quic_crypto_waits (const QuicCrypto *crypto) {

	return crypto->output.lost.count || (crypto->output.sent < quic_crypto_send_limit (crypto));

}

u8 quic_crypto_write (QuicCrypto *crypto, QuicWriter *writer, QuicSentPacket *packet) {

	u8 retval = 1;

	const size_t left = quic_writer_left (writer);

	if ((left > QUIC_CRYPTO_HEADER_SIZE) && (packet->n_frames < QUIC_SENT_FRAMES_MAX)) {
		size_t most = left - QUIC_CRYPTO_HEADER_SIZE;
		if (most > QUIC_CRYPTO_FRAME_MAX) most = QUIC_CRYPTO_FRAME_MAX;

		u64 offset = 0;
		const u8 *bytes = NULL;
		const size_t length = quic_output_next (&crypto->output, quic_crypto_send_limit (crypto), most, &offset, &bytes);

		if (length) {
			QuicFrame frame;
			(void) memset (&frame, 0, sizeof (QuicFrame));
			frame.type = QUIC_FRAME_TYPE_CRYPTO;
			frame.as.data.offset = offset;
			frame.as.data.data = bytes;
			frame.as.data.length = length;

			retval = quic_frame_write (writer, &frame);
			if (!retval) {
				quic_output_sent (&crypto->output, offset, length);

				QuicSentFrame *sent = &packet->frames[packet->n_frames];
				(void) memset (sent, 0, sizeof (QuicSentFrame));
				sent->type = QUIC_FRAME_TYPE_CRYPTO;
				sent->offset = offset;
				sent->length = (u32) length;
				packet->n_frames += 1;
			}
		}
	}

	return retval;

}

#pragma endregion

void quic_crypto_end (QuicCrypto *crypto) {

	free (crypto->lent_bytes);
	free (crypto->bytes);
	quic_output_end (&crypto->output);

	(void) memset (crypto, 0, sizeof (QuicCrypto));

}
