// Host tests for components/web_server/web_util. Run with host_test/run.sh.
#include <stdio.h>

#include "web_util.h"

static int s_failures;

#define CHECK(cond) do { \
    if (!(cond)) { \
        printf("%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
        s_failures++; \
    } \
} while (0)

static void test_version_newer(void)
{
    CHECK(web_util_version_newer("v1.3.0", "1.2.0"));
    CHECK(web_util_version_newer("1.2.1", "1.2.0"));
    CHECK(web_util_version_newer("v2.0.0", "1.9.9"));
    CHECK(web_util_version_newer("v1.10.0", "1.9.0"));

    CHECK(!web_util_version_newer("v1.2.0", "1.2.0"));
    CHECK(!web_util_version_newer("v1.1.9", "1.2.0"));
    CHECK(!web_util_version_newer("v0.9.0", "1.0.0"));

    // Anything that is not a plain version is never offered: the tag goes into
    // a download URL
    CHECK(!web_util_version_newer("", "1.2.0"));
    CHECK(!web_util_version_newer("v1.3", "1.2.0"));
    CHECK(!web_util_version_newer("v1.3.0-rc1", "1.2.0"));
    CHECK(!web_util_version_newer("v1.3.0/../x", "1.2.0"));
    CHECK(!web_util_version_newer("v1.3.0.1", "1.2.0"));
    CHECK(!web_util_version_newer("v9999999.0.0", "1.2.0"));
    CHECK(!web_util_version_newer("v1.3.0", "v1.0.0-6-g652fa5d-dirty"));
}

int main(void)
{
    test_version_newer();

    if (s_failures) {
        printf("%d check(s) failed\n", s_failures);
        return 1;
    }
    return 0;
}
