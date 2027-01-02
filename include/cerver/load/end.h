/**
 * @file cerver/load/end.h
 * @brief How a load balancer is torn down.
 */

#ifndef _CERVER_LOAD_END_H_
#define _CERVER_LOAD_END_H_

#include "cerver/config.h"

#include "cerver/load/balancer.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup load_end End
 * @ingroup load
 * @brief Releasing a balancer.
 * @{
 */

/**
 * @brief Tears down a balancer: stops the reconnect threads of its services, tears down its cerver (the receive
 * threads of the clients end and remove their routes) and its client (the connections with the services end), and
 * releases it.
 *
 * When the clients do not end in the drain timeout of its cerver, the connections with the services are shut down and do
 * not connect again, so a client that waits for a service that does not read ends. Without a drain timeout, that client
 * is waited for until its send ends. The connections with the services are also shut down when a handler of the admins of
 * its cerver does not end in its wait.
 *
 * It is called again to release a balancer that was kept: when one of its handlers, or the thread of balancer_start (),
 * called it, or when a wait ended before a client, a handler or balancer_start () did. That call is made by another
 * thread, or after balancer_start () returned, see cerver_teardown (), that also tells how long the waits are.
 *
 * balancer_start () connects with the services before it starts the cerver, and this call does not wait for it then, nor
 * sees it: a balancer that is starting is torn down after its start event, or after balancer_start () returned.
 *
 * The cerver of a balancer is not torn down with cerver_teardown (): its reconnect threads are only stopped here.
 * Only one thread calls it at a time, unlike cerver_teardown ().
 *
 * @param[in] balancer the balancer, that nobody uses after the call, except what kept it and the next call
 * @retval 0 the balancer was torn down
 * @retval 1 the balancer is NULL
 * @warning If the thread of a client did not end #CERVER_DRAIN_GRACE_TIMEOUT seconds after the drain timeout, like in the
 * method of balancer_set_on_unavailable_services (), or a handler of the admins did not end, the memory of the balancer,
 * its services and its client is not released by that call, so they never use them after a free.
 */
CERVER_EXPORT u8 balancer_teardown (Balancer *balancer);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
