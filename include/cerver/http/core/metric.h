/**
 * @file cerver/http/core/metric.h
 * @brief The metrics of the application, that are served with the ones of cerver.
 */

#ifndef _CERVER_HTTP_METRIC_H_
#define _CERVER_HTTP_METRIC_H_

#include "cerver/types/string.h"

#include "cerver/config.h"

/**
 * @defgroup http_metric Application metrics
 * @ingroup http_core
 * @brief Counters, gauges and histograms of the application, for Prometheus.
 *
 * A series is a name with its label, and it is created once before cerver_start (); it lives as long as its cerver,
 * that releases it. The ones that share a name share their type, and the help of the first one. The value of a label
 * is fixed when its series is created, so the metrics can not grow with the users or with the urls.
 *
 * They are updated from any thread without a lock, and are written by http_cerver_metrics_generate (), after the ones
 * of cerver. Each process counts its own.
 * @{
 */

/** @brief The most series of a cerver. */
#define HTTP_METRICS_MAX					256

/** @brief The longest name of a metric, and the longest name of a label. */
#define HTTP_METRIC_NAME_LENGTH				128
/** @brief The longest value of a label. */
#define HTTP_METRIC_VALUE_LENGTH			256
/** @brief The longest help. */
#define HTTP_METRIC_HELP_LENGTH				512

/** @brief The most bounds of a histogram. */
#define HTTP_METRIC_BUCKETS_MAX				64

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;

/** @brief A series of a metric of the application, its fields are private. */
typedef struct _HttpMetric HttpMetric;

/**
 * @brief Creates a counter, a value that only goes up.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] name its name, `[a-zA-Z_:][a-zA-Z0-9_:]*`; by convention it ends with _total
 * @param[in] help what it counts, "" for none
 * @param[in] label the name of its label, `[a-zA-Z_][a-zA-Z0-9_]*`; NULL without one
 * @param[in] value the value of its label, not empty; NULL without a label
 * @return the new series, that belongs to the cerver, or NULL, with an error in the log: a NULL argument; a text that
 * is not valid, is too long or is not UTF-8; a name that starts with cerver_, or the label le or one that starts with
 * __; a series that exists; a name with another type, or that a histogram uses (_bucket, _sum and _count);
 * #HTTP_METRICS_MAX series; a cerver that already started; or without memory
 * @since 2.0.4
 */
CERVER_EXPORT HttpMetric *http_cerver_metric_counter (
	struct _HttpCerver *http_cerver, const char *name, const char *help, const char *label, const char *value
);

/**
 * @brief Creates a gauge, a value that goes up and down.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] name its name
 * @param[in] help what it measures, "" for none
 * @param[in] label the name of its label, NULL without one
 * @param[in] value the value of its label, NULL without a label
 * @return the new series, NULL like http_cerver_metric_counter ()
 * @since 2.0.4
 */
CERVER_EXPORT HttpMetric *http_cerver_metric_gauge (
	struct _HttpCerver *http_cerver, const char *name, const char *help, const char *label, const char *value
);

/**
 * @brief Creates a histogram, that counts the values up to each bound and adds them.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] name its name
 * @param[in] help what it measures, "" for none
 * @param[in] label the name of its label, NULL without one
 * @param[in] value the value of its label, NULL without a label
 * @param[in] bounds the bounds, finite and ascending; they are copied, and the one of +Inf is always added
 * @param[in] n_bounds how many they are, from 1 to #HTTP_METRIC_BUCKETS_MAX
 * @return the new series, NULL like http_cerver_metric_counter (), and when its bounds are not valid or are not the
 * ones of the other series of its name
 * @since 2.0.4
 */
CERVER_EXPORT HttpMetric *http_cerver_metric_histogram (
	struct _HttpCerver *http_cerver, const char *name, const char *help, const char *label, const char *value,
	const double *bounds, const unsigned int n_bounds
);

/**
 * @brief Adds to a counter or to a gauge.
 *
 * @param[in,out] metric the series, NULL or a histogram is ignored
 * @param[in] value what is added; one that is not finite is ignored, and a negative one in a counter too
 * @threadsafety Safe from any thread.
 * @since 2.0.4
 */
CERVER_EXPORT void http_metric_add (HttpMetric *metric, const double value);

/**
 * @brief Sets the value of a gauge.
 *
 * @param[in,out] metric the series, NULL or another type is ignored
 * @param[in] value the value, one that is not finite is ignored
 * @threadsafety Safe from any thread.
 * @since 2.0.4
 */
CERVER_EXPORT void http_metric_set (HttpMetric *metric, const double value);

/**
 * @brief Counts a value in a histogram.
 *
 * @param[in,out] metric the series, NULL or another type is ignored
 * @param[in] value the value, one that is not finite is ignored
 * @threadsafety Safe from any thread.
 * @since 2.0.4
 */
CERVER_EXPORT void http_metric_observe (HttpMetric *metric, const double value);

/**
 * @brief Releases a series.
 *
 * @param[in] metric_ptr the series, it can be NULL
 * @note For the internal methods of cerver: the cerver releases its series.
 * @since 2.0.4
 */
CERVER_PRIVATE void http_metric_delete (void *metric_ptr);

/**
 * @brief Adds the series of the application to the metrics.
 *
 * @param[in,out] metrics the metrics
 * @param[in] http_cerver the HttpCerver
 * @note For the internal methods of cerver.
 * @since 2.0.4
 */
CERVER_PRIVATE void http_cerver_metrics_append (String *metrics, const struct _HttpCerver *http_cerver);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
