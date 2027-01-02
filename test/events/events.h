#ifndef _CERVER_TESTS_EVENTS_H_
#define _CERVER_TESTS_EVENTS_H_

#include <stdbool.h>

// runs the tool that CERVER_TEST_EVENTS_TOOL names instead of the tests (tools.c), returns false without one
extern bool events_tools_run (int *result);

extern void events_tests_ring (void);

extern void events_tests_backend (void);

extern void events_tests_datagram (void);

extern void events_tests_dispatch (void);

extern void events_tests_group (void);

extern void events_tests_mailbox (void);

extern void events_tests_precise (void);

extern void events_tests_settings (void);

extern void events_tests_source (void);

extern void events_tests_turns (void);

extern void events_tests_wheel (void);

#endif
