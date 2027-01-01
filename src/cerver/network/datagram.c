#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include "cerver/types/types.h"

#include "cerver/events/backend.h"
#include "cerver/events/internal.h"
#include "cerver/network/datagram.h"

// the bytes of what the kernel tells of a datagram, or is told: its local address, of the largest family, and
// its traffic class, of each family for a socket of IPv6 that also takes IPv4
#define DATAGRAM_CONTROL_SIZE				\
	(CMSG_SPACE (sizeof (struct in6_pktinfo)) + CMSG_SPACE (sizeof (struct in_pktinfo)) + (2 * CMSG_SPACE (sizeof (int))))

// the milliseconds until a socket asks again to be told that it can be read, when its backend had no place
#define DATAGRAM_RETRY_MILLISECONDS			EVENT_WHEEL_TICK

#define DATAGRAM_OPTION_ON					1

struct DatagramSocket {

	// first: the loop gives it back as its source
	EventSource source;

	DatagramSettings settings;
	void *owner;

	// the address that it is bound to
	struct sockaddr_storage address;

	// what a batch is read into: its messages, the bytes and the control data of each one, and what its owner gets
	struct mmsghdr *messages;
	struct iovec *vectors;
	u8 *data;
	u8 *controls;
	Datagram *datagrams;

	// what a batch is sent from
	struct mmsghdr *send_messages;
	struct iovec *send_vectors;
	u8 *send_controls;

	// its loop is giving what it received: a close that its method asks for waits until it returns
	bool receiving;
	// it receives and sends nothing more
	bool closed;
	// it asked to be told that it can be written
	bool waits_writable;
	// its source does not count for its loop anymore: it can be deleted; atomic
	bool removed;

	// atomic
	DatagramStats stats;

};

#pragma region memory

static void datagram_socket_free (DatagramSocket *socket) {

	if (socket->source.handle.fd >= 0) (void) close (socket->source.handle.fd);

	free (socket->messages);
	free (socket->vectors);
	free (socket->data);
	free (socket->controls);
	free (socket->datagrams);

	free (socket->send_messages);
	free (socket->send_vectors);
	free (socket->send_controls);

	free (socket);

}

static void datagram_settings_set (DatagramSettings *settings, const DatagramSettings *asked) {

	*settings = *asked;

	if (!settings->batch) settings->batch = DATAGRAM_BATCH_DEFAULT;
	if (settings->batch > DATAGRAM_BATCH_MOST) settings->batch = DATAGRAM_BATCH_MOST;

	if (!settings->size) settings->size = DATAGRAM_SIZE_DEFAULT;
	if (settings->size > DATAGRAM_SIZE_MOST) settings->size = DATAGRAM_SIZE_MOST;

	if (!settings->reads) settings->reads = DATAGRAM_READS_DEFAULT;

}

// returns 0 on success, 1 without memory
static unsigned int datagram_socket_allocate (DatagramSocket *socket) {

	const size_t batch = socket->settings.batch;

	socket->messages = (struct mmsghdr *) calloc (batch, sizeof (struct mmsghdr));
	socket->vectors = (struct iovec *) calloc (batch, sizeof (struct iovec));
	socket->data = (u8 *) malloc (batch * socket->settings.size);
	socket->controls = (u8 *) calloc (batch, DATAGRAM_CONTROL_SIZE);
	socket->datagrams = (Datagram *) calloc (batch, sizeof (Datagram));

	socket->send_messages = (struct mmsghdr *) calloc (batch, sizeof (struct mmsghdr));
	socket->send_vectors = (struct iovec *) calloc (batch, sizeof (struct iovec));
	socket->send_controls = (u8 *) calloc (batch, DATAGRAM_CONTROL_SIZE);

	return (
		socket->messages && socket->vectors && socket->data && socket->controls && socket->datagrams
		&& socket->send_messages && socket->send_vectors && socket->send_controls
	) ? 0 : 1;

}

#pragma endregion

#pragma region open

static socklen_t datagram_address_size (const struct sockaddr_storage *address) {

	return (address->ss_family == AF_INET6) ?
		(socklen_t) sizeof (struct sockaddr_in6) : (socklen_t) sizeof (struct sockaddr_in);

}

static unsigned int datagram_option_set (const int fd, const int level, const int name, const int value) {

	return setsockopt (fd, level, name, &value, sizeof (int)) ? 1 : 0;

}

// the local address and the traffic class of what arrives, and nothing that leaves is fragmented
static unsigned int datagram_open_options_ipv4 (const int fd) {

	return datagram_option_set (fd, IPPROTO_IP, IP_PKTINFO, DATAGRAM_OPTION_ON)
		| datagram_option_set (fd, IPPROTO_IP, IP_RECVTOS, DATAGRAM_OPTION_ON)
		| datagram_option_set (fd, IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_DO);

}

static unsigned int datagram_open_options_ipv6 (const int fd) {

	// a socket of IPv6 that also takes IPv4 tells the ones of IPv4 too; one that is only of IPv6 refuses them
	(void) datagram_open_options_ipv4 (fd);

	return datagram_option_set (fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, DATAGRAM_OPTION_ON)
		| datagram_option_set (fd, IPPROTO_IPV6, IPV6_RECVTCLASS, DATAGRAM_OPTION_ON)
		| datagram_option_set (fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, IPV6_PMTUDISC_DO);

}

// returns the socket, bound and not blocking, -1 on error
static int datagram_open (const struct sockaddr_storage *address, struct sockaddr_storage *bound) {

	const bool ipv6 = address->ss_family == AF_INET6;

	int fd = ((address->ss_family == AF_INET) || ipv6) ?
		socket (address->ss_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_UDP) : -1;

	if (fd >= 0) {
		socklen_t bound_size = sizeof (struct sockaddr_storage);

		(void) memset (bound, 0, sizeof (struct sockaddr_storage));

		if (
			datagram_option_set (fd, SOL_SOCKET, SO_REUSEPORT, DATAGRAM_OPTION_ON)
			|| (ipv6 ? datagram_open_options_ipv6 (fd) : datagram_open_options_ipv4 (fd))
			|| bind (fd, (const struct sockaddr *) address, datagram_address_size (address))
			|| getsockname (fd, (struct sockaddr *) bound, &bound_size)
		) {
			(void) close (fd);

			fd = -1;
		}
	}

	return fd;

}

#pragma endregion

#pragma region control

// the address that an IPv4 datagram arrived to, as one of the family of its socket
static void datagram_local_set_ipv4 (
	const DatagramSocket *socket, struct sockaddr_storage *local, const struct in_addr *address
) {

	if (socket->address.ss_family == AF_INET6) {
		struct sockaddr_in6 *local_ipv6 = (struct sockaddr_in6 *) local;

		local_ipv6->sin6_family = AF_INET6;
		local_ipv6->sin6_port = ((const struct sockaddr_in6 *) &socket->address)->sin6_port;

		// ::ffff:a.b.c.d
		local_ipv6->sin6_addr.s6_addr[10] = 0xff;
		local_ipv6->sin6_addr.s6_addr[11] = 0xff;
		(void) memcpy (&local_ipv6->sin6_addr.s6_addr[12], address, sizeof (struct in_addr));
	}

	else {
		struct sockaddr_in *local_ipv4 = (struct sockaddr_in *) local;

		local_ipv4->sin_family = AF_INET;
		local_ipv4->sin_port = ((const struct sockaddr_in *) &socket->address)->sin_port;
		local_ipv4->sin_addr = *address;
	}

}

static void datagram_local_set_ipv6 (
	const DatagramSocket *socket, struct sockaddr_storage *local, const struct in6_pktinfo *info
) {

	struct sockaddr_in6 *local_ipv6 = (struct sockaddr_in6 *) local;

	local_ipv6->sin6_family = AF_INET6;
	local_ipv6->sin6_port = ((const struct sockaddr_in6 *) &socket->address)->sin6_port;
	local_ipv6->sin6_addr = info->ipi6_addr;

	// an address of a link needs its interface
	if (IN6_IS_ADDR_LINKLOCAL (&info->ipi6_addr)) local_ipv6->sin6_scope_id = info->ipi6_ifindex;

}

// what the kernel told of a datagram that arrived: the control data is copied, it has no alignment
static void datagram_control_read (const DatagramSocket *socket, struct msghdr *message, Datagram *datagram) {

	(void) memset (&datagram->local, 0, sizeof (struct sockaddr_storage));
	datagram->ecn = 0;

	for (struct cmsghdr *control = CMSG_FIRSTHDR (message); control; control = CMSG_NXTHDR (message, control)) {
		if ((control->cmsg_level == IPPROTO_IP) && (control->cmsg_type == IP_PKTINFO)) {
			struct in_pktinfo info;
			(void) memcpy (&info, CMSG_DATA (control), sizeof (struct in_pktinfo));

			datagram_local_set_ipv4 (socket, &datagram->local, &info.ipi_addr);
		}

		else if ((control->cmsg_level == IPPROTO_IPV6) && (control->cmsg_type == IPV6_PKTINFO)) {
			struct in6_pktinfo info;
			(void) memcpy (&info, CMSG_DATA (control), sizeof (struct in6_pktinfo));

			datagram_local_set_ipv6 (socket, &datagram->local, &info);
		}

		// the kernel gives the one of IPv4 in one byte
		else if ((control->cmsg_level == IPPROTO_IP) && (control->cmsg_type == IP_TOS)) {
			u8 service = 0;
			(void) memcpy (&service, CMSG_DATA (control), sizeof (u8));

			datagram->ecn = service & DATAGRAM_ECN_MASK;
		}

		else if ((control->cmsg_level == IPPROTO_IPV6) && (control->cmsg_type == IPV6_TCLASS)) {
			int traffic = 0;
			(void) memcpy (&traffic, CMSG_DATA (control), sizeof (int));

			datagram->ecn = (u8) (traffic & DATAGRAM_ECN_MASK);
		}
	}

}

static bool datagram_address_is_mapped (const struct sockaddr_storage *address) {

	return (address->ss_family == AF_INET6)
		&& IN6_IS_ADDR_V4MAPPED (&((const struct sockaddr_in6 *) address)->sin6_addr);

}

// adds one thing to the control data of a datagram that is sent
static void datagram_control_add (
	struct msghdr *message, const int level, const int type, const void *value, const size_t size
) {

	struct cmsghdr *control = (struct cmsghdr *) (void *) ((u8 *) message->msg_control + message->msg_controllen);

	control->cmsg_level = level;
	control->cmsg_type = type;
	control->cmsg_len = CMSG_LEN (size);

	(void) memcpy (CMSG_DATA (control), value, size);

	message->msg_controllen += CMSG_SPACE (size);

}

// an IPv4 datagram, also the one that a socket of IPv6 sends to a mapped address, leaves from an IPv4 address
static void datagram_control_write_ipv4 (struct msghdr *message, const Datagram *datagram, const bool mapped) {

	const int service = datagram->ecn & DATAGRAM_ECN_MASK;

	if (datagram->local.ss_family != AF_UNSPEC) {
		struct in_pktinfo info;
		(void) memset (&info, 0, sizeof (struct in_pktinfo));

		if (mapped) {
			(void) memcpy (
				&info.ipi_spec_dst,
				&((const struct sockaddr_in6 *) &datagram->local)->sin6_addr.s6_addr[12], sizeof (struct in_addr)
			);
		}

		else {
			info.ipi_spec_dst = ((const struct sockaddr_in *) &datagram->local)->sin_addr;
		}

		datagram_control_add (message, IPPROTO_IP, IP_PKTINFO, &info, sizeof (struct in_pktinfo));
	}

	if (service) datagram_control_add (message, IPPROTO_IP, IP_TOS, &service, sizeof (int));

}

static void datagram_control_write_ipv6 (struct msghdr *message, const Datagram *datagram) {

	const int traffic = datagram->ecn & DATAGRAM_ECN_MASK;

	if (datagram->local.ss_family == AF_INET6) {
		const struct sockaddr_in6 *local = (const struct sockaddr_in6 *) &datagram->local;

		struct in6_pktinfo info;
		(void) memset (&info, 0, sizeof (struct in6_pktinfo));

		info.ipi6_addr = local->sin6_addr;
		info.ipi6_ifindex = local->sin6_scope_id;

		datagram_control_add (message, IPPROTO_IPV6, IPV6_PKTINFO, &info, sizeof (struct in6_pktinfo));
	}

	if (traffic) datagram_control_add (message, IPPROTO_IPV6, IPV6_TCLASS, &traffic, sizeof (int));

}

// the local address that a datagram leaves from and its ECN bits; without any of them, no control data
static void datagram_control_write (struct msghdr *message, const Datagram *datagram, u8 *control) {

	message->msg_control = control;
	message->msg_controllen = 0;

	if (datagram->peer.ss_family == AF_INET) {
		if ((datagram->local.ss_family == AF_INET) || (datagram->local.ss_family == AF_UNSPEC)) {
			datagram_control_write_ipv4 (message, datagram, false);
		}
	}

	else if (datagram_address_is_mapped (&datagram->peer)) {
		if (datagram_address_is_mapped (&datagram->local) || (datagram->local.ss_family == AF_UNSPEC)) {
			datagram_control_write_ipv4 (message, datagram, true);
		}
	}

	else {
		datagram_control_write_ipv6 (message, datagram);
	}

	if (!message->msg_controllen) message->msg_control = NULL;

}

#pragma endregion

#pragma region receive

static void datagram_stats_add (u64 *counter, const u64 value) {

	(void) __atomic_add_fetch (counter, value, __ATOMIC_RELAXED);

}

// each message of a batch has its own place for its bytes, its control data and the address of who sent it:
// the kernel changes their lengths with each read, so they are set again before each one
static void datagram_receive_prepare (DatagramSocket *socket) {

	const size_t size = socket->settings.size;

	for (unsigned int idx = 0; idx < socket->settings.batch; idx++) {
		struct msghdr *message = &socket->messages[idx].msg_hdr;

		socket->vectors[idx].iov_base = socket->data + ((size_t) idx * size);
		socket->vectors[idx].iov_len = size;

		message->msg_name = &socket->datagrams[idx].peer;
		message->msg_namelen = sizeof (struct sockaddr_storage);
		message->msg_iov = &socket->vectors[idx];
		message->msg_iovlen = 1;
		message->msg_control = socket->controls + ((size_t) idx * DATAGRAM_CONTROL_SIZE);
		message->msg_controllen = DATAGRAM_CONTROL_SIZE;
		message->msg_flags = 0;
	}

}

// the datagrams of a batch that its owner gets go to the first places, in their order: one that did not fit in
// its place is not whole, it is dropped
// returns how many they are
static size_t datagram_receive_take (DatagramSocket *socket, const unsigned int read) {

	size_t count = 0;

	for (unsigned int idx = 0; idx < read; idx++) {
		struct msghdr *message = &socket->messages[idx].msg_hdr;

		if (message->msg_flags & MSG_TRUNC) {
			datagram_stats_add (&socket->stats.truncated, 1);
		}

		else {
			Datagram *datagram = &socket->datagrams[count];

			if (count != idx) datagram->peer = socket->datagrams[idx].peer;

			datagram->data = (u8 *) socket->vectors[idx].iov_base;
			datagram->length = socket->messages[idx].msg_len;

			datagram_control_read (socket, message, datagram);

			count += 1;
		}
	}

	return count;

}

// returns true when the socket can have more datagrams: the batch came full
static bool datagram_receive_batch (DatagramSocket *socket) {

	bool more = false;

	datagram_receive_prepare (socket);

	const int read = recvmmsg (
		socket->source.handle.fd, socket->messages, socket->settings.batch, MSG_DONTWAIT, NULL
	);

	if (read > 0) {
		const size_t count = datagram_receive_take (socket, (unsigned int) read);

		if (count) {
			datagram_stats_add (&socket->stats.received, count);

			socket->settings.received (socket->owner, socket->datagrams, count, event_clock_nanoseconds ());
		}

		more = (unsigned int) read == socket->settings.batch;
	}

	// an error of the socket is taken by the read that finds it: the next one goes on
	else if ((read < 0) && (errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR)) {
		datagram_stats_add (&socket->stats.errors, 1);
	}

	return more;

}

static void datagram_socket_leave (DatagramSocket *socket);

// asks to be told when the socket can be read; a backend without a place for it is asked again later
static void datagram_socket_listen (DatagramSocket *socket) {

	if (event_backend_readable (socket->source.loop->backend, &socket->source.handle)) {
		event_loop_source_timer_set (&socket->source, DATAGRAM_RETRY_MILLISECONDS);
	}

}

// a socket with more datagrams than the ones of its turn is told again before its loop waits: the other
// sockets of the loop go first
static void datagram_socket_receive (DatagramSocket *socket) {

	bool more = true;

	socket->receiving = true;

	for (unsigned int left = socket->settings.reads; left && more && !socket->closed; left--) {
		more = datagram_receive_batch (socket);
	}

	socket->receiving = false;

	// its method closed it: it leaves here, once nothing of it is used anymore
	if (socket->closed) datagram_socket_leave (socket);

	else datagram_socket_listen (socket);

}

#pragma endregion

#pragma region source

// saying that it left is the last thing: its owner can release it from then on
static void datagram_socket_remove (DatagramSocket *socket) {

	(void) close (socket->source.handle.fd);
	socket->source.handle.fd = -1;

	event_loop_source_remove (&socket->source);

	__atomic_store_n (&socket->removed, true, __ATOMIC_SEQ_CST);

}

// the kernel can still have operations of its socket: it leaves when the last one ended
static void datagram_socket_leave (DatagramSocket *socket) {

	event_loop_source_timer_clear (&socket->source);

	if (!event_backend_stop (socket->source.loop->backend, &socket->source.handle)) {
		datagram_socket_remove (socket);
	}

}

static void datagram_socket_completed (EventSource *source, const EventCompletion *completion) {

	DatagramSocket *socket = (DatagramSocket *) source;

	switch (completion->operation) {
		case EVENT_OPERATION_READABLE: {
			if (!socket->closed) datagram_socket_receive (socket);
		} break;

		case EVENT_OPERATION_WRITABLE: {
			socket->waits_writable = false;

			if (!socket->closed && socket->settings.writable) socket->settings.writable (socket->owner);
		} break;

		case EVENT_OPERATION_STOP: datagram_socket_remove (socket); break;

		default: break;
	}

}

static void datagram_socket_expired (EventSource *source) {

	DatagramSocket *socket = (DatagramSocket *) source;

	if (!socket->closed) datagram_socket_listen (socket);

}

// the only time is the one of its creation: the source is put in the list of its loop by its thread
static void datagram_socket_given (EventSource *source) {

	DatagramSocket *socket = (DatagramSocket *) source;

	event_loop_source_attach (source);

	datagram_socket_listen (socket);

}

static void datagram_socket_stopped (EventSource *source) {

	datagram_socket_close ((DatagramSocket *) source);

}

static const EventSourceMethods datagram_socket_methods = {
	.completed = datagram_socket_completed,
	.expired = datagram_socket_expired,
	.given = datagram_socket_given,
	.stopped = datagram_socket_stopped
};

#pragma endregion

#pragma region socket

DatagramSocket *datagram_socket_create (
	EventLoop *loop, const struct sockaddr_storage *address, const DatagramSettings *settings, void *owner
) {

	DatagramSocket *socket = (loop && address && settings && settings->received) ?
		(DatagramSocket *) calloc (1, sizeof (DatagramSocket)) : NULL;

	if (socket) {
		event_source_init (&socket->source, &datagram_socket_methods);

		datagram_settings_set (&socket->settings, settings);
		socket->owner = owner;

		if (!datagram_socket_allocate (socket)) {
			socket->source.handle.fd = datagram_open (address, &socket->address);
		}

		// a loop that ends takes no more sources
		if ((socket->source.handle.fd >= 0) && !event_loop_source_add (loop, &socket->source)) {
			event_loop_source_give (&socket->source);
		}

		else {
			datagram_socket_free (socket);

			socket = NULL;
		}
	}

	return socket;

}

const struct sockaddr_storage *datagram_socket_address (const DatagramSocket *socket) {

	return socket ? &socket->address : NULL;

}

// the messages of the next datagrams, as many as a batch has at most
static unsigned int datagram_send_prepare (DatagramSocket *socket, const Datagram *datagrams, const size_t count) {

	const unsigned int batch = (count < socket->settings.batch) ? (unsigned int) count : socket->settings.batch;

	for (unsigned int idx = 0; idx < batch; idx++) {
		const Datagram *datagram = &datagrams[idx];
		struct msghdr *message = &socket->send_messages[idx].msg_hdr;

		socket->send_vectors[idx].iov_base = datagram->data;
		socket->send_vectors[idx].iov_len = datagram->length;

		// the kernel does not change the address of who it is sent to
		message->msg_name = (void *) (uintptr_t) &datagram->peer;
		message->msg_namelen = datagram_address_size (&datagram->peer);
		message->msg_iov = &socket->send_vectors[idx];
		message->msg_iovlen = 1;
		message->msg_flags = 0;

		datagram_control_write (message, datagram, socket->send_controls + ((size_t) idx * DATAGRAM_CONTROL_SIZE));
	}

	return batch;

}

// a socket that is full tells when it can be written again
static void datagram_send_wait (DatagramSocket *socket) {

	datagram_stats_add (&socket->stats.blocked, 1);

	if (
		!socket->waits_writable
		&& !event_backend_writable (socket->source.loop->backend, &socket->source.handle)
	) {
		socket->waits_writable = true;
	}

}

size_t datagram_socket_send (DatagramSocket *socket, const Datagram *datagrams, const size_t count) {

	size_t left = 0;

	bool full = !socket || !datagrams || socket->closed;

	while (!full && (left < count)) {
		const unsigned int batch = datagram_send_prepare (socket, &datagrams[left], count - left);

		const int sent = sendmmsg (socket->source.handle.fd, socket->send_messages, batch, MSG_DONTWAIT);

		if (sent > 0) {
			datagram_stats_add (&socket->stats.sent, (u64) sent);

			left += (size_t) sent;
		}

		else if (!sent || (errno == EAGAIN) || (errno == EWOULDBLOCK) || (errno == ENOBUFS)) {
			datagram_send_wait (socket);

			full = true;
		}

		// the kernel refused the first one of the batch: only that one is dropped
		else if (errno != EINTR) {
			datagram_stats_add (&socket->stats.refused, 1);

			left += 1;
		}
	}

	return left;

}

// a close that the method that receives asks for only marks it: the socket is still used until that method
// returns, and it leaves then (datagram_socket_receive ())
void datagram_socket_close (DatagramSocket *socket) {

	if (socket && !socket->closed) {
		socket->closed = true;

		if (!socket->receiving) datagram_socket_leave (socket);
	}

}

bool datagram_socket_is_removed (const DatagramSocket *socket) {

	return socket ? __atomic_load_n (&socket->removed, __ATOMIC_SEQ_CST) : true;

}

void datagram_socket_stats (const DatagramSocket *socket, DatagramStats *stats) {

	if (stats) {
		(void) memset (stats, 0, sizeof (DatagramStats));

		if (socket) {
			stats->received = __atomic_load_n (&socket->stats.received, __ATOMIC_RELAXED);
			stats->truncated = __atomic_load_n (&socket->stats.truncated, __ATOMIC_RELAXED);
			stats->errors = __atomic_load_n (&socket->stats.errors, __ATOMIC_RELAXED);
			stats->sent = __atomic_load_n (&socket->stats.sent, __ATOMIC_RELAXED);
			stats->refused = __atomic_load_n (&socket->stats.refused, __ATOMIC_RELAXED);
			stats->blocked = __atomic_load_n (&socket->stats.blocked, __ATOMIC_RELAXED);
		}
	}

}

unsigned int datagram_socket_delete (DatagramSocket *socket) {

	unsigned int retval = 1;

	if (socket && __atomic_load_n (&socket->removed, __ATOMIC_SEQ_CST)) {
		datagram_socket_free (socket);

		retval = 0;
	}

	return retval;

}

#pragma endregion
