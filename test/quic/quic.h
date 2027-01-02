#ifndef _CERVER_TESTS_QUIC_H_
#define _CERVER_TESTS_QUIC_H_

#include <stdbool.h>
#include <stddef.h>

#include <cerver/types/types.h>

#include "../tls/tls.h"

extern void quic_tests_varint (void);

extern void quic_tests_packet (void);

extern void quic_tests_protection (void);

extern void quic_tests_frames (void);

extern void quic_tests_parameters (void);

extern void quic_tests_crypto (void);

extern void quic_tests_buffer (void);

extern void quic_tests_stream (void);

extern void quic_tests_recovery (void);

extern void quic_tests_ids (void);

extern void quic_tests_path (void);

extern void quic_tests_token (void);

extern void quic_tests_endpoint (const TestCertificates *certificates);

extern void quic_tests_server (const TestCertificates *certificates);

// a server for the clients of others: QUIC_SERVE is its port, returns when it gets a signal
extern void quic_test_serve (const TestCertificates *certificates, const char *port);

extern void quic_tests_moves (const TestCertificates *certificates);

extern void quic_tests_handshake (const TestCertificates *certificates);

extern void quic_tests_network (const TestCertificates *certificates);

extern void quic_tests_peers (const TestCertificates *certificates);

#endif
