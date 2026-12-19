/* Host tests for app/engine/overlay_dynamic.c: the dynamic text index of an
 * overlay_text action and the settext request.
 *
 *   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -Iapp/engine \
 *      -o /tmp/overlay_dynamic_test tools/overlay_dynamic_test.c \
 *      app/engine/overlay_dynamic.c app/cJSON.c -lm
 */
#include <stdio.h>
#include <string.h>

#include "overlay_dynamic.h"

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int index_of(const char* json) {
    cJSON* c = cJSON_Parse(json);
    int n = Overlay_Dynamic_Index(c);
    cJSON_Delete(c);
    return n;
}

static void test_index(void) {
    CHECK(index_of("{}") == 0, "no field means off");
    CHECK(index_of("{\"text\":\"x\"}") == 0, "old rules stay off");
    CHECK(index_of("{\"dynamic_index\":1}") == 1, "1");
    CHECK(index_of("{\"dynamic_index\":16}") == 16, "16");
    CHECK(index_of("{\"dynamic_index\":\"5\"}") == 5, "string 5");
    CHECK(index_of("{\"dynamic_index\":0}") == 0, "0 is off");
    CHECK(index_of("{\"dynamic_index\":17}") == 0, "17 is out of range");
    CHECK(index_of("{\"dynamic_index\":-1}") == 0, "negative");
    CHECK(index_of("{\"dynamic_index\":\"\"}") == 0, "empty string");
    CHECK(index_of("{\"dynamic_index\":true}") == 0, "boolean");
    CHECK(index_of("{\"dynamic_index\":null}") == 0, "null");
}

static void test_query(void) {
    char q[256];
    int n = Overlay_Settext_Query(q, sizeof(q), 3, 2, "Temp 25.3 C");
    CHECK(strcmp(q, "dynamicoverlay.cgi?action=settext&text_index=3&camera=2&text=Temp%2025.3%20C") == 0, "got %s", q);
    CHECK(n == (int)strlen(q), "length %d", n);

    Overlay_Settext_Query(q, sizeof(q), 1, 1, "a&b=c+d#e%f\xc3\xa9");
    CHECK(strcmp(q, "dynamicoverlay.cgi?action=settext&text_index=1&camera=1&text=a%26b%3Dc%2Bd%23e%25f%C3%A9") == 0, "got %s", q);

    Overlay_Settext_Query(q, sizeof(q), 1, 1, "");
    CHECK(strcmp(q, "dynamicoverlay.cgi?action=settext&text_index=1&camera=1&text=") == 0, "empty text: %s", q);

    /* a fit that is exact, and one byte short */
    int need = Overlay_Settext_Query(q, sizeof(q), 1, 1, "ab c");
    char small[256];
    CHECK(Overlay_Settext_Query(small, (size_t)need + 1, 1, 1, "ab c") == need, "exact fit");
    CHECK(Overlay_Settext_Query(small, (size_t)need, 1, 1, "ab c") == -1, "one byte short");
    CHECK(Overlay_Settext_Query(small, 10, 1, 1, "x") == -1, "prefix does not fit");
}

int main(void) {
    test_index();
    test_query();
    if (failures) { printf("%d failure(s)\n", failures); return 1; }
    printf("overlay_dynamic_test: all passed\n");
    return 0;
}
