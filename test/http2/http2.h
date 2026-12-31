#ifndef _CERVER_TESTS_HTTP2_H_
#define _CERVER_TESTS_HTTP2_H_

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

extern void http2_tests_server (void);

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
