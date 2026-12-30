#include <stddef.h>
#include <string.h>

#include <dlfcn.h>
#include <netdb.h>
#include <poll.h>

#include "names.h"

// the getaddrinfo () of the tests is the one that the library calls: only one name is not of the system

typedef int (*NamesLookup) (const char *name, const char *service, const struct addrinfo *hints, struct addrinfo **found);

static const char *names_address = NULL;
static unsigned int names_lookups = 0;
static unsigned int names_delay = 0;

void names_move (const char *address) {

	__atomic_store_n (&names_address, address, __ATOMIC_SEQ_CST);

}

void names_slow (const unsigned int milliseconds) {

	__atomic_store_n (&names_delay, milliseconds, __ATOMIC_SEQ_CST);

}

unsigned int names_count (void) {

	return __atomic_load_n (&names_lookups, __ATOMIC_SEQ_CST);

}

int getaddrinfo (
	const char *__restrict name, const char *__restrict service,
	const struct addrinfo *__restrict hints, struct addrinfo **__restrict found
) {

	NamesLookup lookup = NULL;
	void *symbol = dlsym (RTLD_NEXT, "getaddrinfo");
	(void) memcpy (&lookup, &symbol, sizeof (lookup));

	if (!lookup) return EAI_FAIL;

	const char *wanted = name;
	if (name && !strcmp (name, NAMES_MOVED)) {
		(void) __atomic_add_fetch (&names_lookups, 1, __ATOMIC_SEQ_CST);

		wanted = __atomic_load_n (&names_address, __ATOMIC_SEQ_CST);

		(void) poll (NULL, 0, (int) __atomic_load_n (&names_delay, __ATOMIC_SEQ_CST));
	}

	return lookup (wanted, service, hints, found);

}
