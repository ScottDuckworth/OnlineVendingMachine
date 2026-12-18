#pragma once

#include <stddef.h>
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Decode an application/x-www-form-urlencoded value into dst (always NUL-terminated).
 */
void http_url_decode(const char *src, size_t src_len, char *dst, size_t dst_size);

/**
 * HTML-escape special characters (&, <, >, ", ') into dst (always NUL-terminated).
 */
void http_html_escape(const char *src, char *dst, size_t dst_size);

/**
 * Extract and URL-decode a field by key from an application/x-www-form-urlencoded body.
 */
void http_extract_form_field(const char *body, const char *key, char *out, size_t out_size);

/**
 * Trim whitespace/trailing slashes and convert https:// or http:// to wss://.
 */
void http_normalize_wss_url(char *url, size_t max_len);

/**
 * Allocate and read a bounded HTTP POST body from req.
 * Returns a heap-allocated NUL-terminated string (caller must free), or NULL on error
 * (in which case an appropriate HTTP error response has already been sent).
 */
char *http_read_post_body(httpd_req_t *req, size_t max_len);

#ifdef __cplusplus
}
#endif
