/* The HTTP server's reading of a request: methods, percent-encoding, query
 * strings, JSON bodies, and the rules that keep a path inside the GEMDRIVE
 * folder and its names 8.3.
 * UNITS: rp/src/http_server.c
 */
#include "http_server.c"

#include "unit.h"

static const char *decoded(const char *src, size_t cap, bool *ok) {
  static char out[64];
  memset(out, '#', sizeof(out));
  *ok = url_decode(src, out, cap);
  return out;
}

static void test_url_decode(void) {
  bool ok;
  CHECK_STR(decoded("abc", 64, &ok), "abc");
  CHECK(ok);
  CHECK_STR(decoded("a%20b%2Fc", 64, &ok), "a b/c");
  CHECK_STR(decoded("%41%6a%6A", 64, &ok), "Ajj");
  CHECK_STR(decoded("", 64, &ok), "");
  CHECK(ok);
  /* A '%' needs two hex digits, and never makes a NUL. */
  (void)decoded("%", 64, &ok);
  CHECK(!ok);
  (void)decoded("%4", 64, &ok);
  CHECK(!ok);
  (void)decoded("%zz", 64, &ok);
  CHECK(!ok);
  (void)decoded("a%00b", 64, &ok);
  CHECK(!ok);
  /* The result and its NUL have to fit. */
  CHECK_STR(decoded("abcd", 5, &ok), "abcd");
  CHECK(ok);
  (void)decoded("abcd", 4, &ok);
  CHECK(!ok);
}

static void test_query(void) {
  char out[32];
  CHECK(query_get("path=%2FA%20B&x=1", "path", out, sizeof(out)));
  CHECK_STR(out, "/A B");
  CHECK(query_get("path=%2FA&x=1", "x", out, sizeof(out)));
  CHECK_STR(out, "1");
  CHECK(query_get("a=&b=2", "a", out, sizeof(out)));
  CHECK_STR(out, "");
  CHECK(!query_get("path=1", "pat", out, sizeof(out)));
  CHECK(!query_get("xpath=1", "path", out, sizeof(out)));
  CHECK(!query_get("force", "force", out, sizeof(out))); /* no value */
  CHECK(!query_get("", "a", out, sizeof(out)));
  CHECK(!query_get("a=%zz", "a", out, sizeof(out)));
  CHECK(!query_get("a=0123456789", "a", out, 8)); /* does not fit */

  /* A flag is there with or without a value, and only by its whole name. */
  CHECK(query_has("force", "force"));
  CHECK(query_has("force=1", "force"));
  CHECK(query_has("a=1&force", "force"));
  CHECK(query_has("a=1&force&b=2", "force"));
  CHECK(query_has("a=1&force=0&b=2", "force"));
  CHECK(!query_has("forced=1", "force"));
  CHECK(!query_has("enforce", "force"));
  CHECK(!query_has("a=force", "force"));
  CHECK(!query_has("", "force"));
}

static const char *normalized(const char *rel, norm_status_t *status) {
  static char out[HTTP_PATH_BUF_BYTES];
  *status = normalize_rel(rel, out, sizeof(out));
  return out;
}

static void test_paths(void) {
  norm_status_t s;
  CHECK_STR(normalized(NULL, &s), "/");
  CHECK_INT(s, NORM_OK);
  CHECK_STR(normalized("", &s), "/");
  CHECK_STR(normalized("/", &s), "/");
  CHECK_STR(normalized("a/b.txt", &s), "/A/B.TXT");
  CHECK_STR(normalized("/a/b", &s), "/A/B");
  CHECK_STR(normalized("\\a\\b", &s), "/A/B");
  CHECK_STR(normalized("/a//b/", &s), "/A/B");
  CHECK_STR(normalized("./a/.", &s), "/A");
  CHECK_INT(s, NORM_OK);
  CHECK_STR(normalized("a/..b", &s), "/A/..B"); /* a name, not "up" */
  CHECK_INT(s, NORM_OK);
  /* ".." anywhere is refused: no request leaves the GEMDRIVE folder. */
  (void)normalized("..", &s);
  CHECK_INT(s, NORM_BAD_PATH);
  (void)normalized("a/../b", &s);
  CHECK_INT(s, NORM_BAD_PATH);
  (void)normalized("a\\..\\..\\b", &s);
  CHECK_INT(s, NORM_BAD_PATH);
  (void)normalized("/a/b/..", &s);
  CHECK_INT(s, NORM_BAD_PATH);
  /* Control and 8-bit characters. */
  (void)normalized("a\tb", &s);
  CHECK_INT(s, NORM_BAD_PATH);
  (void)normalized("a\x80", &s);
  CHECK_INT(s, NORM_BAD_PATH);
  char out[9]; /* "/ABC/DEF" and its NUL */
  CHECK_INT(normalize_rel("abc/def", out, sizeof(out)), NORM_OK);
  CHECK_STR(out, "/ABC/DEF");
  CHECK_INT(normalize_rel("abc/defg", out, sizeof(out)), NORM_TOO_LONG);
  CHECK_INT(normalize_rel("a", out, 1), NORM_TOO_LONG);

  char jail[HTTP_PATH_BUF_BYTES];
  CHECK_INT(resolve_jail("", jail, sizeof(jail)), NORM_OK);
  CHECK_STR(jail, "/devops");
  CHECK_INT(resolve_jail("sub/file.txt", jail, sizeof(jail)), NORM_OK);
  CHECK_STR(jail, "/devops/SUB/FILE.TXT");
  CHECK_INT(resolve_jail("../etc", jail, sizeof(jail)), NORM_BAD_PATH);
  CHECK_INT(resolve_jail("sub/file.txt", jail, 12), NORM_TOO_LONG);
  CHECK_INT(resolve_jail("", jail, 7), NORM_TOO_LONG);

  /* What can be created has to be a name TOS can read back. */
  CHECK_INT(validate_8_3_last("/A/GOOD.TXT"), NORM_OK);
  CHECK_INT(validate_8_3_last("/A/EIGHTCHR.EXT"), NORM_OK);
  CHECK_INT(validate_8_3_last("/NOEXT"), NORM_OK);
  CHECK_INT(validate_8_3_last("NOSLASH.TXT"), NORM_OK);
  CHECK_INT(validate_8_3_last("/A/NINECHARS.TXT"), NORM_TOO_LONG);
  CHECK_INT(validate_8_3_last("/A/FILE.TEXT"), NORM_TOO_LONG);
  CHECK_INT(validate_8_3_last("/A/"), NORM_BAD_PATH);
  CHECK_INT(validate_8_3_last("/A/A.B.C"), NORM_BAD_PATH);
  CHECK_INT(validate_8_3_last("/A/.HIDDEN"), NORM_BAD_PATH);
  CHECK_INT(validate_8_3_last("/A/DOT."), NORM_BAD_PATH);
  CHECK_INT(validate_8_3_last("/A/ LEAD"), NORM_BAD_PATH);
  CHECK_INT(validate_8_3_last("/A/TRAIL "), NORM_BAD_PATH);
  static const char banned[] = "\"*:<>?\\|+,;=[]";
  for (const char *b = banned; *b; b++) {
    char name[16];
    snprintf(name, sizeof(name), "/A/X%cY.TXT", *b);
    CHECK_INT(validate_8_3_last(name), NORM_BAD_PATH);
  }
  CHECK_INT(validate_8_3_last("/A/X\x01Y"), NORM_BAD_PATH);
  CHECK_INT(validate_8_3_last("/A/X\xE9Y"), NORM_BAD_PATH);
}

static json_status_t json(const char *body, const char *key, char *out,
                          size_t cap) {
  return json_extract_string(body, strlen(body), key, out, cap);
}

static void test_json(void) {
  char out[32];
  CHECK_INT(json("{\"path\":\"/A\"}", "path", out, sizeof(out)), JSON_OK);
  CHECK_STR(out, "/A");
  CHECK_INT(json(" {\r\n \"path\" : \"/A\" \n} ", "path", out, sizeof(out)), JSON_OK);
  CHECK_STR(out, "/A");
  CHECK_INT(json("{\"a\":\"1\",\"path\":\"x\"}", "path", out, sizeof(out)), JSON_OK);
  CHECK_STR(out, "x");
  /* Values that are not strings are stepped over, nested ones included. */
  CHECK_INT(json("{\"a\":1,\"b\":true,\"path\":\"x\"}", "path", out, sizeof(out)), JSON_OK);
  CHECK_INT(json("{\"a\":{\"b\":[1,{\"c\":2}]},\"path\":\"y\"}", "path", out, sizeof(out)),
            JSON_OK);
  CHECK_STR(out, "y");
  CHECK_INT(json("{\"path\":\"a\\\"b\\\\c\\/d\\n\\t\\r\"}", "path", out, sizeof(out)),
            JSON_OK);
  CHECK_STR(out, "a\"b\\c/d\n\t\r");
  CHECK_INT(json("{\"path\":\"\"}", "path", out, sizeof(out)), JSON_OK);
  CHECK_STR(out, "");
  /* A key is its whole name. */
  CHECK_INT(json("{\"paths\":\"x\"}", "path", out, sizeof(out)), JSON_KEY_MISSING);
  CHECK_INT(json("{\"pat\":\"x\"}", "path", out, sizeof(out)), JSON_KEY_MISSING);
  CHECK_INT(json("{}", "path", out, sizeof(out)), JSON_KEY_MISSING);
  CHECK_INT(json("{\"path\":5}", "path", out, sizeof(out)), JSON_KEY_MISSING);
  CHECK_INT(json("", "path", out, sizeof(out)), JSON_BAD);
  CHECK_INT(json("[\"path\"]", "path", out, sizeof(out)), JSON_BAD);
  CHECK_INT(json("{\"path\":\"x\"", "path", out, sizeof(out)), JSON_OK); /* found before the end */
  CHECK_INT(json("{\"path\":\"x", "path", out, sizeof(out)), JSON_BAD);
  CHECK_INT(json("{\"path\" \"x\"}", "path", out, sizeof(out)), JSON_BAD);
  CHECK_INT(json("{path:\"x\"}", "path", out, sizeof(out)), JSON_BAD);
  CHECK_INT(json("{\"path\":\"\\u0041\"}", "path", out, sizeof(out)), JSON_BAD);
  CHECK_INT(json("{\"a\":\"1\" \"path\":\"x\"}", "path", out, sizeof(out)), JSON_BAD);
  CHECK_INT(json("{\"path\":\"0123456789\"}", "path", out, 8), JSON_BAD); /* does not fit */
  /* Only body_len bytes are read. */
  CHECK_INT(json_extract_string("{\"path\":\"x\"}", 5, "path", out, sizeof(out)), JSON_BAD);
}

static void test_small(void) {
  CHECK_INT(parse_method("GET", 3), HM_GET);
  CHECK_INT(parse_method("HEAD", 4), HM_HEAD);
  CHECK_INT(parse_method("POST", 4), HM_POST);
  CHECK_INT(parse_method("PUT", 3), HM_PUT);
  CHECK_INT(parse_method("DELETE", 6), HM_DELETE);
  CHECK_INT(parse_method("get", 3), HM_UNKNOWN);
  CHECK_INT(parse_method("GETS", 4), HM_UNKNOWN);
  CHECK_INT(parse_method("PATCH", 5), HM_UNKNOWN);

  CHECK_INT(strncasecmp_n("Content-Length", "content-length", 14), 0);
  CHECK_INT(strncasecmp_n("Content-Length: 5", "content-length", 14), 0);
  CHECK(strncasecmp_n("Content-Type", "content-length", 14) != 0);
  CHECK(strncasecmp_n("Content", "content-length", 14) != 0);

  char when[24];
  const WORD date = (WORD)(((2026 - 1980) << 9) | (12 << 5) | 10);
  const WORD time = (WORD)((13 << 11) | (45 << 5) | 15);
  CHECK(fat_to_iso8601(date, time, when, sizeof(when)));
  CHECK_STR(when, "2026-12-10T13:45:30");
  CHECK(!fat_to_iso8601(0, time, when, sizeof(when))); /* no date kept */
  CHECK(!fat_to_iso8601(date, time, when, 19));        /* does not fit */
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  test_url_decode();
  test_query();
  test_paths();
  test_json();
  test_small();
  return UNIT_RESULT();
}
