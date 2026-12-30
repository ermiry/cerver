#ifndef _CERVER_TESTS_GATEWAY_NAMES_H_
#define _CERVER_TESTS_GATEWAY_NAMES_H_

// a name whose address the tests choose, for a server that moves
#define NAMES_MOVED							"moved.cerver.test"

// sets the address of the name, a string that is not released
extern void names_move (const char *address);

// sets the time that each look for the address of the name takes
extern void names_slow (const unsigned int milliseconds);

// how many times the address of the name was looked for
extern unsigned int names_count (void);

#endif
