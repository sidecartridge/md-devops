/* The HTTP API, a whole request at a time: what each endpoint answers, as
 * docs/api.md says it does. The server is given its requests as lwIP would
 * give them, and what it sends is collected where lwIP would send it; there
 * is no network in between (see "The network, faked").
 * UNITS: rp/src/http_server.c
 */
#include "chandler.h"
#include "emul.h"
#include "ff.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "runner.h"
#include "select.h"

/* --- The network, faked ---------------------------------------------------
 * The server's side of lwIP is a handful of calls. These take their place:
 * what the server writes is appended to `sent`, and fills the connection's
 * send buffer until the client "acknowledges" it (ack_all), as a real one
 * does, so the server's sending in pieces is exercised too. The client in
 * turn sends no more than the server's window has room for, and the server has
 * to have given all of it back before it closes. */
static err_t unit_tcp_write(struct tcp_pcb *pcb, const void *data, u16_t len,
                            u8_t flags);
static err_t unit_tcp_output(struct tcp_pcb *pcb);
static err_t unit_tcp_close(struct tcp_pcb *pcb);
static void unit_tcp_abort(struct tcp_pcb *pcb);
static void unit_tcp_recved(struct tcp_pcb *pcb, u16_t len);
static u8_t unit_pbuf_free(struct pbuf *p);
#define tcp_write unit_tcp_write
#define tcp_output unit_tcp_output
#define tcp_close unit_tcp_close
#define tcp_abort unit_tcp_abort
#define tcp_recved unit_tcp_recved
#define pbuf_free unit_pbuf_free

/* The card's room, faked the same way: once cardRoom bytes have been written
 * the card is full, which FatFs reports as FR_OK with fewer bytes written. */
static FRESULT unit_f_write(FIL *file, const void *data, UINT size, UINT *written);
#define f_write unit_f_write
/* And its faults: calls that fail with a disk error. A file whose f_close
 * failed stays open, and locked, as FatFs leaves it. */
static FRESULT unit_f_close(FIL *file);
static FRESULT unit_f_unlink(const TCHAR *path);
static FRESULT unit_f_rename(const TCHAR *from, const TCHAR *to);
#define f_close unit_f_close
#define f_unlink unit_f_unlink
#define f_rename unit_f_rename

/* Whether the Runner is there, for the checks its loads make first. */
static bool runnerThere;
static bool unit_isRunnerActive(void) { return runnerThere || emul_isRunnerActive(); }
static uint8_t unit_hookVector(void) {
  return runnerThere ? RUNNER_HOOK_VECTOR_VBL : emul_getRunnerAdvHookVector();
}
#define emul_isRunnerActive unit_isRunnerActive
#define emul_getRunnerAdvHookVector unit_hookVector

/* What the server does for the ST and for SELECT while it is busy, counted. */
static unsigned stServed, selectPolled;
static size_t writtenUnserved, mostUnserved; /* bytes written between two turns */
static void unit_chandler_loop(void) {
  stServed++;
  writtenUnserved = 0;
  chandler_loop();
}
static void unit_select_checkPushReset(void) {
  selectPolled++;
  select_checkPushReset();
}
#define chandler_loop unit_chandler_loop
#define select_checkPushReset unit_select_checkPushReset

#include "http_server.c"

#undef chandler_loop
#undef select_checkPushReset
#undef f_write
#undef f_close
#undef f_unlink
#undef f_rename

#include "unit.h"

#define SEND_BUFFER 2048u /* small, so that large answers go out in pieces */

static struct tcp_pcb pcb;
static char sent[70000];
static size_t sentLen;
static size_t unacked;
static bool closed;
static size_t owed;             /* arrived, room not given back yet */
static bool receiving;          /* inside the server's receive callback */
static unsigned roomInCallback; /* given back there, for an upload's data */

static err_t unit_tcp_write(struct tcp_pcb *p, const void *data, u16_t len,
                            u8_t flags) {
  (void)flags;
  if (len > p->snd_buf) return ERR_MEM;
  if (sentLen + len < sizeof(sent)) {
    memcpy(sent + sentLen, data, len);
    sentLen += len;
    sent[sentLen] = '\0';
  }
  p->snd_buf = (tcpwnd_size_t)(p->snd_buf - len);
  unacked += len;
  return ERR_OK;
}
static err_t unit_tcp_output(struct tcp_pcb *p) {
  (void)p;
  return ERR_OK;
}
static err_t unit_tcp_close(struct tcp_pcb *p) {
  (void)p;
  CHECK_INT(owed, 0); /* lwIP would send a reset, and the answer can be lost */
  closed = true;
  return ERR_OK;
}
static void unit_tcp_abort(struct tcp_pcb *p) {
  (void)p;
  closed = true;
}
static void unit_tcp_recved(struct tcp_pcb *p, u16_t len) {
  const http_conn_t *c = p->callback_arg;
  if (receiving && c != NULL && c->state == HC_STREAM_UPLOAD) roomInCallback++;
  if (len > owed) CHECK_INT(len, owed);
  owed -= len;
}
static u8_t unit_pbuf_free(struct pbuf *p) {
  (void)p;
  return 1;
}

static uint64_t cardRoom = UINT64_MAX;
static int writeFails, closeFails, renameFails; /* how many calls will fail */
static FIL *keptOpen;
static FRESULT unit_f_close(FIL *file) {
  if (closeFails > 0) {
    closeFails--;
    keptOpen = file;
    return FR_DISK_ERR;
  }
  if (keptOpen == file) keptOpen = NULL;
  return f_close(file);
}
static FRESULT unit_f_unlink(const TCHAR *path) {
  return keptOpen != NULL ? FR_LOCKED : f_unlink(path);
}
static FRESULT unit_f_rename(const TCHAR *from, const TCHAR *to) {
  if (renameFails > 0) {
    renameFails--;
    return FR_DISK_ERR;
  }
  return f_rename(from, to);
}
static FRESULT unit_f_write(FIL *file, const void *data, UINT size, UINT *written) {
  if (writeFails > 0) {
    writeFails--;
    *written = 0;
    return FR_DISK_ERR;
  }
  if (size > cardRoom) size = (UINT)cardRoom;
  if (cardRoom != UINT64_MAX) cardRoom -= size;
  *written = 0;
  writtenUnserved += size;
  if (writtenUnserved > mostUnserved) mostUnserved = writtenUnserved;
  return size > 0 ? f_write(file, data, size, written) : FR_OK;
}

/* The client acknowledges all it was sent: room again, and the server's
 * "sent" callback, which is what moves a long answer on. */
static void ack_all(void) {
  const size_t n = unacked;
  unacked = 0;
  pcb.snd_buf = SEND_BUFFER;
  if (pcb.callback_arg != NULL) (void)srv_sent_cb(pcb.callback_arg, &pcb, (u16_t)n);
}

/* --- A client -------------------------------------------------------------- */

static void connect_(void) {
  memset(&pcb, 0, sizeof(pcb));
  pcb.snd_buf = SEND_BUFFER;
  sentLen = 0;
  sent[0] = '\0';
  unacked = 0;
  owed = 0;
  closed = false;
  if (srv_accept_cb(NULL, &pcb, ERR_OK) != ERR_OK) {
    fprintf(stderr, "the server did not accept the connection\n");
    exit(2);
  }
}

/* Bytes arriving on the connection, as one segment. With no room for them the
 * client waits for the main loop to give some back. */
static void arrive(const void *data, size_t size) {
  if (owed + size > TCP_WND) http_server_resumeUploads();
  if (owed + size > TCP_WND) CHECK_INT(owed, 0); /* the upload would stand still */
  owed += size;
  struct pbuf seg;
  memset(&seg, 0, sizeof(seg));
  seg.payload = (void *)data;
  seg.len = (u16_t)size;
  seg.tot_len = (u16_t)size;
  seg.ref = 1;
  receiving = true;
  if (pcb.callback_arg != NULL) (void)srv_recv_cb(pcb.callback_arg, &pcb, &seg, ERR_OK);
  receiving = false;
}

/* Until the server has closed: acknowledge, and let its main-loop work run. */
static void finish(void) {
  for (int turn = 0; turn < 2000 && !closed; turn++) {
    if (unacked > 0) {
      ack_all();
    } else {
      http_server_driveStreams();
      if (pcb.callback_arg != NULL) (void)srv_poll_cb(pcb.callback_arg, &pcb);
    }
  }
}

/* One request: its head (request line and headers, without the blank line)
 * and its body. The whole answer is left in `sent`. */
static void request_body(const char *head, const void *body, size_t size) {
  char text[1024];
  const int n = snprintf(text, sizeof(text), "%s\r\n\r\n", head);
  connect_();
  arrive(text, (size_t)n);
  if (size > 0 && !closed) arrive(body, size);
  finish();
}

static void request(const char *head) { request_body(head, NULL, 0); }

/* "GET /path" and the rest that every request needs. */
static void simple(const char *method, const char *target) {
  char head[512];
  snprintf(head, sizeof(head), "%s %s HTTP/1.1\r\nHost: sidecart.local", method, target);
  request(head);
}

static void with_body(const char *method, const char *target, const char *type,
                      const void *body, size_t size) {
  char head[512];
  snprintf(head, sizeof(head),
           "%s %s HTTP/1.1\r\nHost: sidecart.local\r\n%s%s%sContent-Length: %u", method,
           target, type ? "Content-Type: " : "", type ? type : "", type ? "\r\n" : "",
           (unsigned)size);
  request_body(head, body, size);
}

static void json_post(const char *target, const char *json) {
  with_body("POST", target, "application/json", json, strlen(json));
}

/* --- The answer ------------------------------------------------------------ */

static int status(void) {
  return (strncmp(sent, "HTTP/1.1 ", 9) == 0) ? atoi(sent + 9) : -1;
}

static const char *body(void) {
  const char *p = strstr(sent, "\r\n\r\n");
  return p ? p + 4 : "";
}

static size_t body_size(void) { return sentLen - (size_t)(body() - sent); }

/* A header's value, or "" when it is not there. */
static const char *header(const char *name) {
  static char value[128];
  char find[64];
  snprintf(find, sizeof(find), "\r\n%s: ", name);
  const char *end = strstr(sent, "\r\n\r\n");
  const char *p = strstr(sent, find);
  value[0] = '\0';
  if (p != NULL && end != NULL && p < end) {
    p += strlen(find);
    size_t n = strcspn(p, "\r");
    if (n >= sizeof(value)) n = sizeof(value) - 1;
    memcpy(value, p, n);
    value[n] = '\0';
  }
  return value;
}

/* The body of a chunked answer, its chunks joined; whether it ended with the
 * closing chunk is left in chunkedDone. */
static bool chunkedDone;
static const char *chunked_body(void) {
  static char joined[70000];
  size_t out = 0;
  const char *p = body();
  chunkedDone = false;
  for (;;) {
    char *end;
    const unsigned long n = strtoul(p, &end, 16);
    if (end == p || strncmp(end, "\r\n", 2) != 0) break;
    if (n == 0) {
      chunkedDone = true;
      break;
    }
    p = end + 2;
    if (out + n >= sizeof(joined)) break;
    memcpy(joined + out, p, n);
    out += n;
    p += n + 2;
  }
  joined[out] = '\0';
  return joined;
}

static bool has(const char *text, const char *part) { return strstr(text, part) != NULL; }

/* The error an endpoint answers: "404 not_found". */
static const char *error(void) {
  static char text[80];
  char code[48] = "";
  const char *p = strstr(body(), "\"code\":\"");
  if (p != NULL) {
    p += 8;
    size_t n = strcspn(p, "\"");
    if (n >= sizeof(code)) n = sizeof(code) - 1;
    memcpy(code, p, n);
    code[n] = '\0';
  }
  snprintf(text, sizeof(text), "%d %s", status(), code);
  return text;
}

static const char *card_text(const char *sdPath) {
  static char text[64];
  FIL f;
  UINT n = 0;
  if (f_open(&f, sdPath, FA_READ) == FR_OK) {
    f_read(&f, text, sizeof(text) - 1, &n);
    f_close(&f);
  }
  text[n] = '\0';
  return text;
}

static bool on_card(const char *sdPath) { return f_stat(sdPath, NULL) == FR_OK; }

/* No connection is left held, and nothing on the card left open. */
static int connections(void) {
  int used = 0;
  for (int i = 0; i < HTTP_SERVER_MAX_CONNECTIONS; i++) used += g_conns[i].state != HC_FREE;
  return used;
}

/* --- The endpoints --------------------------------------------------------- */

/* Before a card is mounted: everything that needs it says so, the same way,
 * and asks to be tried again; the rest answers. */
static void test_no_card(void) {
  static const char *const needCard[][2] = {
      {"GET", "/api/v1/gemdrive/volume"},
      {"GET", "/api/v1/gemdrive/files?path=/"},
      {"GET", "/api/v1/gemdrive/files/HELLO.TXT"},
      {"HEAD", "/api/v1/gemdrive/files/HELLO.TXT"},
      {"DELETE", "/api/v1/gemdrive/files/HELLO.TXT"},
      {"POST", "/api/v1/gemdrive/folders/MADE"},
      {"DELETE", "/api/v1/gemdrive/folders/SUB"},
      {"POST", "/api/v1/runner/run"},
      {"POST", "/api/v1/runner/load"},
  };
  for (size_t i = 0; i < sizeof(needCard) / sizeof(needCard[0]); i++) {
    simple(needCard[i][0], needCard[i][1]);
    CHECK_INT(status(), 503);
    CHECK_STR(header("Retry-After"), "1");
    if (strcmp(needCard[i][0], "HEAD") != 0) CHECK_STR(error(), "503 no_sd_card");
  }
  /* An upload is refused before its body is taken, and nothing is written. */
  with_body("PUT", "/api/v1/gemdrive/files/NOCARD.TXT", NULL, "x", 1);
  CHECK_STR(error(), "503 no_sd_card");
  json_post("/api/v1/gemdrive/files/HELLO.TXT/rename", "{\"to\":\"/X.TXT\"}");
  CHECK_STR(error(), "503 no_sd_card");
  CHECK(!on_card("/devops/NOCARD.TXT"));
  CHECK(on_card("/devops/HELLO.TXT"));

  simple("GET", "/api/v1/ping");
  CHECK_INT(status(), 200);
  simple("GET", "/api/v1/system/health");
  CHECK_INT(status(), 200);
  simple("GET", "/api/v1/rom4");
  CHECK_INT(status(), 200);
  CHECK_INT(connections(), 0);
}

static void test_basics(void) {
  simple("GET", "/api/v1/ping");
  CHECK_INT(status(), 200);
  CHECK(has(body(), "\"ok\":true"));
  CHECK(has(body(), "\"version\":"));
  CHECK_STR(header("Content-Type"), "application/json");
  CHECK_STR(header("Connection"), "close");
  CHECK_INT(atoi(header("Content-Length")), body_size());
  const int length = atoi(header("Content-Length"));

  /* HEAD: the same headers, and no body. */
  simple("HEAD", "/api/v1/ping");
  CHECK_INT(status(), 200);
  CHECK_INT(atoi(header("Content-Length")), length);
  CHECK_INT(body_size(), 0);

  simple("GET", "/api/v1/nothing");
  CHECK_STR(error(), "404 not_found");
  simple("GET", "/");
  CHECK_STR(error(), "404 not_found");
  /* A method the route does not take: 405, and which it does. */
  simple("DELETE", "/api/v1/ping");
  CHECK_STR(error(), "405 method_not_allowed");
  CHECK_STR(header("Allow"), "GET, HEAD");
  simple("POST", "/api/v1/gemdrive/files/HELLO.TXT");
  CHECK_INT(status(), 405);
  CHECK_STR(header("Allow"), "GET, HEAD, DELETE");
  simple("GET", "/api/v1/gemdrive/folders/SUB");
  CHECK_INT(status(), 405);
  CHECK_STR(header("Allow"), "POST, DELETE");

  request("GET /api/v1/ping HTTP/1.0\r\nHost: x");
  CHECK_STR(error(), "400 bad_request");
  request("GET /api/v1/ping");
  CHECK_STR(error(), "400 bad_request");
  request("BREW /api/v1/ping HTTP/1.1\r\nHost: x");
  CHECK(status() == 405 || status() == 400);

  /* A path or a query longer than the server keeps: refused, not cut. */
  char longTarget[400] = "/api/v1/gemdrive/files/";
  memset(longTarget + strlen(longTarget), 'A', 200);
  simple("GET", longTarget);
  CHECK_STR(error(), "414 uri_too_long");
  snprintf(longTarget, sizeof(longTarget), "/api/v1/gemdrive/files?path=");
  memset(longTarget + strlen(longTarget), 'A', 200);
  simple("GET", longTarget);
  CHECK_STR(error(), "414 uri_too_long");
  CHECK_INT(connections(), 0);
}

static void test_listing(void) {
  simple("GET", "/api/v1/gemdrive/files?path=/");
  CHECK_INT(status(), 200);
  CHECK_STR(header("Transfer-Encoding"), "chunked");
  const char *list = chunked_body();
  CHECK(chunkedDone);
  CHECK(has(list, "\"ok\":true"));
  CHECK(has(list, "\"name\":\"HELLO.TXT\""));
  CHECK(has(list, "\"size\":5"));
  CHECK(has(list, "\"name\":\"SUB\""));
  CHECK(has(list, "\"is_dir\":true"));
  CHECK(has(list, "\"truncated\":false"));
  /* The root, said three ways. */
  simple("GET", "/api/v1/gemdrive/files");
  CHECK(has(chunked_body(), "\"name\":\"HELLO.TXT\""));
  simple("GET", "/api/v1/gemdrive/files?path=");
  CHECK(has(chunked_body(), "\"name\":\"HELLO.TXT\""));
  simple("GET", "/api/v1/gemdrive/files?path=/sub/");
  CHECK_INT(status(), 200);
  CHECK(has(chunked_body(), "\"name\":\"INSIDE.TXT\""));

  /* A folder with more entries than one send buffer holds arrives whole. */
  simple("GET", "/api/v1/gemdrive/files?path=/MANY");
  CHECK_INT(status(), 200);
  list = chunked_body();
  CHECK(chunkedDone);
  CHECK(has(list, "\"name\":\"F000.TXT\""));
  CHECK(has(list, "\"name\":\"F119.TXT\""));
  CHECK(strlen(list) > SEND_BUFFER * 2);

  /* HEAD of a listing: headers, no chunks. */
  simple("HEAD", "/api/v1/gemdrive/files?path=/");
  CHECK_INT(status(), 200);
  CHECK_INT(body_size(), 0);

  simple("GET", "/api/v1/gemdrive/files?path=/NOPE");
  CHECK_STR(error(), "404 not_found");
  simple("GET", "/api/v1/gemdrive/files?path=/HELLO.TXT");
  CHECK_STR(error(), "422 is_file");
  simple("GET", "/api/v1/gemdrive/files?path=/SUB/../..");
  CHECK_STR(error(), "400 bad_path");
  simple("GET", "/api/v1/gemdrive/files?path=%2E%2E");
  CHECK_STR(error(), "400 bad_path");
  simple("GET", "/api/v1/gemdrive/files?path=%zz");
  CHECK_INT(status(), 400);
  CHECK_INT(connections(), 0);
}

static void test_download(void) {
  simple("GET", "/api/v1/gemdrive/files/HELLO.TXT");
  CHECK_INT(status(), 200);
  CHECK_STR(header("Content-Type"), "application/octet-stream");
  CHECK_STR(header("Content-Length"), "5");
  CHECK_STR(header("Accept-Ranges"), "bytes");
  CHECK_STR(body(), "hello");
  simple("GET", "/api/v1/gemdrive/files/sub/inside.txt"); /* any case */
  CHECK_STR(body(), "inside");

  simple("HEAD", "/api/v1/gemdrive/files/HELLO.TXT");
  CHECK_INT(status(), 200);
  CHECK_STR(header("Content-Length"), "5");
  CHECK_INT(body_size(), 0);

  /* Larger than the send buffer: every byte, in order. */
  simple("GET", "/api/v1/gemdrive/files/DATA.BIN");
  CHECK_INT(status(), 200);
  CHECK_INT(body_size(), 20001);
  bool same = true;
  for (size_t i = 0; i < 20001 && same; i++) same = (uint8_t)body()[i] == (uint8_t)(i % 251);
  CHECK(same);

  /* Ranges: N-M, N- and the last N. */
  request("GET /api/v1/gemdrive/files/HELLO.TXT HTTP/1.1\r\nHost: x\r\nRange: bytes=1-3");
  CHECK_INT(status(), 206);
  CHECK_STR(header("Content-Range"), "bytes 1-3/5");
  CHECK_STR(body(), "ell");
  request("GET /api/v1/gemdrive/files/HELLO.TXT HTTP/1.1\r\nHost: x\r\nRange: bytes=3-");
  CHECK_INT(status(), 206);
  CHECK_STR(body(), "lo");
  request("GET /api/v1/gemdrive/files/HELLO.TXT HTTP/1.1\r\nHost: x\r\nRange: bytes=-2");
  CHECK_INT(status(), 206);
  CHECK_STR(body(), "lo");
  request("GET /api/v1/gemdrive/files/HELLO.TXT HTTP/1.1\r\nHost: x\r\nRange: bytes=9-");
  CHECK_STR(error(), "416 range_invalid");
  CHECK_STR(header("Content-Range"), "bytes */5");
  request("GET /api/v1/gemdrive/files/HELLO.TXT HTTP/1.1\r\nHost: x\r\nRange: bytes=0-1,3-4");
  CHECK_INT(status(), 416);

  simple("GET", "/api/v1/gemdrive/files/NOPE.TXT");
  CHECK_STR(error(), "404 not_found");
  simple("GET", "/api/v1/gemdrive/files/SUB");
  CHECK_STR(error(), "404 is_directory");
  simple("GET", "/api/v1/gemdrive/files/SUB/../HELLO.TXT");
  CHECK_STR(error(), "400 bad_path");
  simple("GET", "/api/v1/gemdrive/files/..%2FHELLO.TXT");
  CHECK_INT(status(), 400);
  CHECK_INT(connections(), 0);
}

static void test_upload(void) {
  with_body("PUT", "/api/v1/gemdrive/files/NEW.TXT", NULL, "fresh", 5);
  CHECK_INT(status(), 201);
  CHECK_STR(header("Location"), "/api/v1/gemdrive/files/NEW.TXT");
  CHECK(has(body(), "\"path\":\"/NEW.TXT\""));
  CHECK(has(body(), "\"size\":5"));
  CHECK_STR(card_text("/devops/NEW.TXT"), "fresh");

  /* There already: refused unless asked to overwrite, and left as it was. */
  with_body("PUT", "/api/v1/gemdrive/files/NEW.TXT", NULL, "other", 5);
  CHECK_STR(error(), "409 conflict");
  CHECK_STR(card_text("/devops/NEW.TXT"), "fresh");
  with_body("PUT", "/api/v1/gemdrive/files/NEW.TXT?overwrite=0", NULL, "other", 5);
  CHECK_STR(error(), "409 conflict");
  with_body("PUT", "/api/v1/gemdrive/files/NEW.TXT?overwrite=1", NULL, "second!", 7);
  CHECK_INT(status(), 200);
  CHECK_STR(card_text("/devops/NEW.TXT"), "second!");
  CHECK(!on_card("/devops/UPLOAD~0.TMP"));
  with_body("PUT", "/api/v1/gemdrive/files/NEW.TXT?overwrite=2", NULL, "x", 1);
  CHECK_STR(error(), "400 bad_query");

  /* An empty file is a file. */
  with_body("PUT", "/api/v1/gemdrive/files/EMPTY.TXT", NULL, "", 0);
  CHECK_INT(status(), 201);
  CHECK(on_card("/devops/EMPTY.TXT"));
  CHECK_STR(card_text("/devops/EMPTY.TXT"), "");

  /* A body that arrives in pieces. */
  connect_();
  static const char head[] =
      "PUT /api/v1/gemdrive/files/PIECES.TXT HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n";
  arrive(head, sizeof(head) - 1);
  arrive("hello", 5);
  CHECK(!closed);
  arrive(" world", 6);
  finish();
  CHECK_INT(status(), 201);
  CHECK_STR(card_text("/devops/PIECES.TXT"), "hello world");

  /* A client that goes away half way leaves no file. */
  connect_();
  static const char cutHead[] =
      "PUT /api/v1/gemdrive/files/CUT.TXT HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n";
  arrive(cutHead, sizeof(cutHead) - 1);
  arrive("hello", 5);
  (void)srv_recv_cb(pcb.callback_arg, &pcb, NULL, ERR_OK); /* the connection closed */
  CHECK(!on_card("/devops/CUT.TXT"));
  CHECK_INT(connections(), 0);

  request("PUT /api/v1/gemdrive/files/NOLEN.TXT HTTP/1.1\r\nHost: x");
  CHECK_STR(error(), "411 length_required");
  with_body("PUT", "/api/v1/gemdrive/files/NOPE/A.TXT", NULL, "x", 1);
  CHECK_STR(error(), "404 not_found");
  with_body("PUT", "/api/v1/gemdrive/files/SUB", NULL, "x", 1);
  CHECK_STR(error(), "409 is_directory");
  with_body("PUT", "/api/v1/gemdrive/files/NINECHARS.TXT", NULL, "x", 1);
  CHECK_STR(error(), "400 name_too_long");
  with_body("PUT", "/api/v1/gemdrive/files/A*B.TXT", NULL, "x", 1);
  CHECK_STR(error(), "400 bad_path");
  CHECK(!on_card("/devops/NINECHAR.TXT"));
  CHECK_INT(connections(), 0);
}

/* A PUT of `size` bytes in segments, each byte told by its place in the file. */
static uint8_t big_byte(size_t at) { return (uint8_t)(at ^ (at >> 8) ^ (at >> 16)); }
static void put_big(const char *target, size_t size) {
  char head[256];
  static uint8_t piece[1460];
  const int n = snprintf(head, sizeof(head),
                         "PUT %s HTTP/1.1\r\nHost: x\r\nContent-Length: %lu\r\n\r\n",
                         target, (unsigned long)size);
  connect_();
  arrive(head, (size_t)n);
  for (size_t at = 0; at < size && sentLen == 0 && !closed;) {
    size_t take = size - at < sizeof(piece) ? size - at : sizeof(piece);
    for (size_t i = 0; i < take; i++) piece[i] = big_byte(at + i);
    arrive(piece, take);
    at += take;
  }
  finish();
}

/* One file may be larger than the ST's memory; what is loaded into that
 * memory may not. */
static void test_large_upload(void) {
  const size_t size = 4u * 1024u * 1024u + 1u;
  put_big("/api/v1/gemdrive/files/BIG.DAT", size);
  CHECK_INT(status(), 201);
  CHECK(has(body(), "\"size\":4194305"));
  FIL f;
  size_t at = 0, wrong = 0;
  if (f_open(&f, "/devops/BIG.DAT", FA_READ) == FR_OK) {
    static uint8_t back[4096];
    UINT got = 0;
    while (f_read(&f, back, sizeof(back), &got) == FR_OK && got > 0) {
      for (UINT i = 0; i < got; i++) wrong += back[i] != big_byte(at + i);
      at += got;
    }
    f_close(&f);
    f_unlink("/devops/BIG.DAT");
  }
  CHECK_INT(at, size);
  CHECK_INT(wrong, 0);

  /* The limit itself is taken; one byte more is not. */
  static const char most[] =
      "PUT /api/v1/gemdrive/files/MOST.DAT HTTP/1.1\r\nHost: x\r\nContent-Length: 67108864\r\n\r\n";
  connect_();
  arrive(most, sizeof(most) - 1);
  CHECK_INT(sentLen, 0);
  CHECK(!closed);
  if (!closed) (void)srv_recv_cb(pcb.callback_arg, &pcb, NULL, ERR_OK);
  CHECK(!on_card("/devops/MOST.DAT"));
  request("PUT /api/v1/gemdrive/files/HUGE.TXT HTTP/1.1\r\nHost: x\r\nContent-Length: 67108865");
  CHECK_STR(error(), "413 payload_too_large");
  CHECK(has(body(), "64 MB"));

  /* Without an address, a length that is taken goes on to that error. */
  runnerThere = true;
  request("POST /api/v1/runner/adv/load HTTP/1.1\r\nHost: x\r\nContent-Length: 4194304");
  CHECK_STR(error(), "400 bad_request");
  CHECK(has(body(), "address"));
  request("POST /api/v1/runner/adv/load HTTP/1.1\r\nHost: x\r\nContent-Length: 4194305");
  CHECK_STR(error(), "413 payload_too_large");
  CHECK(has(body(), "4 MB"));
  runnerThere = false;
  CHECK_INT(connections(), 0);
}

/* A window of data is several writes to the card, and the main loop waits for
 * all of them: the upload has to serve the ST, and SELECT, in between. */
static void test_upload_serves_st(void) {
  const size_t size = 100000;
  stServed = selectPolled = 0;
  writtenUnserved = mostUnserved = 0;
  put_big("/api/v1/gemdrive/files/SERVE.DAT", size);
  CHECK_INT(status(), 201);
  CHECK(mostUnserved <= HTTP_RESPONSE_BUF_BYTES);
  CHECK(stServed >= size / HTTP_RESPONSE_BUF_BYTES);
  CHECK_INT(selectPolled, stServed);
  f_unlink("/devops/SERVE.DAT");
}

/* The radio's driver goes on for as long as packets keep coming, so room given
 * back as the data arrives keeps the main loop away until the upload ends. It
 * is given back from the main loop, and before the connection closes. */
static void test_upload_waits_for_main_loop(void) {
  static const char head[] =
      "PUT /api/v1/gemdrive/files/WAIT.DAT HTTP/1.1\r\nHost: x\r\nContent-Length: 4000\r\n\r\n";
  static const uint8_t data[4000];
  roomInCallback = 0;
  connect_();
  arrive(head, sizeof(head) - 1);
  CHECK_INT(owed, 0); /* only the data waits */
  arrive(data, 1460);
  arrive(data, 1460);
  CHECK_INT(owed, 2920);
  http_server_resumeUploads();
  CHECK_INT(owed, 0);
  http_server_resumeUploads(); /* once */
  arrive(data, 1080); /* and the end, with no turn before the close */
  CHECK_INT(owed, 1080);
  finish();
  CHECK_INT(status(), 201);
  CHECK(closed);
  put_big("/api/v1/gemdrive/files/WAIT.DAT?overwrite=1", 100000);
  CHECK_INT(status(), 200);
  CHECK_INT(roomInCallback, 0);
  f_unlink("/devops/WAIT.DAT");

  /* The other connection is served too. */
  connect_();
  struct tcp_pcb first = pcb;
  tcp_arg(&pcb, NULL);
  connect_();
  CHECK_INT(connections(), 2);
  arrive(head, sizeof(head) - 1);
  arrive(data, 1460);
  http_server_resumeUploads();
  CHECK_INT(owed, 0);
  (void)srv_recv_cb(pcb.callback_arg, &pcb, NULL, ERR_OK);
  srv_err_cb(first.callback_arg, ERR_RST);
  CHECK_INT(connections(), 0);

  /* Closed half way: by the client, by the idle limit (unit_tcp_close looks at
   * what is owed), and by lwIP, which has freed the connection by then. */
  for (int how = 0; how < 3; how++) {
    connect_();
    arrive(head, sizeof(head) - 1);
    arrive(data, 1460);
    CHECK_INT(owed, 1460);
    if (how == 0) {
      (void)srv_recv_cb(pcb.callback_arg, &pcb, NULL, ERR_OK);
    } else if (how == 1) {
      sleep_ms(HTTP_IDLE_TIMEOUT_MS + 1000);
      (void)srv_poll_cb(pcb.callback_arg, &pcb);
    } else {
      srv_err_cb(pcb.callback_arg, ERR_RST);
    }
    CHECK_INT(closed, how != 2);
    http_server_resumeUploads();
    CHECK_INT(owed, how != 2 ? 0 : 1460);
    CHECK(!on_card("/devops/WAIT.DAT"));
    CHECK_INT(connections(), 0);
  }
}

/* A length that cannot be read is refused. Taken for 0, it emptied the file
 * that an overwrite was to replace. */
static void test_content_length(void) {
  static const char *const bad[] = {"", "abc", "-1", "+5", "12x", "1 2", "0x10"};
  char head[256];
  for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
    snprintf(head, sizeof(head),
             "PUT /api/v1/gemdrive/files/HELLO.TXT?overwrite=1 HTTP/1.1\r\nHost: x\r\n"
             "Content-Length: %s", bad[i]);
    request(head);
    CHECK_STR(error(), "400 bad_request");
    CHECK_STR(card_text("/devops/HELLO.TXT"), "hello");
  }
  /* Too large for 32 bits, and for 64: too large, not what is left of it. */
  static const char *const huge[] = {"4294967295", "4294967296", "4294967297",
                                     "18446744073709551617"};
  for (size_t i = 0; i < sizeof(huge) / sizeof(huge[0]); i++) {
    snprintf(head, sizeof(head),
             "PUT /api/v1/gemdrive/files/HELLO.TXT?overwrite=1 HTTP/1.1\r\nHost: x\r\n"
             "Content-Length: %s", huge[i]);
    request(head);
    CHECK_STR(error(), "413 payload_too_large");
    CHECK_STR(card_text("/devops/HELLO.TXT"), "hello");
  }
  /* Two of them: which one the body follows cannot be known. */
  static const char *const twice[] = {"x\r\nContent-Length: 5", "5\r\nContent-Length: x",
                                      "5\r\nContent-Length: 6"};
  for (size_t i = 0; i < sizeof(twice) / sizeof(twice[0]); i++) {
    snprintf(head, sizeof(head),
             "PUT /api/v1/gemdrive/files/HELLO.TXT?overwrite=1 HTTP/1.1\r\nHost: x\r\n"
             "Content-Length: %s", twice[i]);
    request_body(head, "12345", 5);
    CHECK_STR(error(), "400 bad_request");
    CHECK_STR(card_text("/devops/HELLO.TXT"), "hello");
  }
  request_body("PUT /api/v1/gemdrive/files/SPACES.TXT HTTP/1.1\r\nHost: x\r\n"
               "Content-Length: \t 005 \t", "12345", 5);
  CHECK_INT(status(), 201);
  CHECK_STR(card_text("/devops/SPACES.TXT"), "12345");
  f_unlink("/devops/SPACES.TXT");
  CHECK_INT(connections(), 0);
}

/* The card fills up half way: the client is told so, and the card is left as
 * it was, for a new file and for one that was to be replaced. */
static void test_card_full(void) {
  cardRoom = 100000;
  put_big("/api/v1/gemdrive/files/FULL.DAT", 200000);
  CHECK_STR(error(), "500 disk_error");
  CHECK(has(body(), "card is full"));
  CHECK(!on_card("/devops/FULL.DAT"));
  CHECK_INT(connections(), 0);

  cardRoom = 100000;
  put_big("/api/v1/gemdrive/files/HELLO.TXT?overwrite=1", 200000);
  CHECK_STR(error(), "500 disk_error");
  CHECK(has(body(), "card is full"));
  CHECK_STR(card_text("/devops/HELLO.TXT"), "hello");
  CHECK(!on_card("/devops/UPLOAD~0.TMP"));
  CHECK_INT(connections(), 0);

  /* Full with the bytes that came with the headers. */
  cardRoom = 2;
  static const char head[] =
      "PUT /api/v1/gemdrive/files/FULL.DAT HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello";
  connect_();
  arrive(head, sizeof(head) - 1);
  finish();
  CHECK_STR(error(), "500 disk_error");
  CHECK(has(body(), "card is full"));
  CHECK(!on_card("/devops/FULL.DAT"));

  /* With room again, the next upload is taken. */
  cardRoom = UINT64_MAX;
  put_big("/api/v1/gemdrive/files/FULL.DAT", 200000);
  CHECK_INT(status(), 201);
  f_unlink("/devops/FULL.DAT");
  CHECK_INT(connections(), 0);
}

/* The card fails in the middle of an upload or at its end: an error that says
 * what is left on the card, and a server that takes the next upload. */
static void test_card_fault(void) {
  static const char *const targets[] = {"/api/v1/gemdrive/files/FAULT.DAT",
                                        "/api/v1/gemdrive/files/HELLO.TXT?overwrite=1"};
  for (int over = 0; over < 2; over++) {
    writeFails = 1;
    put_big(targets[over], 5000);
    CHECK_INT(writeFails, 0);
    CHECK_STR(error(), "500 disk_error");
    CHECK(has(body(), "partial upload removed"));
    CHECK(!has(body(), "full"));

    closeFails = 1;
    put_big(targets[over], 5000);
    CHECK_INT(closeFails, 0);
    CHECK_STR(error(), "500 disk_error");
    CHECK(has(body(), "partial upload removed"));
    CHECK(keptOpen == NULL);

    /* A client that goes away, and the card fails while cleaning up. */
    char head[256];
    snprintf(head, sizeof(head), "PUT %s HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\nhello",
             targets[over]);
    connect_();
    arrive(head, strlen(head));
    closeFails = 1;
    (void)srv_recv_cb(pcb.callback_arg, &pcb, NULL, ERR_OK);
    CHECK(keptOpen == NULL);

    CHECK(!on_card("/devops/FAULT.DAT"));
    CHECK(!on_card("/devops/UPLOAD~0.TMP"));
    CHECK_STR(card_text("/devops/HELLO.TXT"), "hello");
    CHECK_INT(connections(), 0);
  }

  /* A card that keeps failing: nothing is said to be removed that was not. */
  for (writeFails = 0; writeFails < 2; writeFails++) {
    const int during = writeFails;
    closeFails = 100;
    put_big(targets[0], 5000);
    CHECK_STR(error(), "500 disk_error");
    CHECK(has(body(), during ? "f_write failed" : "f_close failed"));
    CHECK(has(body(), "left on the card"));
    CHECK(!has(body(), "removed"));
    CHECK(on_card("/devops/FAULT.DAT"));
    closeFails = 0;
    if (keptOpen != NULL) f_close(keptOpen);
    keptOpen = NULL;
    f_unlink("/devops/FAULT.DAT");
    writeFails = during;
  }
  writeFails = 0;

  /* The old file is gone and the new one cannot take its name: it is the only
   * copy, so it stays, and the answer says where. */
  put_big("/api/v1/gemdrive/files/FAULT.DAT", 10);
  CHECK_INT(status(), 201);
  renameFails = 1;
  put_big("/api/v1/gemdrive/files/FAULT.DAT?overwrite=1", 5000);
  CHECK_STR(error(), "500 disk_error");
  CHECK(has(body(), "temporary name"));
  FILINFO info;
  memset(&info, 0, sizeof(info));
  CHECK_INT(f_stat("/devops/UPLOAD~0.TMP", &info), FR_OK);
  CHECK_INT(info.fsize, 5000);
  f_unlink("/devops/UPLOAD~0.TMP");
  CHECK_INT(connections(), 0);

  put_big("/api/v1/gemdrive/files/FAULT.DAT", 5000);
  CHECK_INT(status(), 201);
  f_unlink("/devops/FAULT.DAT");
}

static void test_delete_rename(void) {
  json_post("/api/v1/gemdrive/files/NEW.TXT/rename", "{\"to\":\"/SUB/MOVED.TXT\"}");
  CHECK_INT(status(), 200);
  CHECK(has(body(), "\"from\":\"/NEW.TXT\""));
  CHECK(has(body(), "\"to\":\"/SUB/MOVED.TXT\""));
  CHECK(on_card("/devops/SUB/MOVED.TXT"));
  CHECK(!on_card("/devops/NEW.TXT"));
  json_post("/api/v1/gemdrive/files/SUB/MOVED.TXT/rename", "{\"to\":\"/SUB/MOVED.TXT\"}");
  CHECK_INT(status(), 200); /* to itself: nothing to do */
  json_post("/api/v1/gemdrive/files/SUB/MOVED.TXT/rename", "{\"to\":\"/HELLO.TXT\"}");
  CHECK_STR(error(), "409 conflict");
  json_post("/api/v1/gemdrive/files/NOPE.TXT/rename", "{\"to\":\"/X.TXT\"}");
  CHECK_STR(error(), "404 not_found");
  json_post("/api/v1/gemdrive/files/SUB/MOVED.TXT/rename", "{\"to\":\"/NOPE/X.TXT\"}");
  CHECK_STR(error(), "404 not_found");
  json_post("/api/v1/gemdrive/files/SUB/rename", "{\"to\":\"/SUB2\"}");
  CHECK_STR(error(), "404 is_directory");
  json_post("/api/v1/gemdrive/files/SUB/MOVED.TXT/rename", "{\"to\":\"/../X.TXT\"}");
  CHECK_STR(error(), "400 bad_path");
  json_post("/api/v1/gemdrive/files/SUB/MOVED.TXT/rename", "{\"to\":\"/TOOLONGNAME.TXT\"}");
  CHECK_STR(error(), "400 name_too_long");
  json_post("/api/v1/gemdrive/files/SUB/MOVED.TXT/rename", "{\"to\":5}");
  CHECK_INT(status(), 422);
  json_post("/api/v1/gemdrive/files/SUB/MOVED.TXT/rename", "{\"to\"");
  CHECK_STR(error(), "422 bad_json");
  with_body("POST", "/api/v1/gemdrive/files/SUB/MOVED.TXT/rename", "text/plain",
            "{\"to\":\"/X.TXT\"}", 15);
  CHECK_STR(error(), "415 unsupported_media");
  CHECK(on_card("/devops/SUB/MOVED.TXT"));

  simple("DELETE", "/api/v1/gemdrive/files/SUB/MOVED.TXT");
  CHECK_INT(status(), 204);
  CHECK_INT(body_size(), 0);
  CHECK(!on_card("/devops/SUB/MOVED.TXT"));
  simple("DELETE", "/api/v1/gemdrive/files/SUB/MOVED.TXT");
  CHECK_STR(error(), "404 not_found");
  simple("DELETE", "/api/v1/gemdrive/files/SUB");
  CHECK_STR(error(), "404 is_directory");
  CHECK(on_card("/devops/SUB"));
  CHECK_INT(connections(), 0);
}

static void test_folders(void) {
  simple("POST", "/api/v1/gemdrive/folders/MADE");
  CHECK_INT(status(), 201);
  CHECK_STR(header("Location"), "/api/v1/gemdrive/folders/MADE");
  CHECK(has(body(), "\"path\":\"/MADE\""));
  CHECK(on_card("/devops/MADE"));
  simple("POST", "/api/v1/gemdrive/folders/MADE");
  CHECK_STR(error(), "409 conflict");
  simple("POST", "/api/v1/gemdrive/folders/NOPE/DEEP");
  CHECK_STR(error(), "404 not_found");
  simple("POST", "/api/v1/gemdrive/folders/NINECHARS");
  CHECK_STR(error(), "400 name_too_long");

  with_body("PUT", "/api/v1/gemdrive/files/MADE/IN.TXT", NULL, "x", 1);
  CHECK_INT(status(), 201);
  /* Not while there is something in it; and a file is not a folder. */
  simple("DELETE", "/api/v1/gemdrive/folders/MADE");
  CHECK_STR(error(), "409 conflict");
  simple("DELETE", "/api/v1/gemdrive/folders/MADE/IN.TXT");
  CHECK_STR(error(), "404 is_file");
  CHECK(on_card("/devops/MADE/IN.TXT"));

  json_post("/api/v1/gemdrive/folders/MADE/rename", "{\"to\":\"/MADE/INSIDE\"}");
  CHECK_STR(error(), "422 unprocessable"); /* into itself */
  json_post("/api/v1/gemdrive/folders/MADE/rename", "{\"to\":\"/SUB\"}");
  CHECK_STR(error(), "409 conflict");
  json_post("/api/v1/gemdrive/folders/MADE/rename", "{\"to\":\"/RENAMED\"}");
  CHECK_INT(status(), 200);
  CHECK(on_card("/devops/RENAMED/IN.TXT"));

  simple("DELETE", "/api/v1/gemdrive/files/RENAMED/IN.TXT");
  CHECK_INT(status(), 204);
  simple("DELETE", "/api/v1/gemdrive/folders/RENAMED");
  CHECK_INT(status(), 204);
  CHECK(!on_card("/devops/RENAMED"));
  simple("DELETE", "/api/v1/gemdrive/folders/RENAMED");
  CHECK_STR(error(), "404 not_found");
  CHECK_INT(connections(), 0);
}

static void test_rom4(void) {
  simple("GET", "/api/v1/rom4");
  CHECK_INT(status(), 200);
  CHECK(has(body(), "\"size\":1024"));
  CHECK(has(body(), "\"address\":"));

  with_body("PUT", "/api/v1/rom4?offset=0x18", NULL, "ROM4 OK!", 8);
  CHECK_INT(status(), 200);
  CHECK(has(body(), "\"writes\":1"));
  simple("GET", "/api/v1/rom4/data");
  CHECK_INT(status(), 200);
  CHECK_STR(header("Content-Length"), "1024");
  CHECK_INT(body_size(), 1024);
  CHECK(memcmp(body() + 0x18, "ROM4 OK!", 8) == 0);
  /* Decimal too, and the last byte of the area. */
  with_body("PUT", "/api/v1/rom4?offset=1023", NULL, "Z", 1);
  CHECK_INT(status(), 200);
  simple("GET", "/api/v1/rom4/data");
  CHECK_INT(body()[1023], 'Z');

  /* Several ranges in one body: 4 bytes at $100, then the word at 0. */
  static const uint8_t frames[] = {0x01, 0x00, 0x00, 0x04, 0xDE, 0xAD, 0xBE,
                                   0xEF, 0x00, 0x00, 0x00, 0x02, 0x00, 0x01};
  with_body("PUT", "/api/v1/rom4", NULL, frames, sizeof(frames));
  CHECK_INT(status(), 200);
  CHECK(has(body(), "\"writes\":2"));
  simple("GET", "/api/v1/rom4/data");
  CHECK(memcmp(body() + 0x100, "\xDE\xAD\xBE\xEF", 4) == 0);
  CHECK(memcmp(body(), "\x00\x01", 2) == 0);

  /* Past the end, or a frame cut short: nothing is written. */
  with_body("PUT", "/api/v1/rom4?offset=1020", NULL, "12345", 5);
  CHECK_STR(error(), "400 out_of_range");
  static const uint8_t cut[] = {0x01, 0x00, 0x00, 0x04, 0x11, 0x22, 0x33, 0x44,
                                0x02, 0x00, 0x00, 0x08, 0x55};
  with_body("PUT", "/api/v1/rom4", NULL, cut, sizeof(cut));
  CHECK_STR(error(), "400 bad_request");
  simple("GET", "/api/v1/rom4/data");
  CHECK(memcmp(body() + 0x100, "\xDE\xAD\xBE\xEF", 4) == 0);
  CHECK_INT(body()[1020], 0);
  /* An offset that cannot be read is an error, not "several ranges": the
   * body would have been taken for frames and written somewhere. */
  with_body("PUT", "/api/v1/rom4?offset", NULL, "\x00\x00\x00\x01X", 5);
  CHECK_STR(error(), "400 bad_request");
  with_body("PUT", "/api/v1/rom4?offset=", NULL, "\x00\x00\x00\x01X", 5);
  CHECK_STR(error(), "400 bad_request");
  with_body("PUT", "/api/v1/rom4?offset=%zz", NULL, "\x00\x00\x00\x01X", 5);
  CHECK_STR(error(), "400 bad_request");
  with_body("PUT", "/api/v1/rom4?offset=12x", NULL, "X", 1);
  CHECK_STR(error(), "400 bad_request");
  simple("GET", "/api/v1/rom4/data");
  CHECK(memcmp(body(), "\x00\x01", 2) == 0);

  request("PUT /api/v1/rom4?offset=0 HTTP/1.1\r\nHost: x");
  CHECK_STR(error(), "411 length_required");
  request("PUT /api/v1/rom4?offset=0 HTTP/1.1\r\nHost: x\r\nContent-Length: 1025");
  CHECK_STR(error(), "413 payload_too_large");
  simple("DELETE", "/api/v1/rom4");
  CHECK_INT(status(), 405);
  CHECK_INT(connections(), 0);
}

static void test_status_pages(void) {
  simple("GET", "/api/v1/system/health");
  CHECK_INT(status(), 200);
  CHECK(has(body(), "\"ok\":true"));
  CHECK(has(body(), "\"build\":"));
  CHECK(has(body(), "\"uptime_s\":"));
  CHECK_INT(atoi(header("Content-Length")), body_size());
  simple("GET", "/api/v1/gemdrive/volume");
  CHECK_INT(status(), 200);
  simple("GET", "/api/v1/debug");
  CHECK_INT(status(), 200);
  CHECK(has(body(), "\"ring_capacity\":8192"));
  simple("GET", "/api/v1/runner");
  CHECK_INT(status(), 200);
  CHECK(has(body(), "\"active\":false"));

  /* With no Runner started, its commands say so. */
  static const char *const verbs[] = {"run", "load", "exec", "unload", "cd", "res"};
  for (size_t i = 0; i < sizeof(verbs) / sizeof(verbs[0]); i++) {
    char target[64];
    snprintf(target, sizeof(target), "/api/v1/runner/%s", verbs[i]);
    json_post(target, "{\"path\":\"/HELLO.TXT\",\"rez\":\"low\"}");
    CHECK_STR(error(), "409 runner_inactive");
    simple("GET", target);
    CHECK_INT(status(), 405);
    CHECK_STR(header("Allow"), "POST");
  }
  simple("GET", "/api/v1/runner/meminfo");
  CHECK_STR(error(), "409 runner_inactive");
  CHECK_INT(connections(), 0);
}

/* A turn of the main loop some time later, with the client keeping up. */
static void stream_turn(void) {
  sleep_ms(60);
  http_server_driveStreams();
  if (unacked > 0) ack_all();
}

static void test_debug_stream(void) {
  for (const char *p = "before"; *p; p++) debugcap_emit((uint8_t)*p);
  connect_();
  static const char head[] = "GET /api/v1/debug/log HTTP/1.1\r\nHost: x\r\n\r\n";
  arrive(head, sizeof(head) - 1);
  CHECK_INT(status(), 200);
  CHECK_STR(header("Transfer-Encoding"), "chunked");
  CHECK_STR(header("Content-Type"), "application/octet-stream");
  CHECK(!closed);
  /* A client that vanishes without closing is found by TCP keepalive. */
  CHECK(ip_get_option(&pcb, SOF_KEEPALIVE));
  CHECK_INT(pcb.keep_idle, 30000);
  CHECK_INT(pcb.keep_intvl, 5000);
  CHECK_INT(pcb.keep_cnt, 4);

  /* Only what is sent from now on, as it comes. */
  stream_turn();
  CHECK_STR(chunked_body(), "");
  for (const char *p = "hello"; *p; p++) debugcap_emit((uint8_t)*p);
  stream_turn();
  CHECK_STR(chunked_body(), "hello");

  /* More than the connection can take at once, and a client that is slow to
   * acknowledge: it waits in the ring and arrives whole and in order. */
  for (int i = 0; i < 5000; i++) debugcap_emit((uint8_t)('a' + i % 26));
  sleep_ms(60);
  http_server_driveStreams();
  sleep_ms(60);
  http_server_driveStreams(); /* no room: nothing more is taken from the ring */
  CHECK(strlen(chunked_body()) < 5 + 5000);
  for (int i = 0; i < 20; i++) stream_turn();
  const char *all = chunked_body();
  CHECK_INT(strlen(all), 5 + 5000);
  bool inOrder = true;
  for (int i = 0; i < 5000 && inOrder; i++) inOrder = all[5 + i] == (char)('a' + i % 26);
  CHECK(inOrder);
  CHECK(!chunkedDone);

  /* It has no idle limit: quiet for longer than any other connection may be,
   * it is still there. */
  sleep_ms(HTTP_IDLE_TIMEOUT_MS + 5000);
  (void)srv_poll_cb(pcb.callback_arg, &pcb);
  CHECK(!closed);
  CHECK_INT(connections(), 1);
  /* The client closes. */
  (void)srv_recv_cb(pcb.callback_arg, &pcb, NULL, ERR_OK);
  CHECK_INT(connections(), 0);

  /* HEAD: the headers, and no stream. */
  simple("HEAD", "/api/v1/debug/log");
  CHECK_INT(status(), 200);
  CHECK_INT(body_size(), 0);
  CHECK(closed);

  /* Any other connection that goes quiet is closed after the idle limit. */
  connect_();
  arrive("GET /api/v1/ping HTT", 20); /* half a request */
  CHECK_INT(connections(), 1);
  sleep_ms(HTTP_IDLE_TIMEOUT_MS - 1000);
  (void)srv_poll_cb(pcb.callback_arg, &pcb);
  CHECK_INT(connections(), 1);
  sleep_ms(2000);
  (void)srv_poll_cb(pcb.callback_arg, &pcb);
  CHECK_INT(connections(), 0);
}

static void st_says(uint16_t command, uint32_t d3, uint32_t d4, uint32_t d5, uint32_t d6) {
  uint16_t words[8] = {(uint16_t)d3, (uint16_t)(d3 >> 16), (uint16_t)d4, (uint16_t)(d4 >> 16),
                       (uint16_t)d5, (uint16_t)(d5 >> 16), (uint16_t)d6, (uint16_t)(d6 >> 16)};
  TransmissionProtocol protocol;
  memset(&protocol, 0, sizeof(protocol));
  protocol.command_id = command;
  gemdrive_command_cb(&protocol, words);
}

static void test_machine(void) {
  /* Before the ST has checked in: every field null, nothing made up. */
  simple("GET", "/api/v1/system/machine");
  CHECK_INT(status(), 200);
  CHECK(has(body(), "\"checked_in\":false"));
  CHECK(has(body(), "\"tos\":null"));
  CHECK(has(body(), "\"machine\":null"));
  CHECK(has(body(), "\"phystop\":null"));

  /* Checked in, TOS not yet. */
  st_says(GEMDRIVE_CMD_HELLO, 0x000F8000u, 0x00100000u, 1024, 0);
  simple("GET", "/api/v1/system/machine");
  CHECK(has(body(), "\"checked_in\":true"));
  CHECK(has(body(), "\"mch\":\"0x00000000\""));
  CHECK(has(body(), "\"machine\":\"st\""));
  CHECK(has(body(), "\"tos\":null"));
  CHECK(has(body(), "\"phystop\":1048576"));
  CHECK(has(body(), "\"ram_kb\":1024"));
  CHECK(has(body(), "\"phystop_mismatch\":false"));
  CHECK(has(body(), "\"screen_base\":1015808"));

  /* And its TOS: TOS 1.04 UK, as its header says. */
  st_says(GEMDRIVE_CMD_TOS, 0x01040007u, 0x04061989u, 0, 0);
  simple("GET", "/api/v1/system/machine");
  CHECK(has(body(), "\"tos\":{\"version\":\"1.04\",\"date\":\"1989-04-06\","
                    "\"country\":3,\"pal\":true}"));
  CHECK_INT(atoi(header("Content-Length")), body_size());
  simple("HEAD", "/api/v1/system/machine");
  CHECK_INT(status(), 200);
  CHECK_INT(body_size(), 0);

  /* A Mega STE on TOS 2.06, NTSC, and an unknown cookie. */
  st_says(GEMDRIVE_CMD_HELLO, 0x003F8000u, 0x00400000u, 4096, 0x00010010u);
  st_says(GEMDRIVE_CMD_TOS, 0x02060006u, 0x11141991u, 0, 0);
  simple("GET", "/api/v1/system/machine");
  CHECK(has(body(), "\"machine\":\"megaste\""));
  CHECK(has(body(), "\"version\":\"2.06\",\"date\":\"1991-11-14\",\"country\":3,\"pal\":false"));
  st_says(GEMDRIVE_CMD_HELLO, 0x003F8000u, 0x00400000u, 0, 0x00050000u);
  simple("GET", "/api/v1/system/machine");
  CHECK(has(body(), "\"mch\":\"0x00050000\",\"machine\":null"));
  CHECK(has(body(), "\"ram_kb\":null"));
  CHECK(has(body(), "\"tos\":null"));

  /* A Falcon and a TT: the ST's register does not say how much RAM they have
   * (14 MB came as 0, unknown), so it is where TOS says it ends. */
  st_says(GEMDRIVE_CMD_HELLO, 0x00DE0B00u, 0x00E00000u, 0, 0x00030000u);
  simple("GET", "/api/v1/system/machine");
  CHECK(has(body(), "\"machine\":\"falcon\""));
  CHECK(has(body(), "\"ram_kb\":14336"));
  CHECK(has(body(), "\"phystop_mismatch\":false"));
  st_says(GEMDRIVE_CMD_HELLO, 0x003DA700u, 0x00400000u, 1024, 0x00020000u);
  simple("GET", "/api/v1/system/machine");
  CHECK(has(body(), "\"machine\":\"tt\""));
  CHECK(has(body(), "\"ram_kb\":4096"));
  CHECK(has(body(), "\"phystop_mismatch\":false"));
  CHECK_INT(connections(), 0);
}

int main(int argc, char **argv) {
  unit_power_on(argc, argv);
  unit_card_dir("devops");
  unit_card_dir("devops/SUB");
  unit_card_dir("devops/MANY");
  unit_card_file("devops/HELLO.TXT", "hello", 5);
  unit_card_file("devops/SUB/INSIDE.TXT", "inside", 6);
  static uint8_t data[20001];
  for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i % 251);
  unit_card_file("devops/DATA.BIN", data, sizeof(data));
  for (int i = 0; i < 120; i++) {
    char name[40];
    snprintf(name, sizeof(name), "devops/MANY/F%03d.TXT", i);
    unit_card_file(name, "x", 1);
  }
  static FATFS fs;
  CHECK_INT(f_mount(&fs, "", 1), FR_OK);

  test_machine();
  test_no_card();
  CHECK_INT(sdcard_initFilesystem(&fs, "/devops"), SDCARD_INIT_OK); /* a card goes in */
  test_basics();
  test_listing();
  test_download();
  test_upload();
  test_large_upload();
  test_upload_serves_st();
  test_upload_waits_for_main_loop();
  test_content_length();
  test_card_full();
  test_card_fault();
  test_delete_rename();
  test_folders();
  test_rom4();
  test_status_pages();
  test_debug_stream();
  return UNIT_RESULT();
}
