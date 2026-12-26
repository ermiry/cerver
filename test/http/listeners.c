#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <pthread.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#include <sys/socket.h>
#include <sys/time.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>

#include <cerver/handler/events.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"

#include "http.h"

// a real cerver with two ports: a route that is limited to one of them does not exist in the other

#define LISTENERS_ADDRESS				"127.0.0.1"
#define LISTENERS_THREADS				4
#define LISTENERS_CONNECTION_QUEUE		16
#define LISTENERS_POLL_TIMEOUT			100

#define LISTENERS_CLIENTS				4
#define LISTENERS_REQUESTS				64

#define LISTENERS_REQUEST_SIZE			512
#define LISTENERS_RESPONSE_SIZE			2048
#define LISTENERS_TIMEOUT_SECONDS		16

static unsigned int listeners_started = 0;
static unsigned int listeners_authentications = 0;

static u16 listeners_ports[2] = { 0, 0 };

static void *listeners_started_event (void *event_data_ptr) {

	test_counter_add (&listeners_started);

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	return NULL;

}

// a connection takes the option of the socket that accepted it: its responses do not wait for the ACK of the one before
static void listeners_check_no_delay (const HttpReceive *http_receive) {

	int enabled = 0;
	socklen_t length = sizeof (int);
	test_check_int_eq (
		getsockopt (http_receive->cr->connection->socket->sock_fd, IPPROTO_TCP, TCP_NODELAY, &enabled, &length), 0, NULL
	);

	test_check (enabled, "the responses of a connection wait for the ACK of the one before");

}

static void listeners_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	listeners_check_no_delay (http_receive);

	HttpResponse *response = http_response_create_json_key_value (HTTP_STATUS_OK, "msg", "served");
	(void) http_response_send (response, http_receive);
	http_response_delete (response);

}

static unsigned int listeners_authentication_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

	test_counter_add (&listeners_authentications);

	return 0;

}

static Cerver *listeners_cerver_create (const CerverHandlerType handler_type, u32 *internal) {

	Cerver *cerver = cerver_create_web ("http-listeners", 0, LISTENERS_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	test_check_unsigned_eq (cerver_set_bind_address (cerver, LISTENERS_ADDRESS), 0, NULL);
	test_check_unsigned_eq (cerver_listener_add (cerver, LISTENERS_ADDRESS, 0, internal), 0, NULL);

	cerver_set_handler_type (cerver, handler_type);
	cerver_set_thpool_n_threads (cerver, LISTENERS_THREADS);
	cerver_set_poll_time_out (cerver, LISTENERS_POLL_TIMEOUT);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_STARTED, listeners_started_event, NULL, NULL, false, false
	);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	HttpGroup *group = http_cerver_group_create (http_cerver, "internal");
	http_group_set_listener (group, *internal);
	http_group_set_auth (group, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_group_set_authentication_handler (group, listeners_authentication_handler);
	test_check_ptr (http_group_get (group, "metrics", listeners_handler));
	test_check_ptr (http_group_post (group, "metrics", listeners_handler));

	HttpGroup *everywhere = http_cerver_group_create (http_cerver, "everywhere");
	test_check_ptr (http_group_get (everywhere, "", listeners_handler));

	return cerver;

}

static void *listeners_cerver_thread (void *cerver_ptr) {

	test_check_unsigned_eq (cerver_start ((Cerver *) cerver_ptr), 0, NULL);

	return NULL;

}

static int listeners_connect (const u16 port) {

	const int sock_fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (sock_fd >= 0, "failed to create the socket");

	const struct timeval timeout = { LISTENERS_TIMEOUT_SECONDS, 0 };
	(void) setsockopt (sock_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (struct timeval));

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	(void) inet_pton (AF_INET, LISTENERS_ADDRESS, &address.sin_addr);

	test_check_int_eq (
		connect (sock_fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, "failed to connect"
	);

	return sock_fd;

}

// asks for the close, the end of the connection is the end of the response
static void listeners_request (const u16 port, const char *line, const char *status) {

	const int sock_fd = listeners_connect (port);

	char request[LISTENERS_REQUEST_SIZE] = { 0 };
	const int len = snprintf (
		request, LISTENERS_REQUEST_SIZE,
		"%s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: 4\r\n\r\ndata", line
	);

	test_check (send (sock_fd, request, (size_t) len, MSG_NOSIGNAL) == (ssize_t) len, "failed to send");

	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	size_t received = 0;
	ssize_t n = 0;
	while ((n = recv (sock_fd, response + received, LISTENERS_RESPONSE_SIZE - 1 - received, 0)) > 0) {
		received += (size_t) n;
	}

	if ((n < 0) || strncmp (response, status, strlen (status))) {
		(void) printf ("%s in %u -> %s\n", line, port, response);
		test_check (false, "the response is not the expected one");
	}

	(void) close (sock_fd);

}

static void listeners_check_ports (void) {

	static const char *const lines[] = {
		"GET /internal/metrics", "HEAD /internal/metrics",
		"POST /internal/metrics", "OPTIONS /internal/metrics"
	};

	for (size_t idx = 0; idx < (sizeof (lines) / sizeof (lines[0])); idx++) {
		listeners_request (listeners_ports[0], lines[idx], "HTTP/1.1 404");
	}

	listeners_request (listeners_ports[0], "GET /everywhere", "HTTP/1.1 200");
	test_check_unsigned_eq (__atomic_load_n (&listeners_authentications, __ATOMIC_SEQ_CST), 0, NULL);

	listeners_request (listeners_ports[1], "GET /internal/metrics", "HTTP/1.1 200");
	listeners_request (listeners_ports[1], "POST /internal/metrics", "HTTP/1.1 200");
	listeners_request (listeners_ports[1], "OPTIONS /internal/metrics", "HTTP/1.1 204");
	listeners_request (listeners_ports[1], "GET /everywhere", "HTTP/1.1 200");
	test_check_unsigned_eq (__atomic_load_n (&listeners_authentications, __ATOMIC_SEQ_CST), 2, NULL);

}

// new connections in both ports at once: a recycled one never keeps the listener of the one before it
static void *listeners_client_thread (void *args) {

	(void) args;

	for (unsigned int idx = 0; idx < LISTENERS_REQUESTS; idx++) {
		const bool internal = idx & 1;
		listeners_request (
			listeners_ports[internal], "GET /internal/metrics", internal ? "HTTP/1.1 200" : "HTTP/1.1 404"
		);
	}

	return NULL;

}

static void test_http_listeners (const CerverHandlerType handler_type) {

	listeners_started = 0;
	listeners_authentications = 0;

	u32 internal = CERVER_LISTENER_MAIN;
	Cerver *cerver = listeners_cerver_create (handler_type, &internal);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, listeners_cerver_thread, cerver), 0, NULL);
	test_check_unsigned_eq (
		test_wait_counter (&listeners_started, 1, TEST_WAIT_SECONDS), 1, "the cerver did not start"
	);

	listeners_ports[0] = cerver_listener_get_port (cerver, CERVER_LISTENER_MAIN);
	listeners_ports[1] = cerver_listener_get_port (cerver, internal);

	listeners_check_ports ();

	pthread_t clients[LISTENERS_CLIENTS];
	for (unsigned int idx = 0; idx < LISTENERS_CLIENTS; idx++) {
		test_check_int_eq (pthread_create (&clients[idx], NULL, listeners_client_thread, NULL), 0, NULL);
	}

	for (unsigned int idx = 0; idx < LISTENERS_CLIENTS; idx++) (void) pthread_join (clients[idx], NULL);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	(void) pthread_join (thread, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

void http_tests_listeners (void) {

	(void) printf ("Testing HTTP routes of each listener...\n");

	test_http_listeners (CERVER_HANDLER_TYPE_POLL);
	test_http_listeners (CERVER_HANDLER_TYPE_THREADS);
	test_http_listeners (CERVER_HANDLER_TYPE_EVENTS);

	(void) printf ("Done!\n");

}
