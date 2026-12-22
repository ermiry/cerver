/**
 * @file utils/processor.h
 * @internal
 * @brief The instructions of the processor that the kernels of cerver ask for before they are chosen.
 */

#ifndef _CERVER_UTILS_PROCESSOR_H_
#define _CERVER_UTILS_PROCESSOR_H_

#include "cerver/config.h"

/** @internal @brief No instructions beyond the base of the architecture. */
#define PROCESSOR_FEATURE_NONE			0x00
/** @internal @brief The SHA-1 instructions: the SHA extensions of x86_64, or the ones of ARMv8. */
#define PROCESSOR_FEATURE_SHA1			0x01
/** @internal @brief The SHA-256 instructions: the SHA extensions of x86_64, or the ones of ARMv8. */
#define PROCESSOR_FEATURE_SHA256		0x02
/** @internal @brief AVX2, with the registers of 256 bits saved by the system. */
#define PROCESSOR_FEATURE_AVX2			0x04
/** @internal @brief NEON, the base of arm64. */
#define PROCESSOR_FEATURE_NEON			0x08

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief The instructions that the processor of this process has, asked to the system each time: the kernels
 * keep their choice.
 *
 * @return the PROCESSOR_FEATURE_* bits
 */
CERVER_HIDDEN unsigned int processor_features (void);

#ifdef __cplusplus
}
#endif

#endif
