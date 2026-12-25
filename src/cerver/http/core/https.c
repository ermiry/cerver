#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <arpa/inet.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/core/listener.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/https.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/requests/internal.h"
#include "cerver/http/responses/prepared.h"
#include "cerver/http/routes/internal.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"

#pragma region request

// the connection whose TLS a request came in: a stream has none of its own
static HttpConnection *http_receive_tls_connection (const HttpReceive *http_receive) {

	HttpConnection *connection = http_receive->connection;
	if (connection && connection->carrier) connection = connection->carrier;

	return (connection && connection->tls) ? connection : NULL;

}

// a request can be parsed long after its bytes were read: it is known by where it starts in what its client sent
static bool http_receive_tls_is_early (const HttpConnection *connection) {

	const u64 start = connection->http2 ? connection->http2->block.start : connection->secure.request_start;

	return start < connection->secure.early_size;

}

void http_receive_tls_request (HttpReceive *http_receive) {

	const HttpConnection *connection = http_receive_tls_connection (http_receive);
	if (connection) {
		HttpRequestTls *tls = &http_receive->request->tls;

		tls->secure = true;
		tls->early_data = http_receive_tls_is_early (connection);
		tls->server_name = connection->secure.server_name;
		tls->client_certificate = tls_connection_peer_certificate (connection->tls);

		// made once, here: the threads that handle the streams of a connection only read its certificate
		if (tls->client_certificate) (void) tls_certificate_get_pem (tls->client_certificate);
	}

}

#pragma endregion
