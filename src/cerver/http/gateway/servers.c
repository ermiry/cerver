#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/http/gateway/internal.h"

// the bits of a random value that choose the second server
#define HTTP_GATEWAY_RANDOM_HALF			32

// a server that is out comes back with one request: the loop that moves its time is the one that sends it. One that
// takes too long gives its place to another one, so a slow client can not keep a server out
static bool http_gateway_server_try (HttpGatewayServer *server, const u64 now) {

	u64 until = __atomic_load_n (&server->out_until, __ATOMIC_ACQUIRE);

	const bool tries = (__atomic_load_n (&server->state, __ATOMIC_ACQUIRE) != HTTP_GATEWAY_SERVER_STATE_IN)
		&& (now >= until)
		&& __atomic_compare_exchange_n (
			&server->out_until, &until, now + HTTP_GATEWAY_SERVER_OUT_TIME, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		);

	if (tries) __atomic_store_n (&server->state, HTTP_GATEWAY_SERVER_STATE_TRIAL, __ATOMIC_RELEASE);

	return tries;

}

// one of the servers of a set, each one as many times as its weight; n_servers for an empty set
static unsigned int http_gateway_servers_pick (
	const HttpGatewayServer *servers, const unsigned int n_servers, const u64 set, const u64 random
) {

	u64 total = 0;
	for (unsigned int idx = 0; idx < n_servers; idx++) {
		if (set & ((u64) 1 << idx)) total += servers[idx].weight;
	}

	unsigned int picked = n_servers;

	if (total) {
		u64 left = random % total;

		for (unsigned int idx = 0; (picked == n_servers) && (idx < n_servers); idx++) {
			if (set & ((u64) 1 << idx)) {
				if (left < servers[idx].weight) picked = idx;
				else left -= servers[idx].weight;
			}
		}
	}

	return picked;

}

// the first one stays when they are equal: it was chosen by its weight
static bool http_gateway_server_is_less (const HttpGatewayServer *server, const HttpGatewayServer *other) {

	const u64 active = (u64) __atomic_load_n (&server->n_active, __ATOMIC_RELAXED);
	const u64 other_active = (u64) __atomic_load_n (&other->n_active, __ATOMIC_RELAXED);

	return (active * other->weight) < (other_active * server->weight);

}

// two servers and not all of them: with all of them, every loop would send to the same one at once
static unsigned int http_gateway_servers_balance (
	const HttpGatewayServer *servers, const unsigned int n_servers, const u64 set, const u64 random
) {

	unsigned int chosen = http_gateway_servers_pick (
		servers, n_servers, set, random & (((u64) 1 << HTTP_GATEWAY_RANDOM_HALF) - 1)
	);

	if (chosen < n_servers) {
		const unsigned int other = http_gateway_servers_pick (
			servers, n_servers, set & ~((u64) 1 << chosen), random >> HTTP_GATEWAY_RANDOM_HALF
		);

		if ((other < n_servers) && http_gateway_server_is_less (&servers[other], &servers[chosen])) chosen = other;
	}

	return chosen;

}

unsigned int http_gateway_servers_choose (
	HttpGatewayServer *servers, const unsigned int n_servers,
	const u64 now, const u64 random, bool *is_trial
) {

	unsigned int chosen = n_servers;
	u64 set = 0;

	*is_trial = false;

	for (unsigned int idx = 0; !*is_trial && (idx < n_servers); idx++) {
		if (__atomic_load_n (&servers[idx].state, __ATOMIC_ACQUIRE) == HTTP_GATEWAY_SERVER_STATE_IN) {
			set |= (u64) 1 << idx;
		}

		else if (http_gateway_server_try (&servers[idx], now)) {
			*is_trial = true;
			chosen = idx;
		}
	}

	if (!*is_trial) chosen = http_gateway_servers_balance (servers, n_servers, set, random);

	if (chosen < n_servers) (void) __atomic_add_fetch (&servers[chosen].n_active, 1, __ATOMIC_RELAXED);

	return chosen;

}

// the time is written before the state: who sees the server out sees also until when
static void http_gateway_server_out (HttpGatewayServer *server, const HttpGatewayServerState from, const u64 until) {

	unsigned int state = from;

	if (__atomic_load_n (&server->state, __ATOMIC_ACQUIRE) == state) {
		__atomic_store_n (&server->out_until, until, __ATOMIC_RELEASE);

		(void) __atomic_compare_exchange_n (
			&server->state, &state, HTTP_GATEWAY_SERVER_STATE_OUT, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		);
	}

}

void http_gateway_server_answered (HttpGatewayServer *server, const bool is_trial, const u64 now) {

	if (is_trial) __atomic_store_n (&server->in_since, now, __ATOMIC_RELEASE);

	__atomic_store_n (&server->n_failures, 0, __ATOMIC_RELEASE);

	// a response that arrives late does not bring back a server that is out: its trial does
	if (is_trial) __atomic_store_n (&server->state, HTTP_GATEWAY_SERVER_STATE_IN, __ATOMIC_RELEASE);

}

static void http_gateway_server_failed (
	HttpGatewayServer *server, const bool is_trial, const u64 started, const u64 now
) {

	if (is_trial) {
		http_gateway_server_out (server, HTTP_GATEWAY_SERVER_STATE_TRIAL, now + HTTP_GATEWAY_SERVER_OUT_TIME);
	}

	// the requests of before it came back can still end one after the other
	else if (
		(started >= __atomic_load_n (&server->in_since, __ATOMIC_ACQUIRE))
		&& (__atomic_add_fetch (&server->n_failures, 1, __ATOMIC_ACQ_REL) >= HTTP_GATEWAY_SERVER_FAILURES)
	) {
		http_gateway_server_out (server, HTTP_GATEWAY_SERVER_STATE_IN, now + HTTP_GATEWAY_SERVER_OUT_TIME);
	}

}

void http_gateway_server_end (
	HttpGatewayServer *server, const HttpGatewayServerResult result, const bool is_trial,
	const u64 started, const u64 now
) {

	(void) __atomic_sub_fetch (&server->n_active, 1, __ATOMIC_RELAXED);

	switch (result) {
		case HTTP_GATEWAY_SERVER_RESULT_ANSWERED: http_gateway_server_answered (server, is_trial, now); break;
		case HTTP_GATEWAY_SERVER_RESULT_FAILED: http_gateway_server_failed (server, is_trial, started, now); break;

		// a trial that says nothing is given to the next request
		case HTTP_GATEWAY_SERVER_RESULT_DROPPED:
			if (is_trial) http_gateway_server_out (server, HTTP_GATEWAY_SERVER_STATE_TRIAL, now);
			break;

		default: break;
	}

}
