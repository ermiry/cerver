#ifndef _CERVER_TESTS_HTTP3_H_
#define _CERVER_TESTS_HTTP3_H_

#include <cerver/http/core/http.h>

struct TestCertificates;

extern void http3_tests_qpack (void);

extern void http3_tests_frame (void);

extern void http3_tests_connection (void);

extern void http3_tests_response (void);

extern void http3_tests_tunnel (void);

extern void http3_tests_body (void);

// the WebSockets of its tests, that a client of another library uses too
extern void http3_tunnel_routes (CerverHttp *http_cerver);

extern void http3_tests_served (const struct TestCertificates *certificates);

/** @brief Serves the clients of others in a port, until a signal comes. */
extern void http3_test_serve (const struct TestCertificates *certificates, const char *port);

#endif
