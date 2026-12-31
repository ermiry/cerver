#ifndef _CERVER_TESTS_HTTP_CACHE_H_
#define _CERVER_TESTS_HTTP_CACHE_H_

#include <stdbool.h>
#include <stddef.h>

#include <pthread.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/types.h>

#include <cerver/http/cache/cache.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/routes/tree.h>

// what the tests of the responses cache share: a cerver with its caches, and a client that reads one response

// the ports after the ones of the works after the responses
#define CACHE_PORT_BASE						((1 << 13) + (1 << 12) + (1 << 11) + (1 << 9))

#define CACHE_THREADS						(1 << 3)
#define CACHE_CONNECTIONS					(1 << 7)
#define CACHE_DRAIN_TIMEOUT					1

#define CACHE_BYTES							((size_t) 1 << 22)
#define CACHE_SMALL_BYTES					((size_t) 1 << 16)
#define CACHE_SECONDS						60
#define CACHE_SHORT_SECONDS					1
#define CACHE_SHORT_MICROSECONDS			1200000

#define CACHE_BODY_SIZE						(1 << 9)
#define CACHE_LARGE_SIZE					(1 << 13)
#define CACHE_REQUEST_SIZE					(1 << 11)
#define CACHE_RESPONSE_SIZE					(1 << 14)
#define CACHE_TARGET_SIZE					(1 << 7)
#define CACHE_LISTEN_ATTEMPTS				(1 << 9)
#define CACHE_LISTEN_INTERVAL				(1 << 12)
#define CACHE_STATUS_OFFSET					9
// how long a test waits for an answer to be kept, and for one that must not be
#define CACHE_STORED_ATTEMPTS				(1 << 12)
#define CACHE_STORED_INTERVAL				(1 << 12)
#define CACHE_STORED_PAUSE					(1 << 17)

// the requests of each client of the test that decides, and the entries that fill a small cache
#define CACHE_ROUNDS						(1 << 8)
#define CACHE_WRITES						(1 << 6)
#define CACHE_FILL							(1 << 6)
#define CACHE_HANDLER_MICROSECONDS			200

#define CACHE_TAG							"boards"
#define CACHE_OTHER_TAG						"reports"

#define CACHE_FIRST_ADMIN					"first:admin"
#define CACHE_FIRST_VIEWER					"first:viewer"
#define CACHE_SECOND_ADMIN					"second:admin"
#define CACHE_SECOND_VIEWER					"second:viewer"
#define CACHE_WRITER						"first:writer"

typedef struct CacheServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

	HttpCache *cache;
	HttpCache *small;

} CacheServer;

typedef struct CacheResponse {

	unsigned int status;
	char text[CACHE_RESPONSE_SIZE];
	const char *body;

} CacheResponse;

typedef struct CacheClient {

	const CacheServer *server;
	const char *identity;

} CacheClient;

extern u16 cache_port;

// how many times the handlers ran
extern unsigned int cache_runs;

extern const char *cache_identity (const HttpRequest *request);

extern bool cache_scope (const HttpReceive *receive, const HttpRequest *request, HttpCacheKey *key);

extern void cache_answer_with (
	const HttpReceive *receive, const HttpRequest *request,
	const http_header header, const char *name, const char *value, const size_t size
);

extern void cache_answer (const HttpReceive *receive, const HttpRequest *request);

extern int cache_connect (const u16 port);

extern HttpEndpoint *cache_route (
	HttpGroup *root, const char *path, const HttpHandler handler,
	HttpCache *cache, const u32 seconds, const HttpCacheScope scope
);

extern HttpCerver *cache_server_create (CacheServer *server, const CerverHandlerType type);

extern void cache_server_run (CacheServer *server);

extern void cache_server_stop (CacheServer *server);

extern void cache_read (const int fd, const bool head, CacheResponse *response);

extern void cache_exchange (
	const int fd, const char *method, const char *target,
	const char *identity, const char *more, const char *body, CacheResponse *response
);

extern void cache_get (const int fd, const char *target, const char *identity, CacheResponse *response);

// waits until the cache kept that many answers: one is kept after it was sent, when its handler ends
extern void cache_wait_stored (HttpCache *cache, const u64 expected);

// how many answers the cache kept
extern u64 cache_stored (HttpCache *cache);

// waits until that many answers came from the cache: one is counted after it was sent, so its client can have it before
extern void cache_wait_hits (HttpCache *cache, const u64 expected);

// how many answers came from the cache
extern u64 cache_hits (HttpCache *cache);

extern unsigned int cache_count (void);

extern bool cache_has (const CacheResponse *response, const char *text);

extern void cache_check_identity (const CacheResponse *response, const char *identity);

extern unsigned int cache_body_number (const CacheResponse *response, const char *name);

extern void cache_check_never (const int fd, const char *target, const char *identity, const unsigned int status);

#endif
