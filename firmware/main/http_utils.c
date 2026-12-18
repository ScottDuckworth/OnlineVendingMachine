#include "http_utils.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "device_config.h"

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void http_url_decode(const char *src, size_t src_len, char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) {
        return;
    }
    size_t di = 0;
    for (size_t si = 0; si < src_len && di + 1 < dst_size; si++) {
        if (src[si] == '+') {
            dst[di++] = ' ';
        } else if (src[si] == '%' && si + 2 < src_len) {
            int hi = hex_val(src[si + 1]);
            int lo = hex_val(src[si + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[di++] = (char)((hi << 4) | lo);
                si += 2;
            } else {
                dst[di++] = src[si];
            }
        } else {
            dst[di++] = src[si];
        }
    }
    dst[di] = '\0';
}

void http_html_escape(const char *src, char *dst, size_t dst_size)
{
    if (dst == NULL || dst_size == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 1 < dst_size; si++) {
        const char *rep = NULL;
        switch (src[si]) {
        case '&':  rep = "&amp;";  break;
        case '<':  rep = "&lt;";   break;
        case '>':  rep = "&gt;";   break;
        case '"':  rep = "&quot;"; break;
        case '\'': rep = "&#39;";  break;
        default: break;
        }
        if (rep != NULL) {
            size_t rlen = strlen(rep);
            if (di + rlen >= dst_size) break;
            memcpy(dst + di, rep, rlen);
            di += rlen;
        } else {
            dst[di++] = src[si];
        }
    }
    dst[di] = '\0';
}

void http_extract_form_field(const char *body, const char *key, char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return;
    }
    out[0] = '\0';
    if (body == NULL || key == NULL) {
        return;
    }

    size_t key_len = strlen(key);
    const char *p = body;

    while (*p != '\0') {
        const char *amp = strchr(p, '&');
        size_t pair_len = amp ? (size_t)(amp - p) : strlen(p);

        if (pair_len > key_len && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            const char *val = p + key_len + 1;
            size_t val_len = pair_len - (key_len + 1);
            http_url_decode(val, val_len, out, out_size);
            return;
        }

        if (!amp) break;
        p = amp + 1;
    }
}

void http_normalize_wss_url(char *url, size_t max_len)
{
    if (url == NULL || max_len == 0) {
        return;
    }

    /* Trim leading/trailing whitespace and trailing slashes */
    char *start = url;
    while (*start != '\0' && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != url) {
        memmove(url, start, strlen(start) + 1);
    }
    size_t len = strlen(url);
    while (len > 0 && (isspace((unsigned char)url[len - 1]) || url[len - 1] == '/')) {
        url[--len] = '\0';
    }

    /* Convert https:// -> wss:// or http:// -> wss:// for operator convenience */
    if (strncmp(url, "https://", 8) == 0) {
        char tmp[DEVICE_CFG_WSS_URL_MAX];
        snprintf(tmp, sizeof(tmp), "wss://%s", url + 8);
        snprintf(url, max_len, "%s", tmp);
    } else if (strncmp(url, "http://", 7) == 0) {
        char tmp[DEVICE_CFG_WSS_URL_MAX];
        snprintf(tmp, sizeof(tmp), "wss://%s", url + 7);
        snprintf(url, max_len, "%s", tmp);
    }
}

char *http_read_post_body(httpd_req_t *req, size_t max_len)
{
    int total = req->content_len;
    if (total <= 0 || (size_t)total >= max_len) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form submission");
        return NULL;
    }

    char *body = malloc((size_t)total + 1);
    if (body == NULL) {
        httpd_resp_send_500(req);
        return NULL;
    }

    int received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, body + received, (size_t)(total - received));
        if (r <= 0) {
            free(body);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to read body");
            return NULL;
        }
        received += r;
    }
    body[received] = '\0';
    return body;
}
