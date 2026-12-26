#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <sys/socket.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/connection/connection.h"
#include "cerver/core/cerver.h"
#include "cerver/crypto/random.h"
#include "cerver/crypto/siphash.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/limiter.h"
#include "cerver/http/core/limiters.h"
#include "cerver/http/core/types.h"
#include "cerver/http/requests/internal.h"
#include "cerver/http/responses/prepared.h"
#include "cerver/http/routes/internal.h"
#include "cerver/http/security/proxy.h"

#include "cerver/utils/log.h"

#define HTTP_LIMITER_BUCKET_ENTRIES				8

#define HTTP_LIMITER_NANOSECONDS_PER_SECOND			1000000000ULL
#define HTTP_LIMITER_NANOSECONDS_PER_MILLISECOND	1000000ULL

// a burst never goes further than this, so the times fit in 64 bits
#define HTTP_LIMITER_MAX_TOLERANCE				(1ULL << 62)

// the network of an IPv6 client, it can use any address inside it
#define HTTP_LIMITER_IPV6_PREFIX_SIZE			8
#define HTTP_LIMITER_IPV4_SIZE					4

#define HTTP_LIMITER_RETRY_AFTER_SIZE			32

#define HTTP_LIMITER_SATURATED_RETRY_AFTER		1

static const char http_limiter_limited_body[] = { "{\"error\": \"Too many requests!\"}" };
static const char http_limiter_saturated_body[] = { "{\"error\": \"Service unavailable!\"}" };

// a client: the time when it has its whole burst again
typedef struct HttpLimiterEntry {

	// 0 is a free entry
	u64 key;
	u64 available;

} HttpLimiterEntry;

struct HttpLimiterBucket {

	pthread_mutex_t mutex;
	HttpLimiterEntry entries[HTTP_LIMITER_BUCKET_ENTRIES];

};

typedef struct HttpLimiterBucket HttpLimiterBucket;

#pragma region main

static void http_limiter_buckets_delete (HttpLimiter *limiter) {

	if (limiter->buckets) {
		for (size_t idx = 0; idx < limiter->n_buckets; idx++) {
			(void) pthread_mutex_destroy (&limiter->buckets[idx].mutex);
		}

		free (limiter->buckets);
		limiter->buckets = NULL;
	}

}

void http_limiter_delete (void *limiter_ptr) {

	if (limiter_ptr) {
		HttpLimiter *limiter = (HttpLimiter *) limiter_ptr;

		http_limiter_buckets_delete (limiter);

		str_delete (limiter->name);

		free (limiter);
	}

}

static HttpLimiter *http_limiter_new (const char *name) {

	HttpLimiter *limiter = (HttpLimiter *) calloc (1, sizeof (HttpLimiter));
	if (limiter) {
		limiter->max_clients = HTTP_LIMITER_DEFAULT_MAX_CLIENTS;

		limiter->name = str_new (name);
		if (!limiter->name) {
			http_limiter_delete (limiter);
			limiter = NULL;
		}
	}

	return limiter;

}

const ListElement *cerver_http_limiters_first (const HttpCerver *http_cerver) {

	return http_cerver->limiters ? dlist_start (http_cerver->limiters) : NULL;

}

static bool cerver_http_limiter_exists (const HttpCerver *http_cerver, const char *name) {

	bool exists = false;

	for (const ListElement *le = cerver_http_limiters_first (http_cerver); le && !exists; le = le->next) {
		exists = !strcmp (((const HttpLimiter *) le->data)->name->str, name);
	}

	return exists;

}

HttpLimiter *cerver_http_limiter_create (
	HttpCerver *http_cerver, const char *name
) {

	HttpLimiter *limiter = NULL;

	if (http_cerver && http_cerver->limiters && name && *name) {
		if (!cerver_http_limiter_exists (http_cerver, name)) limiter = http_limiter_new (name);

		if (limiter && dlist_insert_at_end_unsafe (http_cerver->limiters, limiter)) {
			http_limiter_delete (limiter);
			limiter = NULL;
		}
	}

	if (!limiter) {
		cerver_log_error (
			"cerver_http_limiter_create () - the limiter \"%s\" can not be created", name ? name : ""
		);
	}

	return limiter;

}

void cerver_http_limiter_set_rate (
	HttpLimiter *limiter,
	const unsigned int requests, const unsigned int milliseconds, const unsigned int burst
) {

	if (limiter) {
		limiter->interval = 0;
		limiter->tolerance = 0;

		if (requests && milliseconds) {
			const u64 interval = ((u64) milliseconds * HTTP_LIMITER_NANOSECONDS_PER_MILLISECOND) / requests;
			limiter->interval = interval ? interval : 1;

			const u64 ahead = burst ? burst - 1 : 0;
			limiter->tolerance = (ahead > (HTTP_LIMITER_MAX_TOLERANCE / limiter->interval)) ?
				HTTP_LIMITER_MAX_TOLERANCE : ahead * limiter->interval;
		}
	}

}

void cerver_http_limiter_set_max_concurrent (
	HttpLimiter *limiter, const unsigned int max_concurrent
) {

	if (limiter) limiter->max_concurrent = max_concurrent;

}

void cerver_http_limiter_set_max_clients (
	HttpLimiter *limiter, const unsigned int max_clients
) {

	if (limiter) limiter->max_clients = max_clients ? max_clients : HTTP_LIMITER_DEFAULT_MAX_CLIENTS;

}

void cerver_http_limiter_set_key (
	HttpLimiter *limiter, const CerverHttpLimiterKey key
) {

	if (limiter) limiter->get_key = key;

}

void cerver_http_set_limiter (
	HttpCerver *http_cerver, HttpLimiter *limiter
) {

	if (http_cerver) http_cerver->limiter = limiter;

}

#pragma endregion

#pragma region init

u8 http_limiter_init (HttpLimiter *limiter) {

	u8 retval = 0;

	if (limiter->interval && !limiter->buckets) {
		retval = 1;

		const size_t n_needed = (limiter->max_clients / HTTP_LIMITER_BUCKET_ENTRIES)
			+ ((limiter->max_clients % HTTP_LIMITER_BUCKET_ENTRIES) ? 1 : 0);

		size_t n_buckets = 1;
		while (n_buckets < n_needed) n_buckets *= 2;

		if (cerver_crypto_random_bytes (limiter->secret, CERVER_CRYPTO_SIPHASH_KEY_SIZE)) {
			limiter->buckets = (HttpLimiterBucket *) calloc (n_buckets, sizeof (HttpLimiterBucket));
		}

		if (limiter->buckets) {
			limiter->n_buckets = n_buckets;
			for (size_t idx = 0; idx < n_buckets; idx++) {
				(void) pthread_mutex_init (&limiter->buckets[idx].mutex, NULL);
			}

			retval = 0;
		}
	}

	return retval;

}

// the address of a client depends on the proxies that the cerver trusts
static void cerver_http_limiters_log_proxies (const HttpCerver *http_cerver) {

	if (http_cerver->trusted_proxies == HTTP_TRUSTED_PROXIES_NONE) {
		cerver_log_msg (
			"The limiters use the address of each connection: "
			"behind a proxy, set cerver_http_set_trusted_proxies () or all its clients are the same one"
		);
	}

	else if (http_cerver->trusted_proxies == HTTP_TRUSTED_PROXIES_ALL) {
		cerver_log_warning (
			"The limiters use the address of each client and every proxy is trusted: "
			"a client that reaches the cerver without a proxy can choose its address with a header"
		);
	}

}

u8 cerver_http_limiters_init (HttpCerver *http_cerver) {

	u8 errors = 0;
	bool by_address = false;

	for (const ListElement *le = cerver_http_limiters_first (http_cerver); le; le = le->next) {
		HttpLimiter *limiter = (HttpLimiter *) le->data;

		if (http_limiter_init (limiter)) {
			cerver_log_error ("Failed to init the limiter \"%s\"", limiter->name->str);
			errors = 1;
		}

		if (limiter->interval && !limiter->get_key) by_address = true;
	}

	if (by_address) cerver_http_limiters_log_proxies (http_cerver);

	return errors;

}

#pragma endregion

#pragma region rate

// the entry of the client, or the one that is free the soonest
static HttpLimiterEntry *http_limiter_bucket_find (HttpLimiterBucket *bucket, const u64 key) {

	HttpLimiterEntry *found = &bucket->entries[0];

	for (unsigned int idx = 1; (idx < HTTP_LIMITER_BUCKET_ENTRIES) && (found->key != key); idx++) {
		HttpLimiterEntry *entry = &bucket->entries[idx];
		if ((entry->key == key) || (entry->available < found->available)) found = entry;
	}

	return found;

}

u64 http_limiter_take (
	HttpLimiter *limiter, const void *key, const size_t length, const u64 now
) {

	u64 wait = 0;

	u64 hash = cerver_crypto_siphash (limiter->secret, key, length);
	if (!hash) hash = 1;

	HttpLimiterBucket *bucket = &limiter->buckets[hash & (limiter->n_buckets - 1)];

	(void) pthread_mutex_lock (&bucket->mutex);

	HttpLimiterEntry *entry = http_limiter_bucket_find (bucket, hash);

	const bool busy = entry->available > now;
	const bool replaced = busy && (entry->key != hash);

	const u64 start = (busy && !replaced) ? entry->available : now;
	const u64 ahead = start - now;
	if (ahead > limiter->tolerance) {
		wait = ahead - limiter->tolerance;
	}

	else {
		entry->key = hash;
		entry->available = start + limiter->interval;
	}

	(void) pthread_mutex_unlock (&bucket->mutex);

	if (replaced) CERVER_STATS_ADD (limiter->n_replaced, 1);

	return wait;

}

static u64 http_limiter_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * HTTP_LIMITER_NANOSECONDS_PER_SECOND) + (u64) now.tv_nsec;

}

// the address of the client in bytes, so each one has only one key in any way that it is written;
// the ones without a valid address share a key
static size_t http_limiter_address_key (
	const HttpReceive *http_receive, char *key
) {

	const HttpRequest *request = http_receive->request;

	int family = AF_UNSPEC;
	unsigned char address[HTTP_PROXY_ADDRESS_SIZE] = { 0 };

	if (!cerver_http_proxy_address_parse (request->client_ip, strlen (request->client_ip), &family, address)) {
		const Connection *connection = http_receive->cr->connection;
		const char *ip = connection ? connection->ip : NULL;
		if (ip) (void) cerver_http_proxy_address_parse (ip, strlen (ip), &family, address);
	}

	size_t length = 0;
	if (family == AF_INET) length = HTTP_LIMITER_IPV4_SIZE;
	else if (family == AF_INET6) length = HTTP_LIMITER_IPV6_PREFIX_SIZE;

	// the lengths tell an IPv4 from an IPv6
	key[0] = (char) length;
	(void) memcpy (key + 1, address, length);

	return length + 1;

}

// returns 0 when the request can continue, or the nanoseconds that it has to wait
static u64 http_limiter_check_rate (
	HttpLimiter *limiter, HttpReceive *http_receive
) {

	u64 wait = 0;

	// a rate that was set after the cerver started has no memory
	if (limiter->buckets && limiter->interval) {
		char key[HTTP_LIMITER_KEY_SIZE] = { 0 };
		size_t length = limiter->get_key ?
			limiter->get_key (http_receive, key) : http_limiter_address_key (http_receive, key);

		if (length > HTTP_LIMITER_KEY_SIZE) length = HTTP_LIMITER_KEY_SIZE;

		if (length) wait = http_limiter_take (limiter, key, length, http_limiter_now ());
	}

	return wait;

}

#pragma endregion

#pragma region receive

// the admin, the health and the ready routes are answered when the clients are being limited
static bool http_receive_is_limited (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return (http_receive->request->method != REQUEST_METHOD_OPTIONS)
		&& (http_receive->dispatch != HTTP_RECEIVE_DISPATCH_HEALTH)
		&& (http_receive->dispatch != HTTP_RECEIVE_DISPATCH_READY)
		&& !(endpoint && endpoint->resolved.limiter_exempt);

}

// the limiters of the request: the one of the cerver and then the one of its endpoint, only once if it is the same
static void http_limiter_select (
	const HttpReceive *http_receive, HttpLimiter *limiters[HTTP_RECEIVE_LIMITERS]
) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	limiters[0] = http_receive->http_cerver->limiter;
	limiters[1] = (endpoint && (endpoint->resolved.limiter != limiters[0])) ? endpoint->resolved.limiter : NULL;

	if ((limiters[0] || limiters[1]) && !http_receive_is_limited (http_receive)) {
		limiters[0] = NULL;
		limiters[1] = NULL;
	}

}

// the response has its own Retry-After; without memory, the fixed one does not have it
static void http_limiter_reject (
	HttpReceive *http_receive, const CerverHttpStatus status,
	const char *body, const size_t body_length,
	const u64 seconds, HttpResponse *fixed
) {

	char retry_after[HTTP_LIMITER_RETRY_AFTER_SIZE] = { 0 };
	(void) snprintf (retry_after, HTTP_LIMITER_RETRY_AFTER_SIZE, "%llu", (unsigned long long) seconds);

	HttpResponse *response = http_response_create (status, body, body_length);
	const bool complete = response
		&& !http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_JSON)
		&& !http_response_add_content_length_header (response, body_length)
		&& !http_response_header_add_with_name (response, "Retry-After", retry_after);

	(void) http_receive_reject (http_receive, complete ? response : fixed, HTTP_RECEIVE_STATUS_REJECTED);

	// it is also rejected when its authentication handler sent a response, so its files are removed
	http_receive->receive_status = HTTP_RECEIVE_STATUS_REJECTED;

	http_response_delete (response);

}

bool http_receive_limit_rate (HttpReceive *http_receive) {

	bool limited = false;

	HttpLimiter *limiters[HTTP_RECEIVE_LIMITERS];
	http_limiter_select (http_receive, limiters);

	for (unsigned int idx = 0; (idx < HTTP_RECEIVE_LIMITERS) && !limited; idx++) {
		HttpLimiter *limiter = limiters[idx];
		const u64 wait = limiter ? http_limiter_check_rate (limiter, http_receive) : 0;

		if (wait) {
			limited = true;
			CERVER_STATS_ADD (limiter->n_limited, 1);

			http_limiter_reject (
				http_receive, HTTP_STATUS_TOO_MANY_REQUESTS,
				http_limiter_limited_body, sizeof (http_limiter_limited_body) - 1,
				((wait - 1) / HTTP_LIMITER_NANOSECONDS_PER_SECOND) + 1, too_many_requests_error
			);
		}
	}

	return limited;

}

void http_receive_limit_release (HttpReceive *http_receive) {

	for (unsigned int idx = 0; idx < HTTP_RECEIVE_LIMITERS; idx++) {
		HttpLimiter *limiter = http_receive->limiters_taken[idx];
		if (limiter) {
			http_receive->limiters_taken[idx] = NULL;
			(void) __atomic_sub_fetch (&limiter->n_concurrent, 1, __ATOMIC_SEQ_CST);
		}
	}

}

// the count never goes over the maximum: two requests do not take the last place, and one that is rejected does not
// take the one that another request gives back meanwhile
bool http_limiter_place_take (HttpLimiter *limiter) {

	bool taken = false;

	unsigned int count = __atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST);
	while (!taken && (count < limiter->max_concurrent)) {
		taken = __atomic_compare_exchange_n (
			&limiter->n_concurrent, &count, count + 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
		);
	}

	return taken;

}

bool http_receive_limit_concurrent (HttpReceive *http_receive) {

	bool limited = false;

	HttpLimiter *limiters[HTTP_RECEIVE_LIMITERS];
	http_limiter_select (http_receive, limiters);

	for (unsigned int idx = 0; (idx < HTTP_RECEIVE_LIMITERS) && !limited; idx++) {
		HttpLimiter *limiter = limiters[idx];
		if (limiter && limiter->max_concurrent) {
			limited = !http_limiter_place_take (limiter);

			if (!limited) {
				http_receive->limiters_taken[idx] = limiter;
			}

			else {
				CERVER_STATS_ADD (limiter->n_saturated, 1);

				http_receive_limit_release (http_receive);
			}
		}
	}

	if (limited) {
		http_limiter_reject (
			http_receive, HTTP_STATUS_SERVICE_UNAVAILABLE,
			http_limiter_saturated_body, sizeof (http_limiter_saturated_body) - 1,
			HTTP_LIMITER_SATURATED_RETRY_AFTER, service_unavailable_error
		);
	}

	return limited;

}

#pragma endregion
