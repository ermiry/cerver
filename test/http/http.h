#ifndef _CERVER_TESTS_HTTP_H_
#define _CERVER_TESTS_HTTP_H_

#define STATIC_DATE		1607555686
#define STATIC_ID		"1607555686"

extern const char *private_key;
extern const char *public_key;

extern const char *base_token;
extern const char *bearer_token;

/*** units ***/

extern void http_tests_headers (void);

extern void http_tests_methods (void);

extern void http_tests_contents (void);

extern void http_tests_origins (void);

extern void http_tests_routes (void);

extern void http_tests_tree (void);

extern void http_tests_requests (void);

extern void http_tests_responses (void);

extern void http_tests_recycle (void);

extern void http_tests_multiparts (void);

extern void http_tests_urls (void);

extern void http_tests_utils (void);

extern void http_tests_date (void);

extern void http_tests_conditional (void);

extern void http_tests_compression (void);

extern void http_tests_proxy (void);

extern void http_tests_gateway (void);

extern void http_tests_parser (void);

/*** integration ***/

extern void http_tests_origins_whitelist (void);

extern void http_tests_jwt (void);

extern void http_tests_jwt_encode (void);

extern void http_tests_jwt_decode (void);

extern void http_tests_tokens (void);

extern void http_tests_admin (void);

extern void http_tests_receive (void);

extern void http_tests_server_children (void);

extern void http_tests_server (void);

extern void http_tests_keepalive (void);

extern void http_tests_values (void);

extern void http_tests_pools (void);

extern void http_tests_limiter (void);

extern void http_tests_log (void);

extern void http_tests_metric (void);

extern void http_tests_files (void);

extern void http_tests_external (void);

extern void http_tests_loop (void);

extern void http_tests_body (void);

extern void http_tests_listeners (void);

extern void http_tests_secure (void);

extern void http_tests_tls (void);

extern void http_tests_features (void);

extern void http_tests_disconnect (void);

extern void http_tests_client (void);

extern void http_tests_client_stream (void);

extern void http_tests_client_multiplex (void);

extern void http_tests_client_secure (void);

extern void http_tests_client_parts (void);

extern void http_tests_client_follow (void);

#endif
