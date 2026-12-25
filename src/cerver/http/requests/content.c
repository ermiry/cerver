#include <stdbool.h>
#include <string.h>
#include <strings.h>

#include "cerver/files/files.h"

#include "cerver/http/core/internal.h"
#include "cerver/http/requests/content.h"

// the spaces that can be between a type and its parameters
static const char *const content_type_spaces = { " \t" };

const char *http_content_type_extension (
	const ContentType content_type
) {

	switch (content_type) {
		#define XX(num, name, extension, description, mime) case HTTP_CONTENT_TYPE_##name: return #extension;
		HTTP_CONTENT_TYPE_MAP(XX)
		#undef XX
	}

	return http_content_type_extension (HTTP_CONTENT_TYPE_NONE);

}

const char *http_content_type_description (
	const ContentType content_type
) {

	switch (content_type) {
		#define XX(num, name, extension, description, mime) case HTTP_CONTENT_TYPE_##name: return #description;
		HTTP_CONTENT_TYPE_MAP(XX)
		#undef XX
	}

	return http_content_type_description (HTTP_CONTENT_TYPE_NONE);

}

const char *http_content_type_mime (
	const ContentType content_type
) {

	switch (content_type) {
		#define XX(num, name, extension, description, mime) case HTTP_CONTENT_TYPE_##name: return #mime;
		HTTP_CONTENT_TYPE_MAP(XX)
		#undef XX
	}

	return http_content_type_mime (HTTP_CONTENT_TYPE_NONE);

}

// the type has no case and it ends with the value, or where its parameters start
// a mime of the table can also have parameters, like the one of html
bool http_content_type_has_mime (const char *value, const char *mime) {

	const size_t mime_len = strcspn (mime, ";");

	bool result = false;

	if (!strncasecmp (value, mime, mime_len)) {
		const char *end = value + mime_len;
		end += strspn (end, content_type_spaces);

		result = (*end == '\0') || (*end == ';');
	}

	return result;

}

// a NULL mime is not found
ContentType http_content_type_with_mime (
	const char *mime_string
) {

	if (mime_string) {
		#define XX(num, name, extension, description, mime) \
			if (http_content_type_has_mime (mime_string, #mime)) return HTTP_CONTENT_TYPE_##name;
		HTTP_CONTENT_TYPE_MAP(XX)
		#undef XX
	}

	return HTTP_CONTENT_TYPE_NONE;

}

// a NULL extension is not found
ContentType http_content_type_with_extension (
	const char *extension_string
) {

	if (extension_string) {
		#define XX(num, name, extension, description, mime) if (!strcmp (#extension, extension_string)) return HTTP_CONTENT_TYPE_##name;
		HTTP_CONTENT_TYPE_MAP(XX)
		#undef XX
	}

	return HTTP_CONTENT_TYPE_NONE;

}

// a NULL extension is not found
const char *http_content_type_mime_with_extension (
	const char *extension_string
) {

	if (extension_string) {
		#define XX(num, name, extension, description, mime) if (!strcmp (#extension, extension_string)) return #mime;
		HTTP_CONTENT_TYPE_MAP(XX)
		#undef XX
	}

	return NULL;

}

// a NULL content type is not json
bool http_content_type_is_json (
	const char *description
) {

	return description && http_content_type_has_mime (description, "application/json");

}

ContentType http_content_type_from_filename (
	const char *filename
) {

	unsigned int ext_len = 0;
	const char *ext = files_get_file_extension_reference (
		filename, &ext_len
	);

	return ext ? http_content_type_with_extension (ext) : HTTP_CONTENT_TYPE_NONE;

}
