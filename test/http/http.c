#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/http/core/admin.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/parser/parser.h>
#include <cerver/http/security/auth.h>

#include "cerver/http/core/connection.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/parser/api.h"

#include <cerver/threads/worker.h>

#include "../test.h"
#include "data.h"
#include "http.h"

const char *private_key = { "./test/http/keys/key.key" };
const char *public_key = { "./test/http/keys/key.pub" };

const char *base_token = { "eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9.eyJpYXQiOjE2MDc1NTU2ODYsImlkIjoiMTYwNzU1NTY4NiIsIm5hbWUiOiJFcmljayBTYWxhcyIsInJvbGUiOiJjb21tb24iLCJ1c2VybmFtZSI6ImVybWlyeSJ9.QIEZXo8vkthUPQzjozQNJ8P5ZTxbA6w2OWjeVplWVB2cs1ZySTRMvZ6Dh8dDe-CAHH4P9zcJumJIR0LWxZQ63O61c-cKZuupaPiI9qQaqql30oBnywznWCDkkXgkoTh683fSxoFR71Gzqp5e41mX-KxopH-Kh4Bz3eM3d27p-8tKOUGUlVk1AgWfGU2LFfTu1ZLkVYwo4ceGxHdntS1C_6IiutG8TLFjuKixgujIhK0ireG1cfAs7uvtGhWLXokLpvTbIrrjKSKLEjCcPh_yPpWeay0Y4yV1e5zSQKHiG7ry0D3qDWJcfHtjNLjAFb93TnpXtoXhftq_uL4d7BV16Y9ssQ5MpNoEh3bxHBgaCHOCGuCAVJfdDsRBT5C60_jme7S1utQ4qkpA8YbAoYKi58yGkHxnnYYbaYFQYSykbsYPFZ-4dieFlaIc5-m-vymwG--AMjfhu8Sdm0V0xA3Vq_9FzUIfXvo32-k0eH4QGPX6W8-FinR_Lj-Zj29mXfgALpTlF-m7Sbo3hVebnpwAFKZR495UBLL8B8u3MHB9XQxX6z4fHAxv5Nkftr4ShGRWwI_yVD73sLq44V9FEBQksoXLEBm5RqRC8qvhoxOIzbEYokd6MWLak1sZRUfIIqu65fERA5sMjs9JRnlYu7twP3Fk_VPy-tZBXXA7KTc3lkE" };
const char *bearer_token = { "Bearer eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9.eyJpYXQiOjE2MDc1NTU2ODYsImlkIjoiMTYwNzU1NTY4NiIsIm5hbWUiOiJFcmljayBTYWxhcyIsInJvbGUiOiJjb21tb24iLCJ1c2VybmFtZSI6ImVybWlyeSJ9.QIEZXo8vkthUPQzjozQNJ8P5ZTxbA6w2OWjeVplWVB2cs1ZySTRMvZ6Dh8dDe-CAHH4P9zcJumJIR0LWxZQ63O61c-cKZuupaPiI9qQaqql30oBnywznWCDkkXgkoTh683fSxoFR71Gzqp5e41mX-KxopH-Kh4Bz3eM3d27p-8tKOUGUlVk1AgWfGU2LFfTu1ZLkVYwo4ceGxHdntS1C_6IiutG8TLFjuKixgujIhK0ireG1cfAs7uvtGhWLXokLpvTbIrrjKSKLEjCcPh_yPpWeay0Y4yV1e5zSQKHiG7ry0D3qDWJcfHtjNLjAFb93TnpXtoXhftq_uL4d7BV16Y9ssQ5MpNoEh3bxHBgaCHOCGuCAVJfdDsRBT5C60_jme7S1utQ4qkpA8YbAoYKi58yGkHxnnYYbaYFQYSykbsYPFZ-4dieFlaIc5-m-vymwG--AMjfhu8Sdm0V0xA3Vq_9FzUIfXvo32-k0eH4QGPX6W8-FinR_Lj-Zj29mXfgALpTlF-m7Sbo3hVebnpwAFKZR495UBLL8B8u3MHB9XQxX6z4fHAxv5Nkftr4ShGRWwI_yVD73sLq44V9FEBQksoXLEBm5RqRC8qvhoxOIzbEYokd6MWLak1sZRUfIIqu65fERA5sMjs9JRnlYu7twP3Fk_VPy-tZBXXA7KTc3lkE" };

static const char *ermiry_com = { "https://ermiry.com" };

#pragma region main

static void test_http_cerver_new (void) {

	HttpCerver *http_cerver = http_cerver_new ();

	test_check_ptr (http_cerver);

	test_check_null_ptr (http_cerver->static_paths);

	test_check_null_ptr (http_cerver->routes);

	test_check_null_ptr (http_cerver->main_route);

	test_check_null_ptr (http_cerver->tree);

	test_check_null_ptr (http_cerver->default_handler);

	test_check_false (http_cerver->not_found_handler);
	test_check_null_ptr (http_cerver->not_found);

	test_check_int_eq (http_cerver->uploads_path_len, 0, NULL);

	test_check_unsigned_eq (http_cerver->uploads_file_mode, HTTP_CERVER_DEFAULT_UPLOADS_FILE_MODE, NULL);
	test_check_null_ptr (http_cerver->uploads_filename_generator);

	test_check_unsigned_eq (http_cerver->uploads_dir_mode, HTTP_CERVER_DEFAULT_UPLOADS_DIR_MODE, NULL);
	test_check_null_ptr (http_cerver->uploads_dirname_generator);

	test_check (http_cerver->uploads_delete_when_done == HTTP_CERVER_DEFAULT_UPLOADS_DELETE, NULL);

	test_check (http_cerver->jwt_alg == JWT_ALG_NONE, NULL);

	test_check_null_ptr (http_cerver->jwt_opt_key_name);
	test_check_null_ptr (http_cerver->jwt_private_key);

	test_check_null_ptr (http_cerver->jwt_opt_pub_key_name);
	test_check_null_ptr (http_cerver->jwt_public_key);

	HttpOrigin *origin = NULL;
	test_check_unsigned_eq (http_cerver->n_origins, 0, NULL);
	for (u8 i = 0; i < HTTP_ORIGINS_SIZE; i++) {
		origin = &http_cerver->origins_whitelist[i];
		test_check_int_eq (origin->len, 0, NULL);
		test_check_str_empty (origin->value);
	}

	test_check_null_ptr (http_cerver->custom_data);
	test_check_null_ptr (http_cerver->delete_custom_data);

	test_check_unsigned_eq (http_cerver->response_headers.count, 0, NULL);
	test_check_unsigned_eq (http_cerver->response_headers.length, 0, NULL);
	test_check_null_ptr (http_cerver->response_headers.fields);
	test_check_null_ptr (http_cerver->response_headers.buffer);

	test_check_unsigned_eq (http_cerver->n_incompleted_requests, 0, NULL);
	test_check_unsigned_eq (http_cerver->n_unhandled_requests, 0, NULL);

	test_check_unsigned_eq (http_cerver->n_catch_all_requests, 0, NULL);
	test_check_unsigned_eq (http_cerver->n_failed_auth_requests, 0, NULL);

	test_check (http_cerver->enable_admin_routes == HTTP_CERVER_DEFAULT_ENABLE_ADMIN, NULL);
	
	test_check (http_cerver->enable_admin_routes_auth == HTTP_CERVER_DEFAULT_ENABLE_ADMIN_AUTH, NULL);
	test_check (http_cerver->enable_admin_info_route == HTTP_CERVER_DEFAULT_ENABLE_ADMIN_INFO, NULL);
	test_check (http_cerver->enable_admin_head_handlers == HTTP_CERVER_DEFAULT_ENABLE_ADMIN_HEADS, NULL);
	test_check (http_cerver->enable_admin_options_handlers == HTTP_CERVER_DEFAULT_ENABLE_ADMIN_OPTIONS, NULL);

	test_check_unsigned_eq (http_cerver->admin_auth_type, HTTP_ROUTE_AUTH_TYPE_NONE, NULL);
	test_check_null_ptr (http_cerver->admin_decode_data);
	test_check_null_ptr (http_cerver->admin_delete_decoded_data);
	test_check_null_ptr (http_cerver->admin_auth_handler);

	test_check_null_ptr (http_cerver->admin_routes_custom_data);
	test_check_null_ptr (http_cerver->delete_admin_routes_custom_data);

	test_check (http_cerver->enable_admin_cors_headers == HTTP_CERVER_DEFAULT_ENABLE_ADMIN_CORS, NULL);
	test_check_int_eq (http_cerver->admin_origin.len, 0, NULL);
	test_check_str_empty (http_cerver->admin_origin.value);

	test_check_null_ptr (http_cerver->admin_file_systems_stats);
	test_check_null_ptr (http_cerver->admin_workers);
	test_check_null_ptr (http_cerver->admin_mutex);

	test_check_null_ptr (http_cerver->mutex);

	http_cerver_delete (http_cerver);

}

static HttpCerver *test_http_cerver_create (void) {

	HttpCerver *http_cerver = http_cerver_create (NULL);

	test_check_ptr (http_cerver);

	test_check_ptr (http_cerver->static_paths);

	test_check_ptr (http_cerver->routes);

	test_check_null_ptr (http_cerver->main_route);

	test_check_ptr (http_cerver->tree);

	test_check_ptr (http_cerver->default_handler);

	test_check_false (http_cerver->not_found_handler);
	test_check_ptr (http_cerver->not_found);

	test_check_int_eq (http_cerver->uploads_path_len, 0, NULL);

	test_check_unsigned_eq (http_cerver->uploads_file_mode, HTTP_CERVER_DEFAULT_UPLOADS_FILE_MODE, NULL);
	test_check_null_ptr (http_cerver->uploads_filename_generator);

	test_check_unsigned_eq (http_cerver->uploads_dir_mode, HTTP_CERVER_DEFAULT_UPLOADS_DIR_MODE, NULL);
	test_check_null_ptr (http_cerver->uploads_dirname_generator);

	test_check (http_cerver->uploads_delete_when_done == HTTP_CERVER_DEFAULT_UPLOADS_DELETE, NULL);

	test_check (http_cerver->jwt_alg == JWT_DEFAULT_ALG, NULL);

	test_check_null_ptr (http_cerver->jwt_opt_key_name);
	test_check_null_ptr (http_cerver->jwt_private_key);

	test_check_null_ptr (http_cerver->jwt_opt_pub_key_name);
	test_check_null_ptr (http_cerver->jwt_public_key);

	test_check_null_ptr (http_cerver->custom_data);
	test_check_null_ptr (http_cerver->delete_custom_data);

	test_check_unsigned_eq (http_cerver->response_headers.count, 0, NULL);
	test_check_unsigned_eq (http_cerver->response_headers.length, 0, NULL);
	test_check_null_ptr (http_cerver->response_headers.fields);
	test_check_null_ptr (http_cerver->response_headers.buffer);

	test_check_unsigned_eq (http_cerver->n_incompleted_requests, 0, NULL);
	test_check_unsigned_eq (http_cerver->n_unhandled_requests, 0, NULL);

	test_check_unsigned_eq (http_cerver->n_catch_all_requests, 0, NULL);
	test_check_unsigned_eq (http_cerver->n_failed_auth_requests, 0, NULL);

	test_check (http_cerver->enable_admin_routes == HTTP_CERVER_DEFAULT_ENABLE_ADMIN, NULL);
	
	test_check (http_cerver->enable_admin_routes_auth == HTTP_CERVER_DEFAULT_ENABLE_ADMIN_AUTH, NULL);
	test_check_unsigned_eq (http_cerver->admin_auth_type, HTTP_ROUTE_AUTH_TYPE_NONE, NULL);
	test_check_null_ptr (http_cerver->admin_decode_data);
	test_check_null_ptr (http_cerver->admin_delete_decoded_data);
	test_check_null_ptr (http_cerver->admin_auth_handler);

	test_check (http_cerver->enable_admin_cors_headers == HTTP_CERVER_DEFAULT_ENABLE_ADMIN_CORS, NULL);
	test_check_int_eq (http_cerver->admin_origin.len, 0, NULL);
	test_check_str_empty (http_cerver->admin_origin.value);

	test_check_ptr (http_cerver->admin_file_systems_stats);
	test_check_ptr (http_cerver->admin_workers);
	test_check_ptr (http_cerver->admin_mutex);

	test_check_ptr (http_cerver->mutex);

	return http_cerver;

}

#pragma endregion

#pragma region uploads

static void custom_uploads_filename_generator (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	const MultiPart *mpart = http_request_get_current_mpart (request);

	http_multi_part_set_generated_filename (
		mpart,
		"%d-%ld-%s",
		http_receive->cr->connection->socket->sock_fd,
		time (NULL),
		http_multi_part_get_filename (mpart)
	);

}

static void test_http_cerver_set_uploads_path (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	const char *uploads_path = { "/home/uploads" };

	http_cerver_set_uploads_path (http_cerver, uploads_path);

	test_check_str_eq (http_cerver->uploads_path, uploads_path, NULL);
	test_check_int_eq (http_cerver->uploads_path_len, (int) strlen (uploads_path), NULL);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_generate_uploads_path (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	const char *base_path = { "/home/ermiry" };
	const char *uploads_path = { "uploads" };
	const char *complete_uploads_path = { "/home/ermiry/uploads" };

	http_cerver_generate_uploads_path (http_cerver, "%s/%s", base_path, uploads_path);

	test_check_str_eq (http_cerver->uploads_path, complete_uploads_path, NULL);
	test_check_int_eq (http_cerver->uploads_path_len, (int) strlen (complete_uploads_path), NULL);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_set_uploads_file_mode (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	const unsigned int file_mode = 0600;

	http_cerver_set_uploads_file_mode (http_cerver, file_mode);

	test_check_unsigned_eq (http_cerver->uploads_file_mode, file_mode, NULL);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_set_uploads_filename_generator (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_set_uploads_filename_generator (http_cerver, custom_uploads_filename_generator);

	test_check_ptr_eq (http_cerver->uploads_filename_generator, custom_uploads_filename_generator);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_set_default_uploads_filename_generator (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_set_default_uploads_filename_generator (http_cerver);

	test_check_ptr_eq (http_cerver->uploads_filename_generator, http_cerver_default_uploads_filename_generator);

	http_cerver_delete (http_cerver);

}

#pragma endregion

#pragma region data

static void http_delete_custom_data (void *data_ptr) {

	if (data_ptr) free (data_ptr);

}

static void test_http_cerver_get_custom_data (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	test_check_null_ptr (http_cerver_get_custom_data (http_cerver));

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_set_custom_data (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	CustomData *custom_data = (CustomData *) malloc (sizeof (CustomData));

	http_cerver_set_custom_data (http_cerver, custom_data);

	test_check_ptr (http_cerver_get_custom_data (http_cerver));

	http_cerver_set_delete_custom_data (http_cerver, http_delete_custom_data);

	test_check_ptr_eq (http_cerver->delete_custom_data, http_delete_custom_data);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_set_default_delete_custom_data (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	CustomData *custom_data = (CustomData *) malloc (sizeof (CustomData));

	http_cerver_set_custom_data (http_cerver, custom_data);

	test_check_ptr (http_cerver_get_custom_data (http_cerver));

	http_cerver_set_default_delete_custom_data (http_cerver);

	test_check_ptr_eq (http_cerver->delete_custom_data, free);

	http_cerver_delete (http_cerver);

}

#pragma endregion

#pragma region admin

static void test_http_cerver_enable_admin_routes (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_routes (http_cerver, true);

	test_check_bool_eq (http_cerver->enable_admin_routes, true, NULL);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_enable_admin_info_route (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_info_route (http_cerver, true);

	test_check_bool_eq (http_cerver->enable_admin_info_route, true, NULL);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_enable_admin_head_handlers (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_routes (http_cerver, true);

	http_cerver_enable_admin_head_handlers (http_cerver, true);

	test_check_bool_eq (http_cerver->enable_admin_head_handlers, true, NULL);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_enable_admin_options_handlers (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_routes (http_cerver, true);

	http_cerver_enable_admin_options_handlers (http_cerver, true);

	test_check_bool_eq (http_cerver->enable_admin_options_handlers, true, NULL);

	http_cerver_delete (http_cerver);

}

static void *user_parse_from_json (void *user_json_ptr) {

	if (user_json_ptr) (void) printf ("user_json_ptr!");

	return NULL;

}

static void test_http_cerver_admin_bearer_auth_set_decode (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_routes (http_cerver, true);
	http_cerver_enable_admin_routes_authentication (http_cerver, HTTP_ROUTE_AUTH_TYPE_BEARER);

	test_check_unsigned_eq (http_cerver->admin_auth_type, HTTP_ROUTE_AUTH_TYPE_BEARER, NULL);

	http_cerver_admin_routes_auth_set_decode_data (
		http_cerver,
		user_parse_from_json, free
	);

	test_check_ptr_eq (http_cerver->admin_decode_data, user_parse_from_json);
	test_check_ptr_eq (http_cerver->admin_delete_decoded_data, free);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_admin_bearer_auth_to_json (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_routes (http_cerver, true);
	http_cerver_enable_admin_routes_authentication (http_cerver, HTTP_ROUTE_AUTH_TYPE_BEARER);

	test_check_unsigned_eq (http_cerver->admin_auth_type, HTTP_ROUTE_AUTH_TYPE_BEARER, NULL);

	http_cerver_admin_routes_auth_decode_to_json (http_cerver);

	test_check_ptr_eq (http_cerver->admin_decode_data, http_decode_data_into_json);
	test_check_ptr_eq (http_cerver->admin_delete_decoded_data, free);

	http_cerver_delete (http_cerver);

}

static unsigned int custom_authentication_handler (
	const HttpReceive *http_receive,
	const HttpRequest *request
) {

	(void) http_receive;

	unsigned int retval = 1;

	http_request_multi_parts_print (request);

	const char *key = http_request_multi_parts_get_value (request, "key");
	if (!strcmp (key, "okay")) {
		cerver_log_success ("Success auth!");

		retval = 0;
	}

	else {
		cerver_log_error ("Failed auth!");
	}

	return retval;

}

static void test_http_cerver_admin_custom_auth (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_routes (http_cerver, true);
	http_cerver_enable_admin_routes_authentication (http_cerver, HTTP_ROUTE_AUTH_TYPE_CUSTOM);

	test_check_unsigned_eq (http_cerver->admin_auth_type, HTTP_ROUTE_AUTH_TYPE_CUSTOM, NULL);

	http_cerver_admin_routes_set_authentication_handler (http_cerver, custom_authentication_handler);

	test_check_ptr_eq (http_cerver->admin_auth_handler, custom_authentication_handler);

	void *custom_data = (void *) malloc (sizeof (int));

	http_cerver_admin_routes_set_custom_data (http_cerver, custom_data);
	http_cerver_admin_routes_set_delete_custom_data (http_cerver, free);

	test_check_ptr_eq (http_cerver->admin_routes_custom_data, custom_data);
	test_check_ptr_eq (http_cerver->delete_admin_routes_custom_data, free);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_admin_cors_headers (void) {
	
	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_routes (http_cerver, true);
	http_cerver_enable_admin_cors_headers (http_cerver, true);

	test_check_bool_eq (http_cerver->enable_admin_cors_headers, true, NULL);

	http_cerver_admin_set_origin (http_cerver, ermiry_com);
	test_check_str_eq (http_cerver->admin_origin.value, ermiry_com, NULL);
	test_check_str_len (http_cerver->admin_origin.value, strlen (ermiry_com), NULL);
	test_check_int_eq (http_cerver->admin_origin.len, (int) strlen (ermiry_com), NULL);

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_admin_file_systems (void) {
	
	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_routes (http_cerver, true);

	http_cerver_register_admin_file_system (http_cerver, "/");

	http_cerver_delete (http_cerver);

}

static void test_http_cerver_register_admin_worker (void) {

	HttpCerver *http_cerver = test_http_cerver_create ();

	http_cerver_enable_admin_routes (http_cerver, true);

	Worker *worker = worker_create ();
	http_cerver_register_admin_worker (http_cerver, worker);

	// the http cerver only keeps a reference to its admin workers
	http_cerver_delete (http_cerver);

	worker_delete (worker);

}

#pragma endregion

#pragma region receive

static void test_http_receive_new (void) {

	HttpReceive *http_receive = http_receive_new ();

	test_check (http_receive->receive_status == HTTP_RECEIVE_STATUS_NONE, NULL);

	test_check_null_ptr (http_receive->cr);

	test_check_false (http_receive->keep_alive);

	test_check_null_ptr (http_receive->handler);

	test_check_null_ptr (http_receive->http_cerver);

	// the parser is embedded and empty until the receive is created for a connection
	test_check_null_ptr (http_receive_parser_read (http_receive)->data);
	test_check_null_ptr (http_receive_parser_read (http_receive)->settings);
	test_check_null_ptr (http_receive_parser_settings (http_receive)->on_url);
	test_check_false (http_receive->keep_alive_requested);
	test_check_unsigned_eq (http_receive->unparsed, 0, NULL);

	test_check_null_ptr (http_receive->mpart_parser);

	test_check_null_ptr (http_receive->request);

	test_check (http_receive->type == HTTP_RECEIVE_TYPE_NONE, NULL);
	test_check_null_ptr (http_receive->route);
	test_check_null_ptr (http_receive->served_file);

	test_check (http_receive->status == HTTP_STATUS_NONE, NULL);
	test_check_unsigned_eq (http_receive->sent, 0, NULL);

	test_check_null_ptr (http_receive->file_stats);

	http_receive_delete (http_receive);

}

static void test_http_receive_create (void) {

	// http_receive_create () reads the http cerver's configuration
	HttpCerver http_cerver;
	(void) memset (&http_cerver, 0, sizeof (HttpCerver));

	Cerver cerver;
	(void) memset (&cerver, 0, sizeof (Cerver));
	cerver.cerver_data = &http_cerver;

	CerverReceive cerver_receive;
	(void) memset (&cerver_receive, 0, sizeof (CerverReceive));
	cerver_receive.cerver = &cerver;

	HttpReceive *http_receive = http_receive_create (&cerver_receive);

	test_check (http_receive->receive_status == HTTP_RECEIVE_STATUS_NONE, NULL);

	test_check_ptr (http_receive->cr);
	test_check_ptr (http_receive_get_cerver_receive (http_receive));
	test_check_ptr (http_receive_get_cerver (http_receive));

	test_check_false (http_receive->keep_alive);

	test_check_ptr (http_receive->handler);

	test_check_ptr (http_receive->http_cerver);

	// the parser is embedded, it parses requests with the receive's own settings
	const llhttp_t *parser = http_receive_parser_read (http_receive);
	const llhttp_settings_t *settings = http_receive_parser_settings (http_receive);
	test_check (parser->data == http_receive, NULL);
	test_check (parser->settings == settings, NULL);
	test_check_unsigned_eq (parser->type, HTTP_REQUEST, NULL);
	// the parser takes any version, the receive decides the ones that are served
	test_check_unsigned_eq (parser->lenient_flags, LENIENT_VERSION, NULL);

	test_check_null_ptr (settings->on_message_begin);
	test_check_ptr (settings->on_url);
	test_check_ptr (settings->on_url_complete);
	test_check_null_ptr (settings->on_status);
	test_check_null_ptr (settings->on_method);
	test_check_null_ptr (settings->on_version);
	test_check_ptr (settings->on_header_field);
	test_check_null_ptr (settings->on_header_field_complete);
	test_check_ptr (settings->on_header_value);
	test_check_ptr (settings->on_header_value_complete);
	test_check_ptr (settings->on_headers_complete);
	test_check_ptr (settings->on_body);
	test_check_ptr (settings->on_message_complete);
	test_check_null_ptr (settings->on_chunk_header);
	test_check_null_ptr (settings->on_chunk_complete);
	test_check_null_ptr (settings->on_reset);

	test_check_null_ptr (http_receive->mpart_parser);

	test_check_ptr (http_receive->request);

	test_check (http_receive->type == HTTP_RECEIVE_TYPE_NONE, NULL);
	test_check_null_ptr (http_receive->route);
	test_check_null_ptr (http_receive->served_file);

	test_check (http_receive->status == HTTP_STATUS_NONE, NULL);
	test_check_unsigned_eq (http_receive->sent, 0, NULL);

	test_check_ptr (http_receive->file_stats);

	http_receive_delete (http_receive);

}

// the end of a request that was refused stops its parser, only the one of any other request is handled
static void test_http_receive_refused (void) {

	static const HttpReceiveStatus refused[] = {
		HTTP_RECEIVE_STATUS_TIMEOUT, HTTP_RECEIVE_STATUS_PARSER_ERROR, HTTP_RECEIVE_STATUS_LIMIT,
		HTTP_RECEIVE_STATUS_REJECTED, HTTP_RECEIVE_STATUS_UPLOAD_ERROR
	};

	static const HttpReceiveStatus handled[] = { HTTP_RECEIVE_STATUS_HEADERS, HTTP_RECEIVE_STATUS_BODY };

	HttpCerver http_cerver;
	(void) memset (&http_cerver, 0, sizeof (HttpCerver));

	Cerver cerver;
	(void) memset (&cerver, 0, sizeof (Cerver));
	cerver.cerver_data = &http_cerver;

	CerverReceive cerver_receive;
	(void) memset (&cerver_receive, 0, sizeof (CerverReceive));
	cerver_receive.cerver = &cerver;

	// the owner of a connection of an event loop is the one that handles the request
	HttpConnection connection;
	(void) memset (&connection, 0, sizeof (HttpConnection));

	for (size_t idx = 0; idx < (sizeof (refused) / sizeof (HttpReceiveStatus)); idx++) {
		HttpReceive *http_receive = http_receive_create (&cerver_receive);
		http_receive->connection = &connection;
		http_receive->receive_status = refused[idx];

		const llhttp_settings_t *settings = http_receive_parser_settings (http_receive);
		test_check_int_eq (settings->on_message_complete (http_receive_parser (http_receive)), HTTP_RECEIVE_PARSER_STOP, NULL);
		test_check (http_receive->receive_status == refused[idx], NULL);
		test_check (http_receive->pause == HTTP_RECEIVE_PAUSE_NONE, NULL);

		http_receive->connection = NULL;
		http_receive_delete (http_receive);
	}

	for (size_t idx = 0; idx < (sizeof (handled) / sizeof (HttpReceiveStatus)); idx++) {
		HttpReceive *http_receive = http_receive_create (&cerver_receive);
		http_receive->connection = &connection;
		http_receive->receive_status = handled[idx];

		const llhttp_settings_t *settings = http_receive_parser_settings (http_receive);
		test_check_int_eq (settings->on_message_complete (http_receive_parser (http_receive)), HPE_PAUSED, NULL);
		test_check (http_receive->receive_status == HTTP_RECEIVE_STATUS_COMPLETED, NULL);
		test_check (http_receive->pause == HTTP_RECEIVE_PAUSE_MESSAGE, NULL);

		http_receive->connection = NULL;
		http_receive_delete (http_receive);
	}

}

// the lenient flags of the cerver are set in the parser of each receive
static void test_http_receive_create_lenient (void) {

	HttpCerver http_cerver;
	(void) memset (&http_cerver, 0, sizeof (HttpCerver));

	test_check_unsigned_eq (http_cerver_get_parser_lenient (&http_cerver), HTTP_PARSER_LENIENT_NONE, NULL);
	test_check_unsigned_eq (http_cerver_get_parser_lenient (NULL), HTTP_PARSER_LENIENT_NONE, NULL);

	http_cerver_set_parser_lenient (&http_cerver, HTTP_PARSER_LENIENT_VERSION | HTTP_PARSER_LENIENT_HEADERS);
	test_check_unsigned_eq (http_cerver.parser_lenient, (LENIENT_VERSION | LENIENT_HEADERS), NULL);
	test_check_unsigned_eq (
		http_cerver_get_parser_lenient (&http_cerver), (HTTP_PARSER_LENIENT_VERSION | HTTP_PARSER_LENIENT_HEADERS), NULL
	);

	// the values that cerver has are the ones of llhttp, and a flag out of the table is dropped
	#define XX(num, name, string, description) \
		test_check_unsigned_eq ((unsigned int) HTTP_PARSER_LENIENT_##name, (unsigned int) LENIENT_##name, NULL);
	HTTP_PARSER_LENIENT_MAP(XX)
	#undef XX
	test_check_unsigned_eq (HTTP_PARSER_LENIENT_ALL, LLHTTP_LENIENT_ALL, NULL);

	http_cerver_set_parser_lenient (&http_cerver, HTTP_PARSER_LENIENT_ALL | LLHTTP_LENIENT_HEADER_VALUE_RELAXED);
	test_check_unsigned_eq (http_cerver_get_parser_lenient (&http_cerver), HTTP_PARSER_LENIENT_ALL, NULL);
	http_cerver_set_parser_lenient (&http_cerver, HTTP_PARSER_LENIENT_VERSION | HTTP_PARSER_LENIENT_HEADERS);

	test_check_str_eq (http_parser_lenient_to_string (HTTP_PARSER_LENIENT_VERSION), "version", NULL);
	test_check_str_eq (http_parser_lenient_to_string (HTTP_PARSER_LENIENT_NONE), "none", NULL);
	test_check_str_eq (http_parser_lenient_description (HTTP_PARSER_LENIENT_VERSION), "any HTTP version", NULL);

	Cerver cerver;
	(void) memset (&cerver, 0, sizeof (Cerver));
	cerver.cerver_data = &http_cerver;

	CerverReceive cerver_receive;
	(void) memset (&cerver_receive, 0, sizeof (CerverReceive));
	cerver_receive.cerver = &cerver;

	HttpReceive *http_receive = http_receive_create (&cerver_receive);
	test_check_ptr (http_receive);
	test_check_unsigned_eq (http_receive_parser_read (http_receive)->lenient_flags, (LENIENT_VERSION | LENIENT_HEADERS), NULL);
	http_receive_delete (http_receive);

	// the strict mode again for the next receives
	http_cerver_set_parser_lenient (&http_cerver, HTTP_PARSER_LENIENT_NONE);

	http_receive = http_receive_create (&cerver_receive);
	test_check_ptr (http_receive);
	test_check_unsigned_eq (http_receive_parser_read (http_receive)->lenient_flags, LENIENT_VERSION, NULL);
	http_receive_delete (http_receive);

}

#pragma endregion

static void http_tests_main (void) {

	(void) printf ("Testing HTTP main...\n");

	// main
	test_http_cerver_new ();

	// uploads
	test_http_cerver_set_uploads_path ();
	test_http_cerver_generate_uploads_path ();
	test_http_cerver_set_uploads_file_mode ();
	test_http_cerver_set_uploads_filename_generator ();
	test_http_cerver_set_default_uploads_filename_generator ();

	// data
	test_http_cerver_get_custom_data ();
	test_http_cerver_set_custom_data ();
	test_http_cerver_set_default_delete_custom_data ();

	// admin
	test_http_cerver_enable_admin_routes ();
	test_http_cerver_enable_admin_info_route ();
	test_http_cerver_enable_admin_head_handlers ();
	test_http_cerver_enable_admin_options_handlers ();
	test_http_cerver_admin_bearer_auth_set_decode ();
	test_http_cerver_admin_bearer_auth_to_json ();
	test_http_cerver_admin_custom_auth ();
	test_http_cerver_admin_cors_headers ();
	test_http_cerver_admin_file_systems ();
	test_http_cerver_register_admin_worker ();

	// receive
	test_http_receive_new ();
	test_http_receive_create ();
	test_http_receive_create_lenient ();
	test_http_receive_refused ();

	(void) printf ("Done!\n");

}

// the full matrix of test/disconnect.sh runs alone, without the other suites
#define DISCONNECT_ONLY_VARIABLE			"DISCONNECT_ONLY"
#define LISTENERS_ONLY_VARIABLE			"LISTENERS_ONLY"

// the connections that are kept run alone to be repeated, they hand each connection between threads
#define KEEPALIVE_ONLY_VARIABLE				"KEEPALIVE_ONLY"

// the pools of threads run alone to be repeated, their requests wait and move between threads
#define POOLS_ONLY_VARIABLE					"POOLS_ONLY"

// the remote authentication runs alone to be repeated, its requests wait in the loop
#define REMOTE_ONLY_VARIABLE				"REMOTE_ONLY"

// the deferred responses run alone to be repeated, their threads race with their loops
#define DEFERRED_ONLY_VARIABLE				"DEFERRED_ONLY"
#define EVENTS_ONLY_VARIABLE				"EVENTS_ONLY"

// the works after the responses run alone to be repeated, they race with the stop of their cerver
#define AFTER_ONLY_VARIABLE					"AFTER_ONLY"

// the stop delay runs alone to be repeated, its thread races with the signals and the stop of its cerver
#define LEAVE_ONLY_VARIABLE					"LEAVE_ONLY"

// the limits of a cerver with more requests than it can handle run alone to be repeated, they depend on their times
#define LOAD_ONLY_VARIABLE					"LOAD_ONLY"

// the responses cache runs alone to be repeated, its requests race with its invalidations
#define CACHE_ONLY_VARIABLE					"CACHE_ONLY"

// the relief of the pools whose clients do not read runs alone to be repeated
#define PRESSURE_ONLY_VARIABLE				"PRESSURE_ONLY"

// the send deadline that is renewed, with the 32 seconds of the default: its tests take minutes and only run alone
#define PROGRESS_ONLY_VARIABLE				"PROGRESS_ONLY"

int main (void) {

	test_output_init ();

	if (getenv (DISCONNECT_ONLY_VARIABLE)) {
		http_tests_disconnect ();
		return 0;
	}

	if (getenv (KEEPALIVE_ONLY_VARIABLE)) {
		http_tests_keepalive ();
		http_tests_compressed ();
		return 0;
	}

	if (getenv (POOLS_ONLY_VARIABLE)) {
		http_tests_pools ();
		return 0;
	}

	if (getenv (PRESSURE_ONLY_VARIABLE)) {
		http_tests_pressure ();
		return 0;
	}

	if (getenv (PROGRESS_ONLY_VARIABLE)) {
		http_tests_progress ();
		return 0;
	}

	if (getenv (REMOTE_ONLY_VARIABLE)) {
		http_tests_remote ();
		return 0;
	}

	if (getenv (DEFERRED_ONLY_VARIABLE)) {
		http_tests_deferred ();
		return 0;
	}

	if (getenv (EVENTS_ONLY_VARIABLE)) {
		http_tests_events ();
		return 0;
	}

	if (getenv (AFTER_ONLY_VARIABLE)) {
		http_tests_after ();
		return 0;
	}

	if (getenv (LEAVE_ONLY_VARIABLE)) {
		http_tests_leave ();
		return 0;
	}

	if (getenv (LOAD_ONLY_VARIABLE)) {
		http_tests_load ();
		return 0;
	}

	if (getenv (CACHE_ONLY_VARIABLE)) {
		http_tests_cache_key ();
		http_tests_cache ();
		http_tests_cache_rules ();
		http_tests_cache_times ();
		http_tests_cache_people ();
		http_tests_cache_variants ();
		http_tests_cache_routes ();
		return 0;
	}

	if (getenv (LISTENERS_ONLY_VARIABLE)) {
		http_tests_listeners ();
		return 0;
	}

	(void) printf ("Testing HTTP...\n");

	// before any other test has threads
	http_tests_server_children ();

	http_tests_main ();

	// unit tests
	http_tests_headers ();
	http_tests_methods ();
	http_tests_contents ();
	http_tests_origins ();
	http_tests_routes ();
	http_tests_tree ();
	http_tests_requests ();
	http_tests_responses ();
	http_tests_recycle ();
	http_tests_multiparts ();
	http_tests_urls ();
	http_tests_utils ();
	http_tests_date ();
	http_tests_conditional ();
	http_tests_compression ();
	http_tests_proxy ();

	http_tests_jwt ();

	// integration tests
	http_tests_origins_whitelist ();
	http_tests_origins_two_cervers ();
	http_tests_origins_from_cerver ();
	http_tests_jwt_encode ();
	http_tests_jwt_decode ();

	// the keys, the verification and the claims of the tokens
	http_tests_tokens ();

	http_tests_admin ();

	// the warnings of what the 2.1 deprecates
	http_tests_deprecated ();

	// the parser fed with every request split at every byte
	http_tests_receive ();

	// a real cerver: deadlines, overload policies, drain and signals
	http_tests_server ();

	// the relief of its pools when their clients do not read
	http_tests_pressure ();

	// the connections that are kept between requests
	http_tests_keepalive ();

	// the pairs that a query and a form can have
	http_tests_values ();

	// the bodies that cerver compresses in them
	http_tests_compressed ();

	// the pools of threads of the routes, and the health and ready routes
	http_tests_pools ();

	// a custom authentication that asks another service, without a thread while it waits in a loop
	http_tests_remote ();

	// the rate of each client and the max requests at the same time
	http_tests_limiter ();

	// the lines of the requests in JSON
	http_tests_log ();

	// the metrics of the application
	http_tests_metric ();

	// the ranges, the cache and the compressed files of the static paths
	http_tests_files ();

	http_tests_deferred ();

	// the streams of live events, that the cerver sends to the clients of a channel
	http_tests_events ();

	http_tests_after ();

	// the wait between the request to stop a cerver and its stop
	http_tests_leave ();

	// the time of the requests in the queues of the pools and in their endpoints, and the pool of the admin routes
	http_tests_load ();

	// the requests whose time ends while their handlers run
	http_tests_answer ();

	// the keys of the responses cache

	// the responses cache: its keys, and a real cerver whose answers are kept by the scope of who asks
	http_tests_cache_key ();
	http_tests_cache ();
	http_tests_cache_rules ();
	http_tests_cache_times ();
	http_tests_cache_people ();
	http_tests_cache_variants ();
	http_tests_cache_routes ();

	// a real cerver with two ports, and routes that are only served in one
	http_tests_listeners ();

	// the headers that cerver adds, entity tags, compression, streams and metrics
	http_tests_features ();

	// clients that leave in every part of the HTTP process
	http_tests_disconnect ();

	(void) printf ("\nDone with HTTP tests!\n\n");

	return 0;

}
