#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pthread.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/events.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "cerver/http/events/internal.h"

#include "../test.h"
#include "../websockets/raw.h"
#include "tls.h"

// the live events with TLS: events of many sizes, larger than a record, that sockets take by parts. Every byte of a
// client is checked, and one that does not read is closed while the other ones go on

// the port after the ones of the deferred responses
#define EVENTS_TLS_PORT						(TLS_TEST_PORT_BASE + (1 << 9) + (1 << 7) + (1 << 2))

#define EVENTS_TLS_THREADS					(1 << 2)
#define EVENTS_TLS_CLIENTS					(1 << 3)
#define EVENTS_TLS_TOTAL					(1 << 8)
#define EVENTS_TLS_SIZE						(1 << 15)
#define EVENTS_TLS_QUEUE					(1 << 23)
// more than the sockets of a client that does not read
#define EVENTS_TLS_STUCK_TOTAL				(1 << 10)
#define EVENTS_TLS_TEXT_SIZE				(1 << 7)
#define EVENTS_TLS_ATTEMPTS					(1 << 11)
#define EVENTS_TLS_INTERVAL					(1 << 12)

static const char events_tls_channel[] = "tls";

typedef struct EventsTlsClient {

	pthread_t thread;
	RawTls *raw;
	char buffer[EVENTS_TLS_SIZE];
	size_t position;
	size_t size;

} EventsTlsClient;

static void events_tls_listen (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);
	(void) http_event_stream_join (stream, events_tls_channel);
	(void) http_event_stream_ready (stream);

}

static void *events_tls_server (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

// the sizes go around the ones of a record
static size_t events_tls_size (const unsigned int number) {

	return 1 + ((number * 4099) % (EVENTS_TLS_SIZE - 1));

}

static int events_tls_byte (EventsTlsClient *client) {

	int byte = -1;

	if (client->position == client->size) {
		client->position = 0;
		client->size = 0;
		(void) SSL_read_ex (client->raw->ssl, client->buffer, sizeof (client->buffer), &client->size);
	}

	if (client->position < client->size) {
		byte = (unsigned char) client->buffer[client->position];
		client->position += 1;
	}

	return byte;

}

static void events_tls_expect (EventsTlsClient *client, const char *text) {

	for (const char *next = text; *next; next++) test_check_int_eq (events_tls_byte (client), (unsigned char) *next, NULL);

}

static void events_tls_open (EventsTlsClient *client, const TestCertificates *certificates) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));
	options.authority = certificates->authority;

	client->position = 0;
	client->size = 0;
	client->raw = raw_tls_connect (EVENTS_TLS_PORT, &options);
	test_check_true (client->raw->connected);

	const char request[] = "GET /listen HTTP/1.1\r\nHost: localhost\r\n\r\n";
	size_t written = 0;
	test_check_int_eq (SSL_write_ex (client->raw->ssl, request, strlen (request), &written), 1, NULL);

}

static void *events_tls_client (void *client_ptr) {

	EventsTlsClient *client = (EventsTlsClient *) client_ptr;

	// the headers
	unsigned int ends = 0;
	while (ends < 4) {
		const int byte = events_tls_byte (client);
		test_check_int_gt (byte, -1);
		ends = (byte == ((ends % 2) ? '\n' : '\r')) ? (ends + 1) : 0;
	}

	// the time to connect again, of four digits
	events_tls_expect (client, "d\r\nretry: ");
	for (unsigned int idx = 0; idx < 4; idx++) test_check_int_gt (events_tls_byte (client), '0' - 1);
	events_tls_expect (client, "\n\n\r\n");

	for (unsigned int number = 1; number <= EVENTS_TLS_TOTAL; number++) {
		char id[EVENTS_TLS_TEXT_SIZE];
		const int id_length = snprintf (id, sizeof (id), "id: %u\ndata: ", number);

		char start[EVENTS_TLS_TEXT_SIZE];
		(void) snprintf (start, sizeof (start), "%zx\r\n", (size_t) id_length + events_tls_size (number) + 2);

		events_tls_expect (client, start);
		events_tls_expect (client, id);
		for (size_t idx = 0; idx < events_tls_size (number); idx++) {
			test_check_int_eq (events_tls_byte (client), 'a' + (int) (number % 26), NULL);
		}
		events_tls_expect (client, "\n\n\r\n");
	}

	// the channel is closed
	events_tls_expect (client, "0\r\n\r\n");
	test_check_int_eq (events_tls_byte (client), -1, NULL);

	return NULL;

}

static void events_tls_publish (HttpCerver *http_cerver, char *data, const unsigned int number) {

	char id[EVENTS_TLS_TEXT_SIZE];
	(void) snprintf (id, sizeof (id), "%u", number);

	const size_t length = events_tls_size (number);
	(void) memset (data, 'a' + (int) (number % 26), length);

	const HttpEvent event = { NULL, id, data, length };
	test_check_unsigned_eq (
		http_cerver_events_publish (http_cerver, events_tls_channel, &event, NULL), HTTP_EVENT_PUBLISH_TAKEN, NULL
	);

}

static void events_tls_wait (HttpCerver *http_cerver, const unsigned int expected) {

	unsigned int found = expected + 1;
	for (unsigned int attempt = 0; (found != expected) && (attempt < (EVENTS_TLS_ATTEMPTS * test_time_scale ())); attempt++) {
		found = http_cerver_events_count (http_cerver, events_tls_channel);
		if (found != expected) (void) usleep (EVENTS_TLS_INTERVAL);
	}

	test_check_unsigned_eq (found, expected, NULL);

}

void tls_tests_events (const TestCertificates *certificates) {

	(void) printf ("Testing TLS live events...\n");

	Cerver *cerver = cerver_create_web ("tls-events", EVENTS_TLS_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, EVENTS_TLS_THREADS);

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL
	);
	test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_events_limits (http_cerver, 0, EVENTS_TLS_QUEUE, 0, 0);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "listen", events_tls_listen);

	pthread_t server;
	test_check_int_eq (pthread_create (&server, NULL, events_tls_server, cerver), 0, NULL);
	(void) close (raw_connect (EVENTS_TLS_PORT));

	char *data = (char *) malloc (EVENTS_TLS_SIZE);
	EventsTlsClient *clients = (EventsTlsClient *) calloc (EVENTS_TLS_CLIENTS + 1, sizeof (EventsTlsClient));

	for (unsigned int idx = 0; idx < EVENTS_TLS_CLIENTS; idx++) events_tls_open (&clients[idx], certificates);
	events_tls_wait (http_cerver, EVENTS_TLS_CLIENTS);

	for (unsigned int idx = 0; idx < EVENTS_TLS_CLIENTS; idx++) {
		test_check_int_eq (pthread_create (&clients[idx].thread, NULL, events_tls_client, &clients[idx]), 0, NULL);
	}

	for (unsigned int number = 1; number <= EVENTS_TLS_TOTAL; number++) events_tls_publish (http_cerver, data, number);

	// what is in the queue leaves before the end; the time for it starts when the channel is closed
	for (unsigned int attempt = 0; attempt < EVENTS_TLS_ATTEMPTS; attempt++) {
		if (__atomic_load_n (&http_cerver->events->n_sent, __ATOMIC_RELAXED) >= (EVENTS_TLS_CLIENTS * (EVENTS_TLS_TOTAL + 1))) break;
		(void) usleep (EVENTS_TLS_INTERVAL * test_time_scale ());
	}

	test_check_unsigned_eq (http_cerver_events_close (http_cerver, events_tls_channel), EVENTS_TLS_CLIENTS, NULL);

	for (unsigned int idx = 0; idx < EVENTS_TLS_CLIENTS; idx++) {
		test_check_int_eq (pthread_join (clients[idx].thread, NULL), 0, NULL);
		raw_tls_close (clients[idx].raw);
	}

	events_tls_wait (http_cerver, 0);

	// nobody reads this one
	EventsTlsClient *stuck = &clients[EVENTS_TLS_CLIENTS];
	events_tls_open (stuck, certificates);
	events_tls_wait (http_cerver, 1);
	for (unsigned int number = 1; number <= EVENTS_TLS_STUCK_TOTAL; number++) events_tls_publish (http_cerver, data, number);
	events_tls_wait (http_cerver, 0);
	test_check_unsigned_eq (
		(unsigned int) __atomic_load_n (&http_cerver->events->n_closed[HTTP_EVENTS_CLOSE_SLOW], __ATOMIC_RELAXED), 1, NULL
	);
	raw_tls_close (stuck->raw);

	free (clients);
	free (data);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (server, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	(void) printf ("Done!\n");

}
