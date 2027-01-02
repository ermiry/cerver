#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

// raw bytes to the transport parameters of QUIC, the first bit says if they are of a server
// the ones that are right are written and read again, and they must be the same ones

#define FUZZ_PARAMETERS_SIZE			512

static void fuzz_parameters_check (const bool right) {

	if (!right) abort ();

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size) {
		const bool server = (data[0] & 1) != 0;

		QuicParameters parameters;
		if (quic_parameters_read (&parameters, data + 1, size - 1, server) == QUIC_ERROR_NONE) {
			u8 first[FUZZ_PARAMETERS_SIZE];
			u8 second[FUZZ_PARAMETERS_SIZE];

			QuicWriter writer;
			quic_writer_init (&writer, first, sizeof (first));
			fuzz_parameters_check (!quic_parameters_write (&parameters, &writer));

			QuicParameters again;
			fuzz_parameters_check (quic_parameters_read (&again, first, writer.length, server) == QUIC_ERROR_NONE);
			fuzz_parameters_check (again.present == parameters.present);

			QuicWriter other;
			quic_writer_init (&other, second, sizeof (second));
			fuzz_parameters_check (!quic_parameters_write (&again, &other));
			fuzz_parameters_check (other.length == writer.length);
			fuzz_parameters_check (!memcmp (first, second, writer.length));
		}
	}

	return 0;

}
