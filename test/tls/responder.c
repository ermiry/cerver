#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <openssl/ocsp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include "../test.h"
#include "tls.h"

// a responder of OCSP in the test: it answers when the test wants, whatever it is asked, with a good answer for the
// certificate of the server that the test signed

#define RESPONDER_URL_SIZE				64
#define RESPONDER_BUFFER_SIZE			(1 << 11)

// the requests that wait in the responder
#define RESPONDER_QUEUE					4

// the seconds that an accept waits for a cerver that never asks
#define RESPONDER_ACCEPT_SECONDS		16

// the seconds before now of the start of an answer
#define RESPONDER_ANSWER_AGE			(1L << 12)

struct TestResponder {

	int fd;
	unsigned char *der;
	int size;
	char url[RESPONDER_URL_SIZE];

};

static X509 *responder_certificate (const char *path) {

	BIO *file = BIO_new_file (path, "r");
	X509 *certificate = file ? PEM_read_bio_X509 (file, NULL, NULL, NULL) : NULL;
	BIO_free (file);

	return certificate;

}

static EVP_PKEY *responder_key (const char *path) {

	BIO *file = BIO_new_file (path, "r");
	EVP_PKEY *key = file ? PEM_read_bio_PrivateKey (file, NULL, NULL, NULL) : NULL;
	BIO_free (file);

	return key;

}

// who signs an answer, and the certificate that it is about with its issuer
typedef struct ResponderSigner {

	const char *chain;
	const char *issuer;
	const char *signer;
	const char *signer_key;

} ResponderSigner;

// the authority of the tests signs the answers for the server
static ResponderSigner responder_signer (const TestCertificates *certificates) {

	const ResponderSigner signer = {
		certificates->server_chain, certificates->authority, certificates->authority, certificates->authority_key
	};

	return signer;

}

// the DER of a good answer for a certificate that ends these seconds from now; the certificate of its issuer goes in
// it as many times as its padding
static int responder_answer (
	const ResponderSigner *paths, const long seconds, const unsigned int padding, unsigned char **der
) {

	int size = 0;

	X509 *leaf = responder_certificate (paths->chain);
	X509 *authority = responder_certificate (paths->issuer);
	X509 *signer = responder_certificate (paths->signer);
	EVP_PKEY *key = responder_key (paths->signer_key);

	OCSP_BASICRESP *basic = OCSP_BASICRESP_new ();
	OCSP_CERTID *id = (leaf && authority) ? OCSP_cert_to_id (NULL, leaf, authority) : NULL;
	ASN1_TIME *before = X509_gmtime_adj (NULL, -RESPONDER_ANSWER_AGE);
	ASN1_TIME *after = X509_gmtime_adj (NULL, seconds);

	bool padded = (basic != NULL) && (authority != NULL);
	for (unsigned int index = 0; padded && (index < padding); index++) {
		padded = (OCSP_basic_add1_cert (basic, authority) == 1);
	}

	if (
		padded && signer && key && basic && id && before && after
		&& OCSP_basic_add1_status (basic, id, V_OCSP_CERTSTATUS_GOOD, 0, NULL, before, after)
		&& (OCSP_basic_sign (basic, signer, key, EVP_sha256 (), NULL, 0) == 1)
	) {
		OCSP_RESPONSE *response = OCSP_response_create (OCSP_RESPONSE_STATUS_SUCCESSFUL, basic);
		if (response) size = i2d_OCSP_RESPONSE (response, der);
		OCSP_RESPONSE_free (response);
	}

	ASN1_TIME_free (after);
	ASN1_TIME_free (before);
	OCSP_CERTID_free (id);
	OCSP_BASICRESP_free (basic);
	EVP_PKEY_free (key);
	X509_free (signer);
	X509_free (authority);
	X509_free (leaf);

	return size;

}

// listens in a port that the system chooses, in the loopback
static bool responder_listen (TestResponder *responder) {

	bool retval = false;

	responder->fd = socket (AF_INET, SOCK_STREAM, 0);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	socklen_t address_size = sizeof (address);

	if (
		(responder->fd >= 0)
		&& !bind (responder->fd, (struct sockaddr *) &address, sizeof (address))
		&& !listen (responder->fd, RESPONDER_QUEUE)
		&& !getsockname (responder->fd, (struct sockaddr *) &address, &address_size)
	) {
		// a cerver that never asks does not hold the test
		const struct timeval timeout = { RESPONDER_ACCEPT_SECONDS, 0 };
		(void) setsockopt (responder->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout));

		(void) snprintf (
			responder->url, sizeof (responder->url), "http://127.0.0.1:%u", (unsigned int) ntohs (address.sin_port)
		);

		retval = true;
	}

	return retval;

}

TestResponder *test_responder_create (const TestCertificates *certificates, const long seconds) {

	return test_responder_create_padded (certificates, seconds, 0);

}

static TestResponder *responder_create (
	const ResponderSigner *signer, const long seconds, const unsigned int padding
) {

	TestResponder *responder = (TestResponder *) calloc (1, sizeof (TestResponder));
	if (responder) {
		responder->fd = -1;
		responder->size = responder_answer (signer, seconds, padding, &responder->der);

		if ((responder->size <= 0) || !responder_listen (responder)) {
			test_responder_delete (responder);
			responder = NULL;
		}
	}

	return responder;

}

TestResponder *test_responder_create_padded (
	const TestCertificates *certificates, const long seconds, const unsigned int padding
) {

	const ResponderSigner signer = responder_signer (certificates);

	return responder_create (&signer, seconds, padding);

}

TestResponder *test_responder_create_signed (
	const char *chain, const char *issuer, const char *signer, const char *signer_key, const long seconds
) {

	const ResponderSigner paths = { chain, issuer, signer, signer_key };

	return responder_create (&paths, seconds, 0);

}

void test_responder_answer (
	TestResponder *responder, const TestCertificates *certificates, const long seconds
) {

	const ResponderSigner signer = responder_signer (certificates);

	OPENSSL_free (responder->der);
	responder->der = NULL;
	responder->size = responder_answer (&signer, seconds, 0, &responder->der);
	test_check (responder->size > 0, "no answer of the responder");

}

void test_responder_delete (TestResponder *responder) {

	if (responder) {
		if (responder->fd >= 0) (void) close (responder->fd);
		OPENSSL_free (responder->der);
		free (responder);
	}

}

const char *test_responder_url (const TestResponder *responder) {

	return responder->url;

}

int test_responder_accept (const TestResponder *responder) {

	return accept (responder->fd, NULL, NULL);

}

void test_responder_send (const TestResponder *responder, const int fd) {

	char request[RESPONDER_BUFFER_SIZE];
	(void) !recv (fd, request, sizeof (request), 0);

	char head[RESPONDER_BUFFER_SIZE];
	const int length = snprintf (
		head, sizeof (head),
		"HTTP/1.0 200 OK\r\nContent-Type: application/ocsp-response\r\nContent-Length: %d\r\n\r\n", responder->size
	);

	(void) !send (fd, head, (size_t) length, MSG_NOSIGNAL);
	(void) !send (fd, responder->der, (size_t) responder->size, MSG_NOSIGNAL);

	// the rest of the request is read, a close with bytes that wait would reset the answer
	(void) shutdown (fd, SHUT_WR);
	while (recv (fd, request, sizeof (request), 0) > 0) (void) 0;
	(void) close (fd);

}
