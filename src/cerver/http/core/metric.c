#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/metric.h"
#include "cerver/http/core/types.h"

#include "cerver/json/internal.h"

#include "cerver/utils/log.h"

// more than what a line has besides its values: "{", "=\"", "\",le=\"", "\"} ", "# HELP " or "\n# TYPE "
#define HTTP_METRIC_LINE_EXTRA_SIZE			32

// each byte of a text can need another one before it
#define HTTP_METRIC_ESCAPED_VALUE_SIZE		((2 * CERVER_HTTP_METRIC_VALUE_LENGTH) + 1)
#define HTTP_METRIC_ESCAPED_HELP_SIZE		((2 * CERVER_HTTP_METRIC_HELP_LENGTH) + 1)

#define HTTP_METRIC_NUMBER_SIZE				64

static const char http_metric_escape = '\\';
static const char http_metric_quote = '"';
static const char http_metric_new_line = '\n';
static const char http_metric_escaped_new_line = 'n';
static const char http_metric_decimal_comma = ',';
static const char http_metric_decimal_point = '.';

static const char http_metric_reserved_prefix[] = { "cerver_" };
static const char http_metric_reserved_label_prefix[] = { "__" };
static const char http_metric_bucket_label[] = { "le" };
static const char http_metric_infinite_bound[] = { "+Inf" };

static const char http_metric_suffix_none[] = { "" };
static const char http_metric_suffix_bucket[] = { "_bucket" };
static const char http_metric_suffix_sum[] = { "_sum" };
static const char http_metric_suffix_count[] = { "_count" };

typedef enum HttpMetricType {

	HTTP_METRIC_TYPE_COUNTER		= 0,
	HTTP_METRIC_TYPE_GAUGE			= 1,
	HTTP_METRIC_TYPE_HISTOGRAM		= 2

} HttpMetricType;

static const char *const http_metric_types[] = { "counter", "gauge", "histogram" };

struct _CerverHttpMetric {

	HttpMetricType type;

	char name[CERVER_HTTP_METRIC_NAME_LENGTH + 1];
	char label[CERVER_HTTP_METRIC_NAME_LENGTH + 1];

	// both are already escaped
	char value[HTTP_METRIC_ESCAPED_VALUE_SIZE];
	char help[HTTP_METRIC_ESCAPED_HELP_SIZE];

	// the value of a counter or a gauge, and the sum of a histogram
	double total;

	// each bucket only counts its own values, the last one has what is over every bound
	unsigned int n_bounds;
	double bounds[CERVER_HTTP_METRIC_BUCKETS_MAX];
	u64 buckets[CERVER_HTTP_METRIC_BUCKETS_MAX + 1];

};

// what a series is created with
typedef struct HttpMetricValues {

	HttpMetricType type;

	const char *name;
	const char *help;
	const char *label;
	const char *value;

	const double *bounds;
	unsigned int n_bounds;

} HttpMetricValues;

void http_metric_delete (void *metric_ptr) {

	if (metric_ptr) free (metric_ptr);

}

#pragma region validate

static bool http_metric_name_is_valid (const char *name, const bool colons) {

	const size_t length = strnlen (name, CERVER_HTTP_METRIC_NAME_LENGTH + 1);

	bool valid = length && (length <= CERVER_HTTP_METRIC_NAME_LENGTH) && !isdigit ((unsigned char) name[0]);
	for (size_t i = 0; valid && (i < length); i++) {
		const unsigned char character = (unsigned char) name[i];
		valid = (character < 0x80) && (isalnum (character) || (character == '_') || (colons && (character == ':')));
	}

	return valid;

}

static bool http_metric_text_is_valid (const char *text, const size_t max_length) {

	const size_t length = strnlen (text, max_length + 1);

	return (length <= max_length) && json_text_is_valid ((const u8 *) text, length);

}

static bool http_metric_label_is_valid (const char *label, const char *value) {

	bool valid = !label && !value;

	if (label && value) {
		valid = http_metric_name_is_valid (label, false)
			&& strcmp (label, http_metric_bucket_label)
			&& strncmp (label, http_metric_reserved_label_prefix, sizeof (http_metric_reserved_label_prefix) - 1)
			&& *value && http_metric_text_is_valid (value, CERVER_HTTP_METRIC_VALUE_LENGTH);
	}

	return valid;

}

static bool http_metric_bounds_are_valid (const HttpMetricValues *values) {

	bool valid = values->bounds && values->n_bounds && (values->n_bounds <= CERVER_HTTP_METRIC_BUCKETS_MAX);
	for (unsigned int i = 0; valid && (i < values->n_bounds); i++) {
		valid = isfinite (values->bounds[i]) && (!i || (values->bounds[i] > values->bounds[i - 1]));
	}

	return valid;

}

static bool http_metric_values_are_valid (const HttpMetricValues *values) {

	return values->name && values->help
		&& http_metric_name_is_valid (values->name, true)
		&& strncmp (values->name, http_metric_reserved_prefix, sizeof (http_metric_reserved_prefix) - 1)
		&& http_metric_text_is_valid (values->help, CERVER_HTTP_METRIC_HELP_LENGTH)
		&& http_metric_label_is_valid (values->label, values->value)
		&& ((values->type != HTTP_METRIC_TYPE_HISTOGRAM) || http_metric_bounds_are_valid (values));

}

// returns true if the name is the one of the histogram with one of its suffixes
static bool http_metric_name_is_of_histogram (const char *name, const char *histogram) {

	const size_t length = strlen (histogram);
	const char *suffix = name + length;

	return !strncmp (name, histogram, length)
		&& (
			!strcmp (suffix, http_metric_suffix_bucket)
			|| !strcmp (suffix, http_metric_suffix_sum)
			|| !strcmp (suffix, http_metric_suffix_count)
		);

}

static bool http_metric_has_bounds (const CerverHttpMetric *metric, const CerverHttpMetric *other) {

	bool retval = (metric->n_bounds == other->n_bounds);

	for (unsigned int i = 0; retval && (i < metric->n_bounds); i++) {
		retval = !(metric->bounds[i] < other->bounds[i]) && !(metric->bounds[i] > other->bounds[i]);
	}

	return retval;

}

// two series of a name must have the same type and the same bounds, and another label
static bool http_metric_shares_name (const CerverHttpMetric *metric, const CerverHttpMetric *other) {

	return (metric->type == other->type)
		&& http_metric_has_bounds (metric, other)
		&& (strcmp (metric->label, other->label) || strcmp (metric->value, other->value));

}

static bool http_metric_fits_with (const CerverHttpMetric *metric, const CerverHttpMetric *other) {

	bool fits = true;

	if (!strcmp (metric->name, other->name)) fits = http_metric_shares_name (metric, other);

	else {
		fits = !((other->type == HTTP_METRIC_TYPE_HISTOGRAM) && http_metric_name_is_of_histogram (metric->name, other->name))
			&& !((metric->type == HTTP_METRIC_TYPE_HISTOGRAM) && http_metric_name_is_of_histogram (other->name, metric->name));
	}

	return fits;

}

#pragma endregion

#pragma region create

static void http_metric_escape_text (const char *text, char *escaped, const bool quotes) {

	size_t length = 0;
	for (const char *current = text; *current; current++) {
		const bool new_line = (*current == http_metric_new_line);

		if (new_line || (*current == http_metric_escape) || (quotes && (*current == http_metric_quote))) {
			escaped[length++] = http_metric_escape;
		}

		escaped[length++] = new_line ? http_metric_escaped_new_line : *current;
	}

	escaped[length] = '\0';

}

static CerverHttpMetric *http_metric_new (const HttpMetricValues *values) {

	CerverHttpMetric *metric = (CerverHttpMetric *) calloc (1, sizeof (CerverHttpMetric));
	if (metric) {
		metric->type = values->type;

		(void) strcpy (metric->name, values->name);
		http_metric_escape_text (values->help, metric->help, false);

		if (values->label) {
			(void) strcpy (metric->label, values->label);
			http_metric_escape_text (values->value, metric->value, true);
		}

		metric->n_bounds = values->n_bounds;
		for (unsigned int i = 0; i < values->n_bounds; i++) metric->bounds[i] = values->bounds[i];
	}

	return metric;

}

static bool http_metric_fits (const HttpCerver *http_cerver, const CerverHttpMetric *metric) {

	bool fits = true;

	for (const ListElement *le = dlist_start (http_cerver->metrics); le && fits; le = le->next) {
		fits = http_metric_fits_with (metric, (const CerverHttpMetric *) le->data);
	}

	return fits;

}

static CerverHttpMetric *http_metric_create (
	HttpCerver *http_cerver, const HttpMetricValues *values
) {

	CerverHttpMetric *metric = NULL;

	// a cerver that started has its reference, and its metrics are read without a lock
	if (
		http_cerver && http_cerver->metrics && !http_cerver->global_reference
		&& (dlist_size (http_cerver->metrics) < CERVER_HTTP_METRICS_MAX)
		&& http_metric_values_are_valid (values)
	) {
		metric = http_metric_new (values);

		if (
			metric
			&& (
				!http_metric_fits (http_cerver, metric)
				|| dlist_insert_at_end_unsafe (http_cerver->metrics, metric)
			)
		) {
			http_metric_delete (metric);
			metric = NULL;
		}
	}

	if (!metric) {
		cerver_log_error (
			"cerver_http_metric_%s () - the metric \"%.*s\" can not be created",
			http_metric_types[values->type], CERVER_HTTP_METRIC_NAME_LENGTH, values->name ? values->name : ""
		);
	}

	return metric;

}

CerverHttpMetric *cerver_http_metric_counter (
	HttpCerver *http_cerver, const char *name, const char *help, const char *label, const char *value
) {

	const HttpMetricValues values = { HTTP_METRIC_TYPE_COUNTER, name, help, label, value, NULL, 0 };

	return http_metric_create (http_cerver, &values);

}

CerverHttpMetric *cerver_http_metric_gauge (
	HttpCerver *http_cerver, const char *name, const char *help, const char *label, const char *value
) {

	const HttpMetricValues values = { HTTP_METRIC_TYPE_GAUGE, name, help, label, value, NULL, 0 };

	return http_metric_create (http_cerver, &values);

}

CerverHttpMetric *cerver_http_metric_histogram (
	HttpCerver *http_cerver, const char *name, const char *help, const char *label, const char *value,
	const double *bounds, const unsigned int n_bounds
) {

	const HttpMetricValues values = { HTTP_METRIC_TYPE_HISTOGRAM, name, help, label, value, bounds, n_bounds };

	return http_metric_create (http_cerver, &values);

}

#pragma endregion

#pragma region update

// the generic atomic builtins are used for doubles, there is no atomic add for them
static void http_metric_total_add (CerverHttpMetric *metric, const double amount) {

	double current = 0;
	__atomic_load (&metric->total, &current, __ATOMIC_RELAXED);

	double updated = current + amount;
	while (!__atomic_compare_exchange (
		&metric->total, &current, &updated, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED
	)) {
		updated = current + amount;
	}

}

void cerver_http_metric_add (CerverHttpMetric *metric, const double value) {

	if (
		metric && isfinite (value)
		&& ((metric->type == HTTP_METRIC_TYPE_GAUGE) || ((metric->type == HTTP_METRIC_TYPE_COUNTER) && (value >= 0)))
	) {
		http_metric_total_add (metric, value);
	}

}

void cerver_http_metric_set (CerverHttpMetric *metric, const double value) {

	if (metric && (metric->type == HTTP_METRIC_TYPE_GAUGE) && isfinite (value)) {
		double desired = value;
		__atomic_store (&metric->total, &desired, __ATOMIC_RELAXED);
	}

}

void cerver_http_metric_observe (CerverHttpMetric *metric, const double value) {

	if (metric && (metric->type == HTTP_METRIC_TYPE_HISTOGRAM) && isfinite (value)) {
		unsigned int bucket = 0;
		while ((bucket < metric->n_bounds) && (value > metric->bounds[bucket])) bucket += 1;

		(void) __atomic_add_fetch (&metric->buckets[bucket], 1, __ATOMIC_RELAXED);
		http_metric_total_add (metric, value);
	}

}

#pragma endregion

#pragma region generate

// the shortest of both that is read as the same double, always with a point
static void http_metric_number (const double value, char *number) {

	(void) snprintf (number, HTTP_METRIC_NUMBER_SIZE, "%.15g", value);

	const double written = strtod (number, NULL);
	if ((written < value) || (written > value)) {
		(void) snprintf (number, HTTP_METRIC_NUMBER_SIZE, "%.17g", value);
	}

	char *comma = strchr (number, http_metric_decimal_comma);
	if (comma) *comma = http_metric_decimal_point;

}

// a line is written whole or it is not written: the scrape would be rejected with a part of one
static bool http_metric_reserve (String *metrics, const size_t length) {

	size_t capacity = metrics->len + length + 1;
	if (capacity > metrics->max_len) capacity *= 2;

	return !str_reserve (metrics, capacity);

}

// "name_suffix{label="value",le="bound"} number"
static void http_metric_line (
	String *metrics, const CerverHttpMetric *metric,
	const char *suffix, const char *bound, const char *number
) {

	const size_t length = strlen (metric->name) + strlen (suffix) + strlen (metric->label) + strlen (metric->value)
		+ (bound ? strlen (bound) : 0) + strlen (number) + HTTP_METRIC_LINE_EXTRA_SIZE;

	if (!http_metric_reserve (metrics, length)) return;

	str_append_c_string (metrics, metric->name);
	str_append_c_string (metrics, suffix);

	const bool has_label = metric->label[0];
	if (has_label || bound) str_append_c_string (metrics, "{");

	if (has_label) {
		str_append_c_string (metrics, metric->label);
		str_append_c_string (metrics, "=\"");
		str_append_c_string (metrics, metric->value);
		str_append_c_string (metrics, "\"");
	}

	if (bound) {
		if (has_label) str_append_c_string (metrics, ",");
		str_append_c_string (metrics, http_metric_bucket_label);
		str_append_c_string (metrics, "=\"");
		str_append_c_string (metrics, bound);
		str_append_c_string (metrics, "\"");
	}

	if (has_label || bound) str_append_c_string (metrics, "}");

	str_append_c_string (metrics, " ");
	str_append_c_string (metrics, number);
	str_append_c_string (metrics, "\n");

}

static void http_metric_header (String *metrics, const CerverHttpMetric *metric) {

	const size_t length = (strlen (metric->name) * 2) + strlen (metric->help)
		+ strlen (http_metric_types[metric->type]) + HTTP_METRIC_LINE_EXTRA_SIZE;

	if (!http_metric_reserve (metrics, length)) return;

	str_append_c_string (metrics, "# HELP ");
	str_append_c_string (metrics, metric->name);
	str_append_c_string (metrics, " ");
	str_append_c_string (metrics, metric->help);
	str_append_c_string (metrics, "\n# TYPE ");
	str_append_c_string (metrics, metric->name);
	str_append_c_string (metrics, " ");
	str_append_c_string (metrics, http_metric_types[metric->type]);
	str_append_c_string (metrics, "\n");

}

static void http_metric_count_write (const u64 count, char *number) {

	(void) snprintf (number, HTTP_METRIC_NUMBER_SIZE, "%llu", (unsigned long long) count);

}

// the count is the one of the buckets, so both always agree
static void http_metric_histogram_series (
	String *metrics, const CerverHttpMetric *metric, const char *total
) {

	char number[HTTP_METRIC_NUMBER_SIZE] = { 0 };

	u64 cumulative = 0;
	for (unsigned int i = 0; i <= metric->n_bounds; i++) {
		cumulative += __atomic_load_n (&metric->buckets[i], __ATOMIC_RELAXED);
		http_metric_count_write (cumulative, number);

		char bound[HTTP_METRIC_NUMBER_SIZE] = { 0 };
		if (i < metric->n_bounds) http_metric_number (metric->bounds[i], bound);

		http_metric_line (
			metrics, metric, http_metric_suffix_bucket,
			(i < metric->n_bounds) ? bound : http_metric_infinite_bound, number
		);
	}

	http_metric_line (metrics, metric, http_metric_suffix_sum, NULL, total);
	http_metric_line (metrics, metric, http_metric_suffix_count, NULL, number);

}

static void http_metric_series (String *metrics, const CerverHttpMetric *metric) {

	double value = 0;
	__atomic_load (&metric->total, &value, __ATOMIC_RELAXED);

	char total[HTTP_METRIC_NUMBER_SIZE] = { 0 };
	http_metric_number (value, total);

	if (metric->type == HTTP_METRIC_TYPE_HISTOGRAM) http_metric_histogram_series (metrics, metric, total);
	else http_metric_line (metrics, metric, http_metric_suffix_none, NULL, total);

}

static bool http_metric_is_first_of_name (const HttpCerver *http_cerver, const CerverHttpMetric *metric) {

	const ListElement *le = dlist_start (http_cerver->metrics);
	while (strcmp (((const CerverHttpMetric *) le->data)->name, metric->name)) le = le->next;

	return le->data == metric;

}

// the lines of a name go together, after its only header
void http_metrics_application (String *metrics, const HttpCerver *http_cerver) {

	const ListElement *first = http_cerver->metrics ? dlist_start (http_cerver->metrics) : NULL;

	for (const ListElement *le = first; le; le = le->next) {
		const CerverHttpMetric *metric = (const CerverHttpMetric *) le->data;

		if (http_metric_is_first_of_name (http_cerver, metric)) {
			http_metric_header (metrics, metric);

			for (const ListElement *series = le; series; series = series->next) {
				const CerverHttpMetric *current = (const CerverHttpMetric *) series->data;
				if (!strcmp (current->name, metric->name)) http_metric_series (metrics, current);
			}
		}
	}

}

#pragma endregion
