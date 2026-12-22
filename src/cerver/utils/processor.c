#include <stdbool.h>

#if defined (__x86_64__) && defined (__linux__)
#include <cpuid.h>
#elif defined (__aarch64__) && defined (__linux__)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif

#include "cerver/utils/processor.h"

#if defined (__x86_64__) && defined (__linux__)

// the leaf of cpuid with the extended features, and the bit of the SHA extensions in its ebx
#define PROCESSOR_EXTENDED_LEAF			7
#define PROCESSOR_EXTENDED_SUBLEAF		0
#define PROCESSOR_EXTENDED_SHA			(1u << 29)

// the SHA kernels also use the shuffle of SSSE3 and the blend of SSE4.1
static bool processor_has_sha (void) {

	unsigned int eax = 0;
	unsigned int ebx = 0;
	unsigned int ecx = 0;
	unsigned int edx = 0;

	return __get_cpuid_count (PROCESSOR_EXTENDED_LEAF, PROCESSOR_EXTENDED_SUBLEAF, &eax, &ebx, &ecx, &edx)
		&& (ebx & PROCESSOR_EXTENDED_SHA)
		&& __builtin_cpu_supports ("ssse3")
		&& __builtin_cpu_supports ("sse4.1");

}

unsigned int processor_features (void) {

	unsigned int features = PROCESSOR_FEATURE_NONE;

	// what the builtins read is ready before main (), but not before every constructor
	__builtin_cpu_init ();

	if (processor_has_sha ()) features |= PROCESSOR_FEATURE_SHA1 | PROCESSOR_FEATURE_SHA256;

	// the builtin also checks that the system saves the registers of 256 bits
	if (__builtin_cpu_supports ("avx2")) features |= PROCESSOR_FEATURE_AVX2;

	return features;

}

#elif defined (__aarch64__) && defined (__linux__)

unsigned int processor_features (void) {

	unsigned int features = PROCESSOR_FEATURE_NEON;

	const unsigned long capabilities = getauxval (AT_HWCAP);

	if (capabilities & HWCAP_SHA1) features |= PROCESSOR_FEATURE_SHA1;
	if (capabilities & HWCAP_SHA2) features |= PROCESSOR_FEATURE_SHA256;

	return features;

}

#else

unsigned int processor_features (void) {

	return PROCESSOR_FEATURE_NONE;

}

#endif
