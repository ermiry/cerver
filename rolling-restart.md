# Restart Without Failed Requests

How to change the version of a service that runs behind nginx without a request that fails. It needs two copies of the service and a stop delay.

In Docker the port of a service lives in the network of its container, so a new container can not take the port of the old one. The copies are restarted one at a time, and nginx sends the requests to the one that runs.

## The cerver

```c
// 2 seconds between the request to stop and the stop
cerver_set_stop_delay (cerver, 2000);

// the default: the requests that are running, and the ones in the queue, end before the cerver does
cerver_set_drain_policy (cerver, CERVER_DRAIN_POLICY_RUN);
cerver_set_drain_timeout (cerver, 16);
```

The signal handler of the service calls `cerver_shutdown ()`, as before. With a stop delay, the first call does not stop the cerver. A signal whose handler does not call it, but interrupts `cerver_start ()`, also starts the delay, and a second one ends it. The number of the signal does not matter: a service that handles `SIGUSR1` or `SIGCHLD` for something else has to block them in the thread of `cerver_start ()` and take them in another thread, or the cerver leaves. The handler of the signal that stops the service has to call `cerver_shutdown ()`: with a thread for each connection, a signal that does not call it and comes at the same time as a connection can be missed, as before. In the time of the delay the cerver:

- still accepts connections and handles their requests;
- answers 503 in its ready route (`http_cerver_set_ready_route ()`);
- closes each connection of HTTP/1.1 after its next response, that has `Connection: close`;
- sends the `GOAWAY` of each connection of HTTP/2, that ends after the requests that it has.

When the delay ends the cerver accepts the connections that already wait in its port, for up to 250 milliseconds (`cerver_set_stop_accept_timeout ()`), twice that when they do not stop coming, closes it and is drained. A second `cerver_shutdown ()`, like a second `SIGTERM`, ends the delay at once.

The WebSocket connections are closed with 1001 when the drain starts, not before; their clients connect again.

## nginx

```nginx
upstream service {
	server service-1:8080 max_fails=0;
	server service-2:8080 max_fails=0;

	keepalive 16;
	keepalive_timeout 8s;
}

server {
	listen 80;

	proxy_http_version 1.1;
	proxy_set_header Connection "";

	proxy_connect_timeout 4s;

	proxy_next_upstream error timeout;

	location / {
		proxy_pass http://service;
	}
}
```

Why it works:

- nginx keeps connections to each copy. Without the delay, the copy that stops closes them while nginx may be sending a request in one of them. nginx sends a `GET` again to the other copy, but **it does not send again a `POST` that it already sent** (or a `PATCH`, or a `LOCK`): its client gets a 502.
- With the delay, each kept connection is closed after a response, when nginx is not using it. nginx opens new ones while the port is open.
- When the port closes, nginx can not connect to that copy. Nothing was sent, so it sends the request to the other one, also a `POST`.

The open source nginx does not ask the ready route. A balancer that does (HAProxy, Kubernetes, nginx Plus) takes the copy out when it sees the 503: the delay must be longer than its check interval.

## The times

| Setting | Value |
|---|---|
| Stop delay | Enough for every kept connection to get a request: one or two seconds under load. Longer than `keepalive_timeout` of the upstream to be sure with little traffic |
| `stop_grace_period` of the container | More than the stop delay, the drain timeout and the 4 seconds of its grace together. Docker kills the container after 10 seconds by default |
| Between the restart of a copy and the next one | Until the first one answers 200 in its ready route |

```yaml
services:
  service-1:
    stop_grace_period: 30s
```

## Limits

- A connection that nginx kept and did not use in the whole delay is closed when the cerver stops. A `POST` that nginx sends in it at that moment fails, like without the delay. A delay longer than the `keepalive_timeout` of the upstream leaves none.
- `proxy_next_upstream error timeout non_idempotent;` makes nginx send every failed `POST` again. Use it only when the handlers can take the same request twice: nginx can not tell whether the first copy ran it.
- With one copy there is always a time without the service.
- A stop requested before `cerver_start ()` and a cerver that stops by itself after an error do not wait the delay.

## The test

`test/nginx/run.sh` with `CONFIGS=restart` restarts two copies by turns behind nginx while a load of `GET` and `POST` goes through it, and it fails with one request that is not answered with 200. `RESTART_STOP_DELAY=0` runs it without the delay.
