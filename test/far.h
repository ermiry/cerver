#ifndef _CERVER_TESTS_FAR_H_
#define _CERVER_TESTS_FAR_H_

#include <errno.h>
#include <stdbool.h>
#include <unistd.h>

#include <linux/tcp.h>
#include <linux/version.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/syscall.h>

#include "test.h"

// clients that are far away, for the TCP_INFO of the sockets of a test: only one file of a program includes it

#define TEST_FAR_WINDOW							(1 << 24)

// the definition matches the declaration of glibc, that does not throw in C++
#ifdef __cplusplus
#define TEST_FAR_LINKAGE						extern "C"
#define TEST_FAR_NO_THROW						noexcept (true)
#else
#define TEST_FAR_LINKAGE
#define TEST_FAR_NO_THROW
#endif

// a file that looks at what its program asks the kernel for defines it before it includes this one: false hides it
#ifndef TEST_FAR_BEFORE
#define TEST_FAR_BEFORE(level, name)			true
#endif

// the round trip in microseconds, whether it is known before something is confirmed, and until when nothing is
static bool test_far_on = false;
static unsigned int test_far_round_trip = 0;
static bool test_far_known = false;
static double test_far_until = 0;

// the window that its client told last, until something is confirmed: a test sets it to 0 for one without room
static unsigned int test_far_window = TEST_FAR_WINDOW;

// libcerver.so finds this one before the one of the system
TEST_FAR_LINKAGE int getsockopt (
	int fd, int level, int name, void *__restrict value, socklen_t *__restrict length
) TEST_FAR_NO_THROW {

	if (!TEST_FAR_BEFORE (level, name)) {
		errno = ENOPROTOOPT;
		return -1;
	}

	const int result = (int) syscall (SYS_getsockopt, fd, level, name, value, length);

	if (!result && (level == IPPROTO_TCP) && (name == TCP_INFO) && __atomic_load_n (&test_far_on, __ATOMIC_ACQUIRE)) {
		struct tcp_info *info = (struct tcp_info *) value;

		const bool confirms = (test_wait_now () >= test_far_until);
		info->tcpi_rtt = (confirms || test_far_known) ? test_far_round_trip : 0;

		// what it took is on its way
		if (!confirms) {
			info->tcpi_bytes_acked = 1;

			#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)
			info->tcpi_snd_wnd = test_far_window;
			#endif
		}
	}

	return result;

}

// before the clients of the test connect
static inline void test_far_start (const unsigned int round_trip, const bool known, const double confirms) {

	test_far_round_trip = round_trip;
	test_far_known = known;
	test_far_until = test_wait_now () + confirms;

	__atomic_store_n (&test_far_on, true, __ATOMIC_RELEASE);

}

static inline void test_far_end (void) {

	__atomic_store_n (&test_far_on, false, __ATOMIC_RELEASE);

}

#endif
