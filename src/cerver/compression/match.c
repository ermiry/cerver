#include "cerver/types/types.h"

#include "cerver/compression/internal.h"

// the bytes that a position and a candidate share, up to a limit
static u32 deflate_match_length (const u8 *scan, const u8 *match, const u32 limit) {

	u32 length = 0;

	while ((length < limit) && (scan[length] == match[length])) length += 1;

	return length;

}

// the positions of a chain go back: the ones that the longest distance does not reach end it
u32 deflate_match_longest (CerverDeflate *deflate, u32 candidate) {

	u32 best = deflate->previous_length;

	const u8 *scan = deflate->window + deflate->start;

	// a match never takes bytes that did not arrive
	const u32 limit = (deflate->lookahead < DEFLATE_MAX_MATCH) ? deflate->lookahead : DEFLATE_MAX_MATCH;
	const u32 nice = (deflate->parameters.nice < limit) ? deflate->parameters.nice : limit;

	const u32 oldest = (deflate->start > deflate->max_distance) ?
		(deflate->start - deflate->max_distance) : 0;

	u32 chain = deflate->parameters.chain;
	if (best >= deflate->parameters.good) chain >>= 2;

	while (chain && (candidate > oldest) && (best < limit)) {
		const u8 *match = deflate->window + candidate;

		// a longer match has the byte that follows the best one
		if (match[best] == scan[best]) {
			const u32 length = deflate_match_length (scan, match, limit);
			if (length > best) {
				deflate->match_start = candidate;
				best = length;

				if (length >= nice) break;
			}
		}

		candidate = deflate->previous[candidate & deflate->window_mask];
		chain -= 1;
	}

	return best;

}
