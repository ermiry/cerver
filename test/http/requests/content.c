#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/http/requests/content.h>

#include "../../test.h"

static const char *content_type_text_string = { "html" };
static const char *content_type_undefined_string = { "undefined" };
static const char *content_type_css_string = { "css" };
static const char *content_type_js_string = { "js" };
static const char *content_type_json_string = { "json" };
static const char *content_type_octet_string = { "bin" };
static const char *content_type_jpg_string = { "jpg" };
static const char *content_type_png_string = { "png" };
static const char *content_type_ico_string = { "ico" };
static const char *content_type_gif_string = { "gif" };
static const char *content_type_audio_string = { "mp3" };

static const char *content_type_invalid_string = { "invalid" };

static const char *content_type_undefined_description = { "undefined" };
static const char *content_type_text_description = { "text/html; charset=UTF-8" };
static const char *content_type_css_description = { "text/css" };
static const char *content_type_js_description = { "application/javascript" };
static const char *content_type_json_description = { "application/json" };
static const char *content_type_octet_description = { "application/octet-stream" };
static const char *content_type_jpg_description = { "image/jpeg" };
static const char *content_type_png_description = { "image/png" };
static const char *content_type_ico_description = { "image/x-icon" };
static const char *content_type_gif_description = { "image/gif" };
static const char *content_type_audio_description = { "audio/mpeg" };

static void test_cerver_http_content_type_string (void) {

	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_NONE), content_type_undefined_string, NULL);

	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_HTML), content_type_text_string, NULL);
	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_CSS), content_type_css_string, NULL);
	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_JS), content_type_js_string, NULL);
	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_JSON), content_type_json_string, NULL);
	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_BIN), content_type_octet_string, NULL);
	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_JPG), content_type_jpg_string, NULL);
	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_PNG), content_type_png_string, NULL);
	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_ICO), content_type_ico_string, NULL);
	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_GIF), content_type_gif_string, NULL);
	test_check_str_eq (cerver_http_content_type_extension (HTTP_CONTENT_TYPE_MP3), content_type_audio_string, NULL);

	test_check_str_eq (cerver_http_content_type_extension ((const CerverHttpContentType) 100), content_type_undefined_string, NULL);

}

static void test_cerver_http_content_type_mime (void) {

	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_NONE), content_type_undefined_description, NULL);

	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_HTML), content_type_text_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_CSS), content_type_css_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_JS), content_type_js_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_JSON), content_type_json_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_BIN), content_type_octet_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_JPG), content_type_jpg_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_PNG), content_type_png_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_ICO), content_type_ico_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_GIF), content_type_gif_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime (HTTP_CONTENT_TYPE_MP3), content_type_audio_description, NULL);

	test_check_str_eq (cerver_http_content_type_mime ((const CerverHttpContentType) 100), content_type_undefined_description, NULL);

}

static void test_cerver_http_content_type_by_string (void) {

	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_text_description), HTTP_CONTENT_TYPE_HTML, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_css_description), HTTP_CONTENT_TYPE_CSS, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_js_description), HTTP_CONTENT_TYPE_JS, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_json_description), HTTP_CONTENT_TYPE_JSON, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_octet_description), HTTP_CONTENT_TYPE_BIN, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_jpg_description), HTTP_CONTENT_TYPE_JPG, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_png_description), HTTP_CONTENT_TYPE_PNG, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_ico_description), HTTP_CONTENT_TYPE_ICO, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_gif_description), HTTP_CONTENT_TYPE_GIF, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_audio_description), HTTP_CONTENT_TYPE_MP3, NULL);

	test_check_unsigned_eq (cerver_http_content_type_with_mime (content_type_invalid_string), HTTP_CONTENT_TYPE_NONE, NULL);

}

static void test_cerver_http_content_type_by_extension (void) {

	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_text_string), HTTP_CONTENT_TYPE_HTML, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_css_string), HTTP_CONTENT_TYPE_CSS, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_js_string), HTTP_CONTENT_TYPE_JS, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_json_string), HTTP_CONTENT_TYPE_JSON, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_octet_string), HTTP_CONTENT_TYPE_BIN, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_jpg_string), HTTP_CONTENT_TYPE_JPG, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_png_string), HTTP_CONTENT_TYPE_PNG, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_ico_string), HTTP_CONTENT_TYPE_ICO, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_gif_string), HTTP_CONTENT_TYPE_GIF, NULL);
	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_audio_string), HTTP_CONTENT_TYPE_MP3, NULL);

	test_check_unsigned_eq (cerver_http_content_type_with_extension (content_type_invalid_string), HTTP_CONTENT_TYPE_NONE, NULL);

}

static void test_cerver_http_content_type_mime_by_extension (void) {

	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_text_string), content_type_text_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_css_string), content_type_css_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_js_string), content_type_js_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_json_string), content_type_json_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_octet_string), content_type_octet_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_jpg_string), content_type_jpg_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_png_string), content_type_png_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_ico_string), content_type_ico_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_gif_string), content_type_gif_description, NULL);
	test_check_str_eq (cerver_http_content_type_mime_with_extension (content_type_audio_string), content_type_audio_description, NULL);

	test_check_null_ptr (cerver_http_content_type_mime_with_extension (content_type_invalid_string));

}

static void test_cerver_http_content_type_is_json (void) {

	test_check_bool_eq (cerver_http_content_type_is_json (content_type_text_description), false, NULL);
	test_check_bool_eq (cerver_http_content_type_is_json (content_type_css_description), false, NULL);
	test_check_bool_eq (cerver_http_content_type_is_json (content_type_js_description), false, NULL);
	test_check_bool_eq (cerver_http_content_type_is_json (content_type_json_description), true, NULL);
	test_check_bool_eq (cerver_http_content_type_is_json (content_type_octet_description), false, NULL);
	test_check_bool_eq (cerver_http_content_type_is_json (content_type_jpg_description), false, NULL);
	test_check_bool_eq (cerver_http_content_type_is_json (content_type_png_description), false, NULL);
	test_check_bool_eq (cerver_http_content_type_is_json (content_type_ico_description), false, NULL);
	test_check_bool_eq (cerver_http_content_type_is_json (content_type_gif_description), false, NULL);
	test_check_bool_eq (cerver_http_content_type_is_json (content_type_audio_description), false, NULL);

}

// the lookups of a NULL mime or extension find nothing
static void test_cerver_http_content_type_null (void) {

	test_check_int_eq (cerver_http_content_type_with_mime (NULL), HTTP_CONTENT_TYPE_NONE, NULL);
	test_check_int_eq (cerver_http_content_type_with_extension (NULL), HTTP_CONTENT_TYPE_NONE, NULL);
	test_check_null_ptr (cerver_http_content_type_mime_with_extension (NULL));
	test_check_bool_eq (cerver_http_content_type_is_json (NULL), false, NULL);

}

typedef struct TestContentTypeValue {

	const char *value;
	CerverHttpContentType type;

} TestContentTypeValue;

// the values that clients send: the type has no case and it ends where its parameters start
static const TestContentTypeValue content_type_values[] = {
	{ "application/json; charset=utf-8", HTTP_CONTENT_TYPE_JSON },
	{ "application/json;charset=utf-8", HTTP_CONTENT_TYPE_JSON },
	{ "application/json\t;charset=utf-8", HTTP_CONTENT_TYPE_JSON },
	{ "application/json ", HTTP_CONTENT_TYPE_JSON },
	{ "application/json;", HTTP_CONTENT_TYPE_JSON },
	{ "Application/JSON", HTTP_CONTENT_TYPE_JSON },
	{ "APPLICATION/JSON; charset=UTF-8", HTTP_CONTENT_TYPE_JSON },
	{ "text/html", HTTP_CONTENT_TYPE_HTML },
	{ "text/html; charset=iso-8859-1", HTTP_CONTENT_TYPE_HTML },
	{ "Text/CSS", HTTP_CONTENT_TYPE_CSS },
	{ "application/jsonp", HTTP_CONTENT_TYPE_NONE },
	{ "application/jso", HTTP_CONTENT_TYPE_NONE },
	{ "application/json charset=utf-8", HTTP_CONTENT_TYPE_NONE },
	{ "text/x-other; type=application/json", HTTP_CONTENT_TYPE_NONE },
	{ "; charset=utf-8", HTTP_CONTENT_TYPE_NONE },
	{ "", HTTP_CONTENT_TYPE_NONE }
};

static void test_cerver_http_content_type_values (void) {

	for (size_t idx = 0; idx < (sizeof (content_type_values) / sizeof (TestContentTypeValue)); idx++) {
		const TestContentTypeValue *expected = &content_type_values[idx];

		test_check_unsigned_eq (cerver_http_content_type_with_mime (expected->value), expected->type, expected->value);

		test_check_bool_eq (
			cerver_http_content_type_is_json (expected->value), expected->type == HTTP_CONTENT_TYPE_JSON, expected->value
		);
	}

}

// the videos of QuickTime and Matroska
static void test_cerver_http_content_type_videos (void) {

	static const char *videos[][2] = { { "mov", "video/quicktime" }, { "mkv", "video/x-matroska" } };

	for (size_t idx = 0; idx < (sizeof (videos) / sizeof (videos[0])); idx++) {
		const char *mime = cerver_http_content_type_mime_with_extension (videos[idx][0]);
		test_check_ptr (mime);
		test_check_str_eq (mime, videos[idx][1], NULL);

		test_check_str_eq (
			cerver_http_content_type_extension (cerver_http_content_type_with_mime (videos[idx][1])), videos[idx][0], NULL
		);
	}

}

// every row of the table is found by its extension and by its mime
static void test_cerver_http_content_type_table (void) {

	#define XX(num, name, extension, description, mime)															\
		test_check_str_eq (																						\
			cerver_http_content_type_mime (cerver_http_content_type_with_extension (#extension)), #mime, #name	\
		);																										\
		test_check_str_eq (cerver_http_content_type_mime_with_extension (#extension), #mime, #name);			\
		test_check_str_eq (cerver_http_content_type_mime (cerver_http_content_type_with_mime (#mime)), #mime, #name);
	HTTP_CONTENT_TYPE_MAP(XX)
	#undef XX

}

void http_tests_contents (void) {

	(void) printf ("Testing HTTP contents...\n");

	test_cerver_http_content_type_string ();
	test_cerver_http_content_type_mime ();
	test_cerver_http_content_type_by_string ();
	test_cerver_http_content_type_by_extension ();
	test_cerver_http_content_type_mime_by_extension ();
	test_cerver_http_content_type_is_json ();
	test_cerver_http_content_type_null ();
	test_cerver_http_content_type_values ();
	test_cerver_http_content_type_videos ();
	test_cerver_http_content_type_table ();

	(void) printf ("Done!\n");

}
