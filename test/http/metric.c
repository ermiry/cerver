#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/types/string.h>

#include <cerver/http/core/http.h>
#include <cerver/http/core/internal.h>
#include <cerver/http/core/metric.h>
#include <cerver/http/core/metrics.h>

#include "../test.h"
#include "http.h"

// the counters, the gauges and the histograms of an application

#define METRIC_TEST_PORT				8080
#define METRIC_TEST_THREADS				4
#define METRIC_TEST_UPDATES				20000
#define METRIC_TEST_TEXT_SIZE			1024
#define METRIC_TEST_LINE_SIZE			(1 << 12)

static const double metric_test_bounds[] = { 0.1, 1, 2.5 };
#define METRIC_TEST_N_BOUNDS			3

static Cerver *metric_test_cerver_create (void) {

	Cerver *cerver = cerver_create_web ("metric-test", METRIC_TEST_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	return cerver;

}

// the metrics of the application are at the end
static void metric_test_expect (const Cerver *cerver, const char *expected) {

	String *metrics = cerver_http_metrics_generate ((const HttpCerver *) cerver->cerver_data);
	test_check_ptr (metrics);

	const size_t length = strlen (expected);
	test_check (metrics->len >= length, "the metrics are too short");
	test_check_str_eq (metrics->str + metrics->len - length, expected, NULL);

	str_delete (metrics);

}

// the series of a name go together, without the order in which they were created
static void test_metric_generate (void) {

	Cerver *cerver = metric_test_cerver_create ();
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	CerverHttpMetric *paid = cerver_http_metric_counter (http_cerver, "orders_total", "The orders.", "status", "paid");
	CerverHttpMetric *queue = cerver_http_metric_gauge (http_cerver, "queue_size", "", NULL, NULL);
	CerverHttpMetric *failed = cerver_http_metric_counter (http_cerver, "orders_total", "Ignored", "status", "failed");
	CerverHttpMetric *latency = cerver_http_metric_histogram (
		http_cerver, "job:seconds", "The jobs.", "kind", "resize", metric_test_bounds, METRIC_TEST_N_BOUNDS
	);

	test_check_ptr (paid);
	test_check_ptr (queue);
	test_check_ptr (failed);
	test_check_ptr (latency);

	cerver_http_metric_add (paid, 1);
	cerver_http_metric_add (paid, 2.5);
	cerver_http_metric_set (queue, 10);
	cerver_http_metric_add (queue, -12.5);

	// a value that is a bound belongs to it
	cerver_http_metric_observe (latency, 0.1);
	cerver_http_metric_observe (latency, 0.5);
	cerver_http_metric_observe (latency, 2.5);
	cerver_http_metric_observe (latency, 100);

	metric_test_expect (
		cerver,
		"# HELP orders_total The orders.\n"
		"# TYPE orders_total counter\n"
		"orders_total{status=\"paid\"} 3.5\n"
		"orders_total{status=\"failed\"} 0\n"
		"# HELP queue_size \n"
		"# TYPE queue_size gauge\n"
		"queue_size -2.5\n"
		"# HELP job:seconds The jobs.\n"
		"# TYPE job:seconds histogram\n"
		"job:seconds_bucket{kind=\"resize\",le=\"0.1\"} 1\n"
		"job:seconds_bucket{kind=\"resize\",le=\"1\"} 2\n"
		"job:seconds_bucket{kind=\"resize\",le=\"2.5\"} 3\n"
		"job:seconds_bucket{kind=\"resize\",le=\"+Inf\"} 4\n"
		"job:seconds_sum{kind=\"resize\"} 103.1\n"
		"job:seconds_count{kind=\"resize\"} 4\n"
	);

	(void) cerver_teardown (cerver);

}

// what an update can not do is ignored
static void test_metric_ignored (void) {

	Cerver *cerver = metric_test_cerver_create ();
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	CerverHttpMetric *counter = cerver_http_metric_counter (http_cerver, "a_total", "", NULL, NULL);
	CerverHttpMetric *gauge = cerver_http_metric_gauge (http_cerver, "b", "", NULL, NULL);
	CerverHttpMetric *histogram = cerver_http_metric_histogram (http_cerver, "c", "", NULL, NULL, metric_test_bounds, 1);

	cerver_http_metric_add (counter, 1);
	cerver_http_metric_add (counter, -1);
	cerver_http_metric_add (counter, (double) NAN);
	cerver_http_metric_add (counter, (double) INFINITY);
	cerver_http_metric_set (counter, 9);
	cerver_http_metric_observe (counter, 9);

	cerver_http_metric_set (gauge, 2);
	cerver_http_metric_set (gauge, (double) NAN);
	cerver_http_metric_add (gauge, (double) -INFINITY);
	cerver_http_metric_observe (gauge, 9);

	cerver_http_metric_add (histogram, 9);
	cerver_http_metric_set (histogram, 9);
	cerver_http_metric_observe (histogram, (double) NAN);
	cerver_http_metric_observe (histogram, (double) INFINITY);

	cerver_http_metric_add (NULL, 1);
	cerver_http_metric_set (NULL, 1);
	cerver_http_metric_observe (NULL, 1);

	metric_test_expect (
		cerver,
		"# HELP a_total \n# TYPE a_total counter\na_total 1\n"
		"# HELP b \n# TYPE b gauge\nb 2\n"
		"# HELP c \n# TYPE c histogram\n"
		"c_bucket{le=\"0.1\"} 0\nc_bucket{le=\"+Inf\"} 0\nc_sum 0\nc_count 0\n"
	);

	(void) cerver_teardown (cerver);

}

// a text of the max length, where every byte is escaped, is complete
static void test_metric_escape (void) {

	Cerver *cerver = metric_test_cerver_create ();
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_check_ptr (cerver_http_metric_gauge (http_cerver, "a", "one\ntwo \\ \"three\"", "b", "one\ntwo \\ \"three\" \xc3\xb1"));

	metric_test_expect (
		cerver,
		"# HELP a one\\ntwo \\\\ \"three\"\n# TYPE a gauge\n"
		"a{b=\"one\\ntwo \\\\ \\\"three\\\" \xc3\xb1\"} 0\n"
	);

	char value[METRIC_TEST_TEXT_SIZE] = { 0 };
	char help[METRIC_TEST_TEXT_SIZE] = { 0 };
	(void) memset (value, '"', CERVER_HTTP_METRIC_VALUE_LENGTH);
	(void) memset (help, '\\', CERVER_HTTP_METRIC_HELP_LENGTH);
	test_check_ptr (cerver_http_metric_gauge (http_cerver, "z", help, "b", value));

	char escaped_value[METRIC_TEST_TEXT_SIZE] = { 0 };
	for (size_t i = 0; i < CERVER_HTTP_METRIC_VALUE_LENGTH; i++) (void) memcpy (escaped_value + (2 * i), "\\\"", 2);

	char escaped_help[(2 * CERVER_HTTP_METRIC_HELP_LENGTH) + 1] = { 0 };
	(void) memset (escaped_help, '\\', 2 * CERVER_HTTP_METRIC_HELP_LENGTH);

	char expected[METRIC_TEST_LINE_SIZE] = { 0 };
	(void) snprintf (
		expected, METRIC_TEST_LINE_SIZE,
		"# HELP z %s\n# TYPE z gauge\nz{b=\"%s\"} 0\n", escaped_help, escaped_value
	);

	metric_test_expect (cerver, expected);

	(void) cerver_teardown (cerver);

}

static void test_metric_rejected (void) {

	Cerver *cerver = metric_test_cerver_create ();
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	static const char *const names[] = { "", "1a", "a-b", "a b", "\xc3\xb1", "cerver_requests", "cerver_" };
	for (size_t i = 0; i < (sizeof (names) / sizeof (const char *)); i++) {
		test_check_null_ptr (cerver_http_metric_counter (http_cerver, names[i], "", NULL, NULL));
	}

	static const char *const labels[] = { "", "1a", "a:b", "le", "__name__", "a-b" };
	for (size_t i = 0; i < (sizeof (labels) / sizeof (const char *)); i++) {
		test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", "", labels[i], "value"));
	}

	char text[METRIC_TEST_TEXT_SIZE] = { 0 };
	(void) memset (text, 'a', CERVER_HTTP_METRIC_NAME_LENGTH + 1);
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, text, "", NULL, NULL));
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", "", text, "value"));
	(void) memset (text, 'a', CERVER_HTTP_METRIC_VALUE_LENGTH + 1);
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", "", "b", text));
	(void) memset (text, 'a', CERVER_HTTP_METRIC_HELP_LENGTH + 1);
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", text, NULL, NULL));

	test_check_null_ptr (cerver_http_metric_counter (NULL, "a", "", NULL, NULL));
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, NULL, "", NULL, NULL));
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", NULL, NULL, NULL));
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", "", "b", NULL));
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", "", NULL, "value"));
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", "", "b", ""));
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", "", "b", "\xff"));
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "a", "\xc3", NULL, NULL));

	// the bounds
	const double unordered[] = { 1, 1 };
	const double infinite[] = { 1, (double) INFINITY };
	double many[CERVER_HTTP_METRIC_BUCKETS_MAX + 1] = { 0 };
	for (unsigned int i = 0; i <= CERVER_HTTP_METRIC_BUCKETS_MAX; i++) many[i] = i;
	test_check_null_ptr (cerver_http_metric_histogram (http_cerver, "h", "", NULL, NULL, unordered, 2));
	test_check_null_ptr (cerver_http_metric_histogram (http_cerver, "h", "", NULL, NULL, infinite, 2));
	test_check_null_ptr (cerver_http_metric_histogram (http_cerver, "h", "", NULL, NULL, many, CERVER_HTTP_METRIC_BUCKETS_MAX + 1));
	test_check_null_ptr (cerver_http_metric_histogram (http_cerver, "h", "", NULL, NULL, many, 0));
	test_check_null_ptr (cerver_http_metric_histogram (http_cerver, "h", "", NULL, NULL, NULL, 1));

	// a series that exists, another type and the names that a histogram uses
	test_check_ptr (cerver_http_metric_histogram (http_cerver, "h", "", "b", "1", many, CERVER_HTTP_METRIC_BUCKETS_MAX));
	test_check_null_ptr (cerver_http_metric_histogram (http_cerver, "h", "", "b", "1", many, CERVER_HTTP_METRIC_BUCKETS_MAX));
	test_check_null_ptr (cerver_http_metric_histogram (http_cerver, "h", "", "b", "2", many, 2));
	test_check_null_ptr (cerver_http_metric_gauge (http_cerver, "h", "", "b", "2"));
	test_check_null_ptr (cerver_http_metric_gauge (http_cerver, "h_bucket", "", NULL, NULL));
	test_check_null_ptr (cerver_http_metric_gauge (http_cerver, "h_sum", "", NULL, NULL));
	test_check_null_ptr (cerver_http_metric_gauge (http_cerver, "h_count", "", NULL, NULL));
	test_check_ptr (cerver_http_metric_gauge (http_cerver, "h_counter", "", NULL, NULL));

	test_check_ptr (cerver_http_metric_gauge (http_cerver, "g_sum", "", NULL, NULL));
	test_check_null_ptr (cerver_http_metric_histogram (http_cerver, "g", "", NULL, NULL, many, 2));
	test_check_null_ptr (cerver_http_metric_gauge (http_cerver, "g_sum", "", NULL, NULL));

	// one after the max
	for (unsigned int i = 3; i < CERVER_HTTP_METRICS_MAX; i++) {
		(void) snprintf (text, METRIC_TEST_TEXT_SIZE, "%u", i);
		test_check_ptr (cerver_http_metric_counter (http_cerver, "many_total", "", "b", text));
	}

	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "last_total", "", NULL, NULL));

	(void) cerver_teardown (cerver);

}

// the metrics of a cerver that started are read without a lock
static void test_metric_after_init (void) {

	Cerver *cerver = metric_test_cerver_create ();
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);
	test_check_null_ptr (cerver_http_metric_counter (http_cerver, "late_total", "", NULL, NULL));

	(void) cerver_teardown (cerver);

}

typedef struct MetricTestShared {

	CerverHttpMetric *counter;
	CerverHttpMetric *gauge;
	CerverHttpMetric *histogram;

} MetricTestShared;

static void *test_metric_thread (void *shared_ptr) {

	const MetricTestShared *shared = (const MetricTestShared *) shared_ptr;

	for (unsigned int i = 0; i < METRIC_TEST_UPDATES; i++) {
		cerver_http_metric_add (shared->counter, 1);
		cerver_http_metric_add (shared->gauge, (i % 2) ? -1 : 1);
		cerver_http_metric_observe (shared->histogram, i % 4);
	}

	return NULL;

}

// no update is lost, and the metrics can be read meanwhile
static void test_metric_threads (void) {

	Cerver *cerver = metric_test_cerver_create ();
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	MetricTestShared shared = {
		cerver_http_metric_counter (http_cerver, "a_total", "", NULL, NULL),
		cerver_http_metric_gauge (http_cerver, "b", "", NULL, NULL),
		cerver_http_metric_histogram (http_cerver, "c", "", NULL, NULL, metric_test_bounds, METRIC_TEST_N_BOUNDS)
	};

	pthread_t threads[METRIC_TEST_THREADS];
	for (unsigned int i = 0; i < METRIC_TEST_THREADS; i++) {
		test_check_int_eq (pthread_create (&threads[i], NULL, test_metric_thread, &shared), 0, NULL);
	}

	for (unsigned int i = 0; i < METRIC_TEST_THREADS; i++) {
		String *metrics = cerver_http_metrics_generate (http_cerver);
		test_check_ptr (metrics);
		str_delete (metrics);
	}

	for (unsigned int i = 0; i < METRIC_TEST_THREADS; i++) (void) pthread_join (threads[i], NULL);

	// 80000 updates, a quarter of each value
	metric_test_expect (
		cerver,
		"# HELP a_total \n# TYPE a_total counter\na_total 80000\n"
		"# HELP b \n# TYPE b gauge\nb 0\n"
		"# HELP c \n# TYPE c histogram\n"
		"c_bucket{le=\"0.1\"} 20000\nc_bucket{le=\"1\"} 40000\nc_bucket{le=\"2.5\"} 60000\n"
		"c_bucket{le=\"+Inf\"} 80000\nc_sum 120000\nc_count 80000\n"
	);

	(void) cerver_teardown (cerver);

}

void http_tests_metric (void) {

	(void) printf ("Testing HTTP application metrics...\n");

	test_metric_generate ();
	test_metric_ignored ();
	test_metric_escape ();
	test_metric_rejected ();
	test_metric_after_init ();
	test_metric_threads ();

	(void) printf ("Done!\n");

}
