#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/core/internal.h"
#include "cerver/network/network.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/health.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/responses/response.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"

#define HTTP_HEALTH_BACKLOG						16

#define HTTP_HEALTH_PIPE_READ					0
#define HTTP_HEALTH_PIPE_WRITE					1

// the milliseconds before a new connection is tried again, when one could not be accepted
#define HTTP_HEALTH_ACCEPT_INTERVAL				100

#define HTTP_HEALTH_RESPONSE(status, headers, body, length)		\
	"HTTP/1.1 " status "\r\n"									\
	"Content-Type: application/json\r\n"						\
	"Content-Length: " length "\r\n"							\
	"Cache-Control: no-store\r\n"								\
	headers														\
	"Connection: close\r\n"										\
	"\r\n"														\
	body

static const char http_health_ok[] = {
	HTTP_HEALTH_RESPONSE ("200 OK", "", "{\"status\": \"ok\"}", "16")
};

static const char http_health_unavailable[] = {
	HTTP_HEALTH_RESPONSE (
		"503 Service Unavailable", "Retry-After: " HTTP_RESPONSE_RETRY_AFTER_SECONDS "\r\n",
		"{\"status\": \"unavailable\"}", "25"
	)
};

static const char http_health_not_found[] = {
	HTTP_HEALTH_RESPONSE ("404 Not Found", "", "{\"error\": \"Not found!\"}", "23")
};

static const char http_health_headers_end[] = { "\r\n\r\n" };

struct _HttpHealth {

	const HttpCerver *http_cerver;

	struct sockaddr_storage address;

	// read by any thread with __atomic
	u16 port;

	int sock;
	// a byte stops the thread
	int stop_pipe[2];

	pthread_t thread;
	bool running;

};

typedef struct _HttpHealth HttpHealth;

#pragma region ready

bool http_cerver_is_ready (const HttpCerver *http_cerver) {

	bool ready = false;

	if (http_cerver && http_cerver->cerver) {
		const Cerver *cerver = http_cerver->cerver;

		ready = cerver_is_running (cerver)
			&& (!cerver->thpool || !thpool_is_full (cerver->thpool));
	}

	return ready;

}

#pragma endregion

#pragma region connection

// waits for the socket until the deadline, a stop also ends the wait
// returns true if the socket is ready
static bool http_health_wait (
	const HttpHealth *health, const int fd, const struct timespec *deadline
) {

	struct pollfd fds[2] = {
		{ fd, POLLIN, 0 }, { health->stop_pipe[HTTP_HEALTH_PIPE_READ], POLLIN, 0 }
	};

	int ready = -1;
	bool retry = true;
	while (retry) {
		const int remaining = socket_deadline_remaining (deadline);
		ready = (remaining > 0) ? poll (fds, 2, remaining) : 0;
		retry = (ready < 0) && (errno == EINTR);
	}

	return (ready > 0) && fds[0].revents && !fds[1].revents;

}

// reads until the end of the headers, or what the client sent before it stopped
static void http_health_read (
	const HttpHealth *health, const int fd, const struct timespec *deadline, char *request
) {

	size_t length = 0;
	bool reading = true;
	while (reading && http_health_wait (health, fd, deadline)) {
		const ssize_t received = recv (fd, request + length, HTTP_HEALTH_REQUEST_SIZE - length, 0);
		if (received > 0) {
			length += (size_t) received;
			request[length] = '\0';

			reading = (length < HTTP_HEALTH_REQUEST_SIZE) && !strstr (request, http_health_headers_end);
		}

		else {
			reading = (received < 0) && ((errno == EAGAIN) || (errno == EINTR));
		}
	}

}

static bool http_health_target_is (
	const char *target, const size_t length, const char *path
) {

	return (length == strlen (path)) && !memcmp (target, path, length);

}

// the request has a complete first line
static const char *http_health_select (
	const HttpHealth *health, const char *target, size_t *response_size
) {

	const char *response = http_health_not_found;
	*response_size = sizeof (http_health_not_found);

	// a target without the version after it is not one of HTTP/1
	const size_t length = strcspn (target, " ?\r\n");
	const char *end = target + strcspn (target, " \r\n");

	if (*end == ' ') {
		const bool ready = http_health_target_is (target, length, "/ready");

		if (http_health_target_is (target, length, "/health") || (ready && http_cerver_is_ready (health->http_cerver))) {
			response = http_health_ok;
			*response_size = sizeof (http_health_ok);
		}

		else if (ready) {
			response = http_health_unavailable;
			*response_size = sizeof (http_health_unavailable);
		}
	}

	return response;

}

static void http_health_answer (
	const HttpHealth *health, const int fd, const char *request
) {

	const bool head = !strncmp (request, "HEAD ", 5);
	const bool get = !strncmp (request, "GET ", 4);

	size_t size = sizeof (http_health_not_found);
	const char *response = http_health_not_found;
	if (head || get) response = http_health_select (health, request + (head ? 5 : 4), &size);

	// the response always fits in the empty buffer of the socket
	const size_t length = head ?
		(size_t) (strstr (response, http_health_headers_end) - response) + strlen (http_health_headers_end) : size - 1;

	(void) send (fd, response, length, MSG_NOSIGNAL | MSG_DONTWAIT);

}

// unread bytes would reset the connection, and its client could lose the response
static void http_health_drain (const int fd) {

	char buffer[HTTP_HEALTH_REQUEST_SIZE];

	(void) shutdown (fd, SHUT_WR);

	size_t drained = 0;
	ssize_t received = 0;
	while (
		(drained < HTTP_RECEIVE_DRAIN_SIZE)
		&& ((received = recv (fd, buffer, sizeof (buffer), MSG_DONTWAIT)) > 0)
	) {
		drained += (size_t) received;
	}

}

static void http_health_handle (const HttpHealth *health, const int fd) {

	struct timespec deadline = { 0, 0 };
	socket_deadline_create_milliseconds (&deadline, HTTP_HEALTH_TIMEOUT);

	char request[HTTP_HEALTH_REQUEST_SIZE + 1] = { 0 };
	http_health_read (health, fd, &deadline, request);

	// a first line that does not fit is not one of its paths
	if (strchr (request, '\n') || (strlen (request) == HTTP_HEALTH_REQUEST_SIZE)) {
		http_health_answer (health, fd, request);

		http_health_drain (fd);
	}

	(void) close (fd);

}

static void *http_health_thread (void *health_ptr) {

	const HttpHealth *health = (const HttpHealth *) health_ptr;

	(void) thread_set_name ("cerver-health");

	struct pollfd fds[2] = {
		{ health->stop_pipe[HTTP_HEALTH_PIPE_READ], POLLIN, 0 }, { health->sock, POLLIN, 0 }
	};

	while (!fds[0].revents) {
		if ((poll (fds, 2, -1) > 0) && !fds[0].revents) {
			const int fd = accept4 (health->sock, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
			if (fd >= 0) http_health_handle (health, fd);

			// without fds the connection is still there, so the poll () would not wait
			else (void) poll (fds, 1, HTTP_HEALTH_ACCEPT_INTERVAL);
		}
	}

	return NULL;

}

#pragma endregion

#pragma region main

static void http_health_close_fd (int *fd) {

	if (*fd >= 0) (void) close (*fd);
	*fd = -1;

}

static void http_health_close (HttpHealth *health) {

	http_health_close_fd (&health->sock);
	http_health_close_fd (&health->stop_pipe[HTTP_HEALTH_PIPE_READ]);
	http_health_close_fd (&health->stop_pipe[HTTP_HEALTH_PIPE_WRITE]);

}

static void http_health_stop (HttpHealth *health) {

	if (__atomic_exchange_n (&health->running, false, __ATOMIC_SEQ_CST)) {
		// a child of the process can have a copy of the fds, so closing them would not wake the thread or free the port
		const ssize_t written = write (health->stop_pipe[HTTP_HEALTH_PIPE_WRITE], "", 1);
		(void) written;

		(void) shutdown (health->sock, SHUT_RDWR);

		(void) pthread_join (health->thread, NULL);

		http_health_close (health);
	}

}

void http_health_delete (void *health_ptr) {

	if (health_ptr) {
		http_health_stop ((HttpHealth *) health_ptr);

		free (health_ptr);
	}

}

u8 http_cerver_set_health_listener (
	HttpCerver *http_cerver, const char *address, const u16 port
) {

	u8 retval = 1;

	struct sockaddr_storage parsed;

	if (
		http_cerver
		&& !(http_cerver->health && __atomic_load_n (&http_cerver->health->running, __ATOMIC_SEQ_CST))
		&& !network_parse_address (address ? address : HTTP_HEALTH_DEFAULT_ADDRESS, port, &parsed)
	) {
		HttpHealth *health = http_cerver->health ?
			http_cerver->health : (HttpHealth *) calloc (1, sizeof (HttpHealth));

		if (health) {
			health->http_cerver = http_cerver;
			health->address = parsed;
			health->port = port;
			health->sock = -1;
			health->stop_pipe[HTTP_HEALTH_PIPE_READ] = -1;
			health->stop_pipe[HTTP_HEALTH_PIPE_WRITE] = -1;

			http_cerver->health = health;

			retval = 0;
		}
	}

	if (retval) {
		cerver_log_error (
			"http_cerver_set_health_listener () - failed to set %s port %u",
			address ? address : HTTP_HEALTH_DEFAULT_ADDRESS, port
		);
	}

	return retval;

}

u16 http_cerver_get_health_port (const HttpCerver *http_cerver) {

	return (http_cerver && http_cerver->health) ?
		__atomic_load_n (&http_cerver->health->port, __ATOMIC_SEQ_CST) : 0;

}

// returns the step that failed, NULL on success
static const char *http_health_open (HttpHealth *health) {

	const char *failed = NULL;

	struct sockaddr_storage address = health->address;

	health->sock = socket (address.ss_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

	if (health->sock < 0) failed = "failed to create its socket";
	else if (sock_set_reusable (health->sock)) failed = "failed to configure its socket";
	else if (
		bind (health->sock, (const struct sockaddr *) &address, sock_address_size (&address))
	) failed = "failed to bind its socket";
	else if (listen (health->sock, HTTP_HEALTH_BACKLOG)) failed = "listen () failed";
	else if (cerver_listener_read_address (health->sock, &address, &health->port)) failed = "failed to read its address";
	else if (pipe2 (health->stop_pipe, O_CLOEXEC)) failed = "failed to create its pipe";

	return failed;

}

u8 http_cerver_health_start (HttpCerver *http_cerver) {

	u8 retval = 0;

	HttpHealth *health = http_cerver ? http_cerver->health : NULL;
	if (health) {
		const char *failed = http_health_open (health);

		if (!failed) {
			// the thread must be able to be stopped as soon as it exists
			if (thread_create_joinable (&health->thread, http_health_thread, health)) failed = "failed to create its thread";
			else __atomic_store_n (&health->running, true, __ATOMIC_SEQ_CST);
		}

		if (failed) {
			const int error = errno;

			char description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
			cerver_log_error (
				"The health listener can not start in port %u - %s - errno %d (%s)",
				http_cerver_get_health_port (http_cerver), failed,
				error, strerror_r (error, description, sizeof (description))
			);

			http_health_close (health);

			errno = error;
			retval = 1;
		}

		else {
			cerver_log_msg ("The health listener is ready in port %u", http_cerver_get_health_port (http_cerver));
		}
	}

	return retval;

}

void http_cerver_health_stop (HttpCerver *http_cerver) {

	if (http_cerver && http_cerver->health) http_health_stop (http_cerver->health);

}

#pragma endregion
