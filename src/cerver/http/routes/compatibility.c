#include <stdio.h>
#include <stdlib.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/http/requests/request.h"
#include "cerver/http/routes/compatibility.h"
#include "cerver/http/routes/middleware.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/routes/tree.h"

static const char *http_compatibility_root_path = { "/" };

// the settings of a route are shared by all its methods
static void http_compatibility_settings (
	HttpEndpoint *endpoint, const HttpRoute *route
) {

	HttpRouteSettings *resolved = &endpoint->resolved;

	resolved->modifier = route->modifier;

	resolved->auth_type = route->auth_type;

	resolved->decode_data = route->decode_data;
	resolved->delete_decoded_data = route->delete_decoded_data;

	resolved->authentication_handler = route->authentication_handler;
	resolved->authentication_with_body = route->authentication_with_body;

	resolved->limiter = route->limiter;
	resolved->limiter_exempt = route->limiter_exempt;

	// the route owns its custom data
	resolved->custom_data = route->custom_data;
	resolved->delete_custom_data = NULL;

}

// the pool of a route is found like the one of an endpoint, the cerver must have it
// returns 0 on success, 1 on error (the cerver does not start)
static u8 http_compatibility_pool (
	HttpTree *tree, HttpEndpoint *endpoint, const HttpRoute *route
) {

	u8 errors = 0;

	if (route->pool_name) {
		if (route->pool_name->len < HTTP_POOL_NAME_SIZE) {
			(void) snprintf (endpoint->resolved.pool_name, HTTP_POOL_NAME_SIZE, "%s", route->pool_name->str);

			errors = http_tree_resolve_pool (tree, endpoint);
		}

		else {
			http_tree_error (
				tree, "route %s \"%s\" - the name of its pool is too long",
				http_request_method_to_string (endpoint->method), endpoint->path->str
			);

			errors = 1;
		}
	}

	return errors;

}

// creates the endpoint of a method of the route and adds it to the tree
// returns 1 if it was added
static size_t http_compatibility_translate_method (
	HttpTree *tree, HttpRoute *route, const String *path, const HttpRequestMethod method
) {

	size_t added = 0;

	HttpEndpoint *endpoint = http_endpoint_create (path->str, method, route->handlers[method]);
	if (endpoint) {
		endpoint->route = route;

		// the stats keep living in the route, so the admin routes still read them
		endpoint->stats = route->stats[method];
		endpoint->file_stats = route->file_stats;
		endpoint->owns_stats = false;

		http_compatibility_settings (endpoint, route);
		(void) http_compatibility_pool (tree, endpoint, route);
		(void) http_middlewares_append (&endpoint->resolved.middlewares, &tree->middlewares);

		if (!http_tree_insert (tree, endpoint, true)) {
			(void) dlist_insert_at_end_unsafe (tree->compatibility_endpoints, endpoint);
			added = 1;
		}

		else {
			http_endpoint_delete (endpoint);
		}
	}

	return added;

}

// translates a route and its children, the complete path is resolved from its parents,
// so a child that was added before its parent was attached gets its real path
static size_t http_compatibility_translate_route (
	HttpTree *tree, HttpRoute *route, const char *parent_path
) {

	size_t added = 0;

	char error[HTTP_TREE_ERROR_SIZE] = { 0 };
	if (http_tree_path_validate (route->actual->str, error, HTTP_TREE_ERROR_SIZE)) {
		http_tree_warning (
			"route \"%s\" under \"%s\" - %s - it is not registered with its children",
			route->actual->str, parent_path, error
		);

		return added;
	}

	String *path = http_tree_path_join (parent_path, route->actual->str);
	if (path) {
		str_delete (route->route);
		route->route = path;

		// the WebSocket connections are only for the endpoints of the routes tree
		if (route->modifier == HTTP_ROUTE_MODIFIER_WEB_SOCKET) {
			http_tree_warning (
				"route \"%s\" - the WebSocket modifier of a route is not supported, "
				"its requests are answered with 501, use http_group_web_socket_add ()",
				path->str
			);
		}

		for (unsigned int method = 0; method < REQUEST_METHOD_SIZE; method++) {
			if (route->handlers[method]) {
				added += http_compatibility_translate_method (tree, route, path, (HttpRequestMethod) method);
			}
		}

		for (ListElement *le = dlist_start (route->children); le; le = le->next) {
			added += http_compatibility_translate_route (tree, (HttpRoute *) le->data, path->str);
		}
	}

	return added;

}

// translates the routes of the first routes API (HttpRoute) to endpoints of the routes tree
// returns the number of endpoints that were added
size_t http_compatibility_translate (
	HttpTree *tree, const DoubleList *routes
) {

	size_t added = 0;

	if (tree && routes) {
		dlist_reset (tree->compatibility_endpoints);

		for (ListElement *le = dlist_start (routes); le; le = le->next) {
			added += http_compatibility_translate_route (
				tree, (HttpRoute *) le->data, http_compatibility_root_path
			);
		}
	}

	return added;

}
