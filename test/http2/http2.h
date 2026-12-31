#ifndef _CERVER_TESTS_HTTP2_H_
#define _CERVER_TESTS_HTTP2_H_

/*** units ***/

extern void http2_tests_huffman (void);

extern void http2_tests_hpack (void);

extern void http2_tests_frame (void);

extern void http2_tests_stream (void);

extern void http2_tests_headers (void);

extern void http2_tests_settings (void);

extern void http2_tests_abuse (void);

extern void http2_tests_priority (void);

extern void http2_tests_scheduler (void);

extern void http2_tests_request (void);

extern void http2_tests_output (void);

extern void http2_tests_response (void);

extern void http2_tests_connection (void);

/*** loop ***/

extern void http2_tests_loop (void);

/*** server ***/

extern void http2_tests_body (void);

extern void http2_tests_answers (void);

extern void http2_tests_server (void);

extern void http2_tests_external (void);

extern void http2_tests_tunnel (void);

extern void http2_tests_disconnect (void);

extern void http2_tests_values (void);

#endif
