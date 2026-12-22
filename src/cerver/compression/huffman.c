#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/compression/internal.h"

// a symbol that is used, with how many times
typedef struct HuffmanLeaf {

	u32 frequency;
	u16 symbol;

} HuffmanLeaf;

// the tree of a code: its leaves, by their frequency, and after them the nodes that join two others
typedef struct HuffmanTree {

	u32 weights[2 * DEFLATE_LITERALS];
	u16 parents[2 * DEFLATE_LITERALS];
	u16 depths[2 * DEFLATE_LITERALS];
	// the next leaf and the next node that were not joined, and the node that is made next
	unsigned int leaf;
	unsigned int node;
	unsigned int next;
	unsigned int n_leaves;

} HuffmanTree;

#pragma region lengths

// by their frequency, and by their number so the order is always the same
static int deflate_huffman_compare (const void *first, const void *second) {

	const HuffmanLeaf *a = (const HuffmanLeaf *) first;
	const HuffmanLeaf *b = (const HuffmanLeaf *) second;

	int result = 0;

	if (a->frequency != b->frequency) result = (a->frequency < b->frequency) ? -1 : 1;
	else if (a->symbol != b->symbol) result = (a->symbol < b->symbol) ? -1 : 1;

	return result;

}

static unsigned int deflate_huffman_collect (
	const u32 *frequencies, const unsigned int n_symbols, HuffmanLeaf *leaves
) {

	unsigned int used = 0;

	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		if (frequencies[symbol]) {
			leaves[used].frequency = frequencies[symbol];
			leaves[used].symbol = (u16) symbol;
			used += 1;
		}
	}

	return used;

}

// a code needs two symbols to be complete: with fewer, the first symbols that are free
// take a code of one bit that is never written
static void deflate_huffman_force (const HuffmanLeaf *leaves, const unsigned int used, u8 *lengths) {

	const unsigned int only = used ? leaves[0].symbol : 0;

	lengths[only] = 1;
	lengths[only ? 0 : 1] = 1;

}

// takes the lightest of the next leaf and the next node, the leaf when they weigh the same
static unsigned int deflate_huffman_take (HuffmanTree *tree) {

	unsigned int taken = 0;

	if (
		(tree->leaf < tree->n_leaves)
		&& ((tree->node >= tree->next) || (tree->weights[tree->leaf] <= tree->weights[tree->node]))
	) {
		taken = tree->leaf;
		tree->leaf += 1;
	}

	else {
		taken = tree->node;
		tree->node += 1;
	}

	return taken;

}

// joins the two lightest until one node is left, and gives each leaf its depth
static void deflate_huffman_tree (HuffmanTree *tree, const HuffmanLeaf *leaves, const unsigned int used) {

	const unsigned int root = (2 * used) - 2;

	for (unsigned int leaf = 0; leaf < used; leaf++) tree->weights[leaf] = leaves[leaf].frequency;

	tree->leaf = 0;
	tree->node = used;
	tree->n_leaves = used;
	for (tree->next = used; tree->next <= root; tree->next++) {
		const unsigned int first = deflate_huffman_take (tree);
		const unsigned int second = deflate_huffman_take (tree);

		tree->weights[tree->next] = tree->weights[first] + tree->weights[second];
		tree->parents[first] = (u16) tree->next;
		tree->parents[second] = (u16) tree->next;
	}

	// a node is always made after the two that it joins
	tree->depths[root] = 0;
	for (unsigned int node = root; node > 0; node--) {
		tree->depths[node - 1] = (u16) (tree->depths[tree->parents[node - 1]] + 1);
	}

}

// how many codes there are of each length, with the ones that are too long cut to the limit
// returns how much the codes take of what the limit can hold, in codes of the longest length
static u32 deflate_huffman_count (
	const HuffmanTree *tree, const unsigned int used, const unsigned int limit, u16 *count
) {

	u32 total = 0;

	for (unsigned int leaf = 0; leaf < used; leaf++) {
		const unsigned int length = (tree->depths[leaf] > limit) ? limit : tree->depths[leaf];

		count[length] += 1;
		total += (u32) 1 << (limit - length);
	}

	return total;

}

// the codes that were cut take more than there is: each step gives one code of the longest length back,
// a code of the longest length that is shorter than the limit gets one more bit,
// and one of the longest takes the room that it leaves
static void deflate_huffman_limit (u16 *count, const unsigned int limit, u32 total) {

	while (total > ((u32) 1 << limit)) {
		unsigned int length = limit - 1;
		while (!count[length]) length -= 1;

		count[length] -= 1;
		count[length + 1] += 2;
		count[limit] -= 1;

		total -= 1;
	}

}

void cerver_deflate_huffman_lengths (
	const u32 *frequencies, const unsigned int n_symbols, const unsigned int limit, u8 *lengths
) {

	HuffmanLeaf leaves[DEFLATE_LITERALS];
	u16 count[DEFLATE_MAX_BITS + 1];

	(void) memset (lengths, 0, n_symbols);
	(void) memset (count, 0, sizeof (count));

	const unsigned int used = deflate_huffman_collect (frequencies, n_symbols, leaves);
	if (used < 2) {
		deflate_huffman_force (leaves, used, lengths);
	}

	else {
		HuffmanTree tree;

		qsort (leaves, used, sizeof (HuffmanLeaf), deflate_huffman_compare);

		deflate_huffman_tree (&tree, leaves, used);

		deflate_huffman_limit (count, limit, deflate_huffman_count (&tree, used, limit, count));

		// the symbols that are used the least get the longest codes
		unsigned int leaf = 0;
		for (unsigned int length = limit; length > 0; length--) {
			for (unsigned int index = 0; index < count[length]; index++) {
				lengths[leaves[leaf].symbol] = (u8) length;
				leaf += 1;
			}
		}
	}

}

#pragma endregion

#pragma region codes

void deflate_huffman_codes (DeflateCode *code, const unsigned int n_symbols) {

	u16 count[DEFLATE_MAX_BITS + 1];
	u16 next[DEFLATE_MAX_BITS + 1];

	(void) memset (count, 0, sizeof (count));
	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) count[code->lengths[symbol]] += 1;

	// the first code of each length follows the last one of the length before, with one more bit
	unsigned int value = 0;
	count[0] = 0;
	for (unsigned int bits = 1; bits <= DEFLATE_MAX_BITS; bits++) {
		value = (value + count[bits - 1]) << 1;
		next[bits] = (u16) value;
	}

	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		const unsigned int bits = code->lengths[symbol];

		code->codes[symbol] = 0;
		if (bits) {
			code->codes[symbol] = (u16) deflate_code_reverse (next[bits], bits);
			next[bits] += 1;
		}
	}

}

#pragma endregion
