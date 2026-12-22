// Request checks and JSON helpers for the web server. Plain C with no ESP-IDF
// dependencies, so they can be tested on the host.
#pragma once

#include <stdbool.h>
#include <stddef.h>

// Escape src for use inside a JSON string. Output is truncated at an escape
// boundary if dst is too small; 6 * strlen(src) + 1 bytes always fits.
void web_util_json_escape(char *dst, size_t dst_sz, const char *src);

// False if objects/arrays nest deeper than max_depth. cJSON recurses once per
// level, so this must be checked before parsing untrusted input.
bool web_util_json_depth_ok(const char *json, int max_depth);

// Host header: an IPv4 literal or a TreadLink hostname, with optional port.
// Anything else may be a DNS rebinding attempt.
bool web_util_host_allowed(const char *host);

// Origin header matches the (already allowed) Host header
bool web_util_origin_matches(const char *origin, const char *host);

// Content-Type is application/json, with optional parameters
bool web_util_is_json_type(const char *content_type);

// Content-Type is application/octet-stream (firmware upload)
bool web_util_is_binary_type(const char *content_type);

// True if both are "X.Y.Z" (with an optional leading v) and candidate is newer
bool web_util_version_newer(const char *candidate, const char *current);
