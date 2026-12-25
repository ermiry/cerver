#include <stdbool.h>
#include <stddef.h>

#include <openssl/conf.h>
#include <openssl/core.h>
#include <openssl/core_dispatch.h>
#include <openssl/err.h>
#include <openssl/provider.h>
#include <openssl/ssl.h>

#include "tls.h"

// what an application does with the provider of TLS by itself, in its global library context: the tests of the key
// stores check that cerver leaves it as it was

bool test_library_configuration_load (const char *path) {

	const bool loaded = (CONF_modules_load_file (path, NULL, 0) == 1);

	ERR_clear_error ();

	return loaded;

}

bool test_library_minimum_is_1_3 (void) {

	SSL_CTX *ctx = SSL_CTX_new (TLS_server_method ());
	const bool retval = ctx && (SSL_CTX_get_min_proto_version (ctx) == TLS1_3_VERSION);
	SSL_CTX_free (ctx);

	ERR_clear_error ();

	return retval;

}

// a provider without algorithms: the default one opens the key
static int library_builtin_init (
	const OSSL_CORE_HANDLE *handle, const OSSL_DISPATCH *in, const OSSL_DISPATCH **out, void **context
) {

	static const OSSL_DISPATCH functions[] = { { 0, NULL } };

	(void) in;

	*out = functions;
	*context = (void *) handle;

	return 1;

}

bool test_library_builtin_add (const char *name) {

	return OSSL_PROVIDER_add_builtin (NULL, name, library_builtin_init) == 1;

}
