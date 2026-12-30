#include <signal.h>
#include <stdlib.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/gateway/gateway.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>
#include <cerver/utils/utils.h>

// this cerver sends the requests of /api/items to two servers, without a thread for each one, and answers the other
// ones by itself

// ./bin/examples/web/gateway http://127.0.0.1:8081 http://127.0.0.1:8082
// curl http://127.0.0.1:8080/api/items/5

#define GATEWAY_PORT					8080

#define GATEWAY_PREFIX					"/api/items"

// a request can upload up to this
#define GATEWAY_MAX_BODY_SIZE			((size_t) 1 << 30)

// the ones that come before /api/items take twice the requests
#define GATEWAY_FIRST_WEIGHT			2
#define GATEWAY_WEIGHT					1

Cerver *web_cerver = NULL;

// correctly closes any on-going server and process when quitting the appplication
void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

// GET /
void main_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_json_message (context, HTTP_STATUS_OK, "The gateway works!");

}

static u8 gateway_set (CerverHttp *http_cerver, const int n_servers, const char **servers) {

	CerverHttpGateway *gateway = cerver_http_gateway_create (http_cerver, GATEWAY_PREFIX);

	u8 errors = gateway ? 0 : 1;

	for (int idx = 0; !errors && (idx < n_servers); idx++) {
		errors = cerver_http_gateway_add_server (gateway, servers[idx], idx ? GATEWAY_WEIGHT : GATEWAY_FIRST_WEIGHT);
	}

	// the settings of its routes are the ones of any group
	if (!errors) cerver_http_group_set_max_body_size (cerver_http_gateway_get_group (gateway), GATEWAY_MAX_BODY_SIZE);

	return errors;

}

int main (int argc, const char **argv) {

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	int code = EXIT_FAILURE;

	cerver_init ();

	cerver_version_print_full ();

	if (argc < 2) {
		cerver_log_error ("Usage: %s <server> [server...]", argv[0]);
	}

	else {
		web_cerver = cerver_create_web ("web-cerver", GATEWAY_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);

		if (web_cerver) {
			CerverHttp *http_cerver = cerver_http_get (web_cerver);

			CerverHttpGroup *root = cerver_http_group_create (http_cerver, "/");
			(void) cerver_http_group_root_add (root, REQUEST_METHOD_GET, main_handler);

			if (!gateway_set (http_cerver, argc - 1, argv + 1) && !cerver_start (web_cerver)) code = EXIT_SUCCESS;

			(void) cerver_teardown (web_cerver);
		}

		else cerver_log_error ("Failed to create the web cerver!");
	}

	cerver_end ();

	return code;

}
