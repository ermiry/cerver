#ifndef _CERVER_TESTS_HTTP2_H_
#define _CERVER_TESTS_HTTP2_H_

#include <stdbool.h>

/*** units ***/

extern void http2_tests_huffman (void);

extern void http2_tests_hpack (void);

extern void http2_tests_frame (void);

extern void http2_tests_stream (void);

extern void http2_tests_priority (void);

extern void http2_tests_scheduler (void);

extern void http2_tests_headers (void);

extern void http2_tests_request (void);

extern void http2_tests_queue (void);

/*** server ***/

// part is NULL to run all of them, or the name of the part without the tests of each model
extern void http2_tests_server (const char *part);

// the tests of one of the models of the server: threads, loop or loops. Returns false when part is none of them
extern bool http2_tests_server_part (const char *part);

// the relief of the pools whose streams wait for their clients, alone
extern void http2_tests_pressure (void);

extern void http2_tests_log (void);

extern void http2_tests_auth (void);

extern void http2_tests_values (void);

extern void http2_tests_deferred (void);

extern void http2_tests_events (void);

extern void http2_tests_after (void);

extern void http2_tests_leave (void);

extern void http2_tests_load (void);

extern void http2_tests_cache (void);

#endif
