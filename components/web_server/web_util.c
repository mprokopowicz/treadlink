#include "web_util.h"
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <ctype.h>

void web_util_json_escape(char *dst, size_t dst_sz, const char *src)
{
    if (dst_sz == 0) return;
    size_t j = 0;
    for (size_t i = 0; src[i]; i++) {
        unsigned char c = (unsigned char)src[i];
        char esc[7];
        if (c == '"' || c == '\\') snprintf(esc, sizeof(esc), "\\%c", c);
        else if (c < 0x20)         snprintf(esc, sizeof(esc), "\\u%04x", c);
        else                       { esc[0] = (char)c; esc[1] = '\0'; }

        size_t n = strlen(esc);
        if (j + n >= dst_sz) break;
        memcpy(dst + j, esc, n);
        j += n;
    }
    dst[j] = '\0';
}

bool web_util_json_depth_ok(const char *json, int max_depth)
{
    int depth = 0;
    bool in_string = false;
    for (const char *p = json; *p; p++) {
        if (in_string) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') in_string = false;
        } else if (*p == '"') {
            in_string = true;
        } else if (*p == '[' || *p == '{') {
            if (++depth > max_depth) return false;
        } else if (*p == ']' || *p == '}') {
            depth--;
        }
    }
    return true;
}

static bool is_ipv4(const char *s)
{
    for (int part = 0; part < 4; part++) {
        int value = 0, digits = 0;
        while (isdigit((unsigned char)*s) && digits < 3) {
            value = value * 10 + (*s++ - '0');
            digits++;
        }
        if (digits == 0 || value > 255) return false;
        if (part < 3 && *s++ != '.') return false;
    }
    return *s == '\0';
}

static bool is_local_name(const char *s)
{
    // Our DHCP hostname (or the IDF default), bare or under a home router domain
    static const char *const names[] = { "treadlink", "espressif" };
    static const char *const domains[] = {
        "", ".local", ".lan", ".home", ".localdomain", ".home.arpa", ".internal",
        ".fritz.box", ".attlocal.net", ".mynetworksettings.com",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        size_t n = strlen(names[i]);
        if (strncasecmp(s, names[i], n) != 0) continue;
        for (size_t d = 0; d < sizeof(domains) / sizeof(domains[0]); d++) {
            if (strcasecmp(s + n, domains[d]) == 0) return true;
        }
    }
    return false;
}

bool web_util_host_allowed(const char *host)
{
    char name[64];
    size_t len = strcspn(host, ":");
    if (len == 0 || len >= sizeof(name)) return false;
    memcpy(name, host, len);
    name[len] = '\0';

    if (host[len] == ':') {
        const char *port = host + len + 1;
        if (*port == '\0' || port[strspn(port, "0123456789")] != '\0') return false;
    }
    return is_ipv4(name) || is_local_name(name);
}

bool web_util_origin_matches(const char *origin, const char *host)
{
    return strncasecmp(origin, "http://", 7) == 0 && strcasecmp(origin + 7, host) == 0;
}

static bool is_type(const char *content_type, const char *expected)
{
    size_t n = strlen(expected);
    if (strncasecmp(content_type, expected, n) != 0) return false;
    char next = content_type[n];
    return next == '\0' || next == ';' || next == ' ' || next == '\t';
}

bool web_util_is_json_type(const char *content_type)
{
    return is_type(content_type, "application/json");
}

bool web_util_is_binary_type(const char *content_type)
{
    return is_type(content_type, "application/octet-stream");
}

static bool parse_version(const char *s, unsigned long v[3])
{
    if (*s == 'v') s++;
    for (int part = 0; part < 3; part++) {
        int digits = 0;
        v[part] = 0;
        while (isdigit((unsigned char)*s) && digits < 6) {
            v[part] = v[part] * 10 + (unsigned long)(*s++ - '0');
            digits++;
        }
        if (digits == 0) return false;
        if (part < 2 && *s++ != '.') return false;
    }
    return *s == '\0';
}

bool web_util_version_newer(const char *candidate, const char *current)
{
    unsigned long a[3], b[3];
    if (!parse_version(candidate, a) || !parse_version(current, b)) return false;
    for (int part = 0; part < 3; part++) {
        if (a[part] != b[part]) return a[part] > b[part];
    }
    return false;
}
