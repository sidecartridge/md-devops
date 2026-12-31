#include "include/http_server.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aconfig.h"
#include "build_id.h"
#include "chandler.h"
#include "commemul.h"
#include "debug.h"
#include "debugcap.h"
#include "display.h"
#include "emul.h"
#include "ff.h"
#include "gconfig.h"
#include "gemdrive.h"
#include "health.h"
#include "memfunc.h"
#include "network.h"
#include "lwip/err.h"
#include "lwip/memp.h"
#include "lwip/pbuf.h"
#include "lwip/stats.h"
#include "lwip/tcp.h"
#include "pico/cyw43_arch.h"
#include "pico/time.h"
#include "rom4.h"
#include "runner.h"
#include "sdcard.h"
#include "select.h"
#include "settings.h"
#include "usbcdc.h"

// Cartridge shared-region mirror in RP RAM (memmap_rp.ld). Used by
// the Runner endpoints to write path / cmdline buffers the m68k
// Runner reads directly via cartridge bus.
extern unsigned char __rom_in_ram_start__[];

// Per-conn response buffer. Sized to comfortably hold a full status
// line + headers + the largest non-streaming body we emit. RAM is
// extremely tight on this board: the cartridge ROM mirror sits at
// the top of the same SRAM bank as the heap (see memmap_rp.ld), so
// any extra BSS shrinks the heap and pushes runtime allocations
// toward the ROM mirror — corrupting it. Kept small at the cost of
// truncating large JSON responses; chunked streaming for big bodies
// arrives in S5.
#define HTTP_RESPONSE_BUF_BYTES 1024
// The path buffers of the larger handlers are declared `static` rather than on
// the stack: they made single frames of up to 1,672 bytes,
// and the deepest path through this file 3,784. Safe because the server is
// single-threaded and a handler runs to completion within one call --
// the Runner's spin-waits pump chandler_loop only, never lwIP, so no second
// request can enter a handler while one is in progress.
#define HTTP_PATH_BUF_BYTES 192
#define HTTP_QUERY_BUF_BYTES 192

// JSON bodies that echo one or two normalised paths (each at most
// HTTP_PATH_BUF_BYTES - 1 characters) plus the envelope around them.
#define HTTP_ONE_PATH_BODY_BYTES (HTTP_PATH_BUF_BYTES + 64)
#define HTTP_TWO_PATH_BODY_BYTES (2 * HTTP_PATH_BUF_BYTES + 64)

// Listing cap. The listing streams in chunks of up to 1 KB, so the response
// buffer only limits entries per chunk, not the listing.
#define HTTP_LISTING_MAX_ENTRIES 1000

// FatFs absolute-path buffer. Smaller than FF_MAX_LFN (255) because
// our jailed root + normalised <rel> can't reach that limit anyway.
#define HTTP_FAT_PATH_BUF_BYTES 192

// Per-conn request body buffer. Tiny JSON bodies only (rename takes
// {"to":"..."} which is well under 200 bytes). File uploads stream
// straight into FatFs without buffering here.
#define HTTP_REQUEST_BODY_BUF_BYTES 256

// Hard cap on one file sent to the GEMDRIVE folder. The folder itself has
// none. An upload holds the body-stream lock until it ends, so this also
// bounds how long other transfers answer 503 busy.
#define HTTP_MAX_UPLOAD_BYTES (64u * 1024u * 1024u)

// Hard cap on the body of a Runner load, which goes into the ST's memory.
#define HTTP_MAX_LOAD_BYTES (4u * 1024u * 1024u)

// Idle-connection sweeper. tcp_poll fires every HTTP_POLL_INTERVAL slow
// ticks, and a slow tick is 500 ms, so interval 8 is one call every 4 s --
// not the 16 s an earlier comment here claimed.
//
// A poll is not evidence of an idle connection. lwIP restarts a pcb's poll
// timer only when the peer acknowledges data the server sent
// (core/tcp_in.c), and during an upload or a Runner advanced-load body the
// server sends nothing, so the timer keeps running however fast the data
// arrives. Closing on the first tick therefore killed every transfer that
// lasted more than about 4 s: a 4 MB upload, a slow client, or a fast one
// whose burst outran a reply. The sweeper now closes a connection only
// after HTTP_IDLE_TIMEOUT_MS with no traffic in either direction, which is
// what "idle" was meant to mean.
#define HTTP_POLL_INTERVAL 8
#define HTTP_IDLE_TIMEOUT_MS 20000u

// The debug stream is exempt from the idle sweep; a peer that has gone away is
// found by TCP keepalive instead: after 30 s without traffic, 4 probes 5 s
// apart, so a vanished client frees its slot in about 50 s.
#define HTTP_DEBUG_KEEPALIVE_IDLE_MS 30000u
#define HTTP_DEBUG_KEEPALIVE_INTERVAL_MS 5000u
#define HTTP_DEBUG_KEEPALIVE_COUNT 4u

// A debug chunk's size line and closing CRLF, at most.
#define DEBUG_CHUNK_OVERHEAD 16u
// How often the main loop pushes new debug bytes to `debug tail` clients.
#define DEBUG_STREAM_DRIVE_MS 50u

typedef enum {
  HC_FREE = 0,
  HC_READ_HEADERS,
  HC_READ_BODY,
  HC_WRITE_RESPONSE,
  HC_STREAM_LISTING,
  HC_STREAM_DOWNLOAD,
  HC_STREAM_UPLOAD,
  HC_STREAM_LOAD,
  HC_STREAM_DEBUG,
  HC_DRAINING,
} hc_state_t;

typedef enum {
  HM_GET,
  HM_HEAD,
  HM_POST,
  HM_PUT,
  HM_DELETE,
  HM_UNKNOWN,
} hc_method_t;

typedef struct http_conn {
  struct tcp_pcb *pcb;
  hc_state_t state;

  // Header parser
  char hdr[HTTP_HEADER_BUF_BYTES];
  size_t hdr_len;

  // Parsed request
  hc_method_t method;
  bool is_head;  // True if HEAD; route handler treats as GET, body suppressed.
  char path[HTTP_PATH_BUF_BYTES];
  char query[HTTP_QUERY_BUF_BYTES];
  bool has_host;
  bool has_chunked_te;
  bool content_type_json;  // request Content-Type starts with application/json
  bool has_content_length;
  bool content_length_invalid;  // syntactically present but unparseable
  size_t content_length;

  // Request body (POST/PUT for non-streaming routes only).
  char body[HTTP_REQUEST_BODY_BUF_BYTES];
  size_t body_received;

  // Response
  char resp[HTTP_RESPONSE_BUF_BYTES];
  size_t resp_len;
  size_t resp_sent;
  bool resp_queued;  // resp is in lwIP's send queue; false means retry it

  // Streaming directory listing state. Active while state ==
  // HC_STREAM_LISTING; the dir handle outlives a single TCP recv/sent
  // callback and is released by conn_close().
  DIR stream_dir;
  bool stream_dir_open;
  bool stream_first_entry;
  bool stream_truncated;
  bool stream_body_done;  // closing envelope already emitted
  uint16_t stream_entry_count;

  // Streaming file download state. Active while state ==
  // HC_STREAM_DOWNLOAD; FIL handle released by conn_close().
  FIL stream_file;
  bool stream_file_open;
  uint32_t stream_pos;       // next byte offset to read from file
  uint32_t stream_end;       // one-past-last byte to send (file size or
                             // Range slice end)
  bool holds_body_lock;      // this conn holds the body-stream lock
  uint32_t last_activity_ms;  // last traffic either way; the sweeper's clock

  // Streaming file upload state. Active while state == HC_STREAM_UPLOAD;
  // FIL handle released by conn_close (and the partial file unlinked
  // if the upload didn't complete cleanly via upload_finish_ok).
  FIL upload_file;
  bool upload_file_open;
  bool upload_was_overwrite;       // true -> reply 200, false -> 201 Created
  bool upload_to_temp;             // upload_abs is the temporary file
  uint32_t upload_received;        // bytes already written to file
  uint16_t upload_held;            // received, room not yet given back
  uint32_t upload_longest_us;      // slowest f_write, for the debug trace
  char upload_norm[HTTP_PATH_BUF_BYTES];      // for response Location: /api/v1/gemdrive/files<rel>
  char upload_abs[HTTP_FAT_PATH_BUF_BYTES];   // file being written; for cleanup f_unlink

  // Streaming Advanced-Runner load state. Active while
  // state == HC_STREAM_LOAD. Bytes arrive from the HTTP body in pbuf
  // segments; we copy them byte-pair-swapped into APP_FREE at the
  // RUNNER_ADV_LOAD_BUF offset; once a chunk is full (or the body
  // ends) we fire RUNNER_ADV_CMD_LOAD_CHUNK and spin chandler_loop
  // until the m68k's VBL handler reports back via the chunk-ack flag.
  uint32_t adv_load_target;        // current m68k destination address
  uint32_t adv_load_received;      // total body bytes pumped through chunk buffer
  uint32_t adv_load_total;         // bytes we will actually load (post cap-and-truncate)
  uint32_t adv_load_start;         // original target — kept for the response envelope
  uint32_t adv_load_chunk_pos;     // bytes accumulated in the current chunk buffer

  // Streaming debug-log state. Active while
  // state == HC_STREAM_DEBUG. The cursor is initialised at the
  // current producer position when the connection enters the
  // streaming state so the client sees only bytes emitted from
  // its connect time forward (tail -f shape, not "show all").
  debugcap_cursor_t debug_cursor;

  // Range request state, populated during header parsing.
  bool has_range;
  bool range_invalid;        // syntactically present but unparseable
  uint32_t range_start;
  uint32_t range_end_inclusive;  // inclusive end byte (0xFFFFFFFF = open)
  bool range_suffix;         // true if "bytes=-N" form
} http_conn_t;

static http_conn_t g_conns[HTTP_SERVER_MAX_CONNECTIONS];
static struct tcp_pcb *g_listen_pcb = NULL;
static absolute_time_t g_boot_time;

// Body-stream lock. At most one in-flight upload (PUT) or streaming
// GET download at a time; second body request returns 503 + Retry-
// After: 1. Listing, ping, volume, mutations are NOT gated.
static bool g_body_stream_busy = false;

static http_conn_t *conn_alloc(void);
static void conn_free(http_conn_t *c);
static void conn_close(http_conn_t *c);
static bool conn_takeAborted(void);

static void parse_and_dispatch(http_conn_t *c, struct pbuf *seg,
                               size_t body_off);
static void route(http_conn_t *c);
static void __not_in_flash_func(send_buffered)(http_conn_t *c);
static void __not_in_flash_func(send_buffered_try)(http_conn_t *c);

static void write_response(http_conn_t *c, int status, const char *reason,
                           const char *content_type, const char *body,
                           size_t body_len);
static void write_response_ex(http_conn_t *c, int status, const char *reason,
                              const char *content_type,
                              const char *extra_headers, const char *body,
                              size_t body_len);
static void write_error(http_conn_t *c, int status, const char *reason,
                        const char *code_symbol, const char *message);
static void write_fs_error(http_conn_t *c, FRESULT fr, const char *message);
static void write_upload_error(http_conn_t *c, FRESULT fr);
static void write_405(http_conn_t *c, const char *allow);
static void write_no_card(http_conn_t *c);

static err_t srv_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err);
static err_t __not_in_flash_func(srv_recv_cb)(void *arg, struct tcp_pcb *pcb, struct pbuf *p,
                         err_t err);
static err_t __not_in_flash_func(srv_sent_cb)(void *arg, struct tcp_pcb *pcb, u16_t len);
static err_t srv_poll_cb(void *arg, struct tcp_pcb *pcb);
static void srv_err_cb(void *arg, err_t err);

// Streaming-handler forward decls; bodies live alongside the
// download / listing / upload route handlers further down.
static void stream_listing_drive(http_conn_t *c);
static void __not_in_flash_func(stream_download_drive)(http_conn_t *c);
static void stream_debug_drive(http_conn_t *c);
static void __not_in_flash_func(stream_download_drive)(http_conn_t *c);
static void stream_listing_drive(http_conn_t *c);
// Chunked-encoding helpers (definitions further down).
static err_t __not_in_flash_func(stream_send_chunk)(http_conn_t *c, const char *body,
                               size_t body_len);
static err_t stream_send_terminator(http_conn_t *c);
static void http_spinTick(void);
static bool upload_drain_pbuf(http_conn_t *c, struct pbuf *seg, size_t off,
                              size_t n, FRESULT *fr_out);
static bool handle_file_upload_init(http_conn_t *c, struct pbuf *seg,
                                    size_t body_off, size_t leftover);
static void upload_finish_ok(http_conn_t *c);
static bool handle_runner_adv_load_init(http_conn_t *c, struct pbuf *seg,
                                        size_t body_off, size_t leftover);
static bool adv_load_drain_pbuf(http_conn_t *c, struct pbuf *p, size_t off,
                                size_t n);
static bool adv_load_dispatch_chunk(http_conn_t *c);
static void adv_load_finish_ok(http_conn_t *c);

// --- Public API ---

void http_server_init(void) {
  DPRINTF("http_server: init entered (g_listen_pcb=%p)\n",
          (void *)g_listen_pcb);
  if (g_listen_pcb != NULL) {
    DPRINTF("http_server: already initialised, returning\n");
    return;  // already running
  }

  g_boot_time = get_absolute_time();

  DPRINTF("http_server: tcp_new_ip_type...\n");
  struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
  if (pcb == NULL) {
    DPRINTF("http_server: tcp_new failed\n");
    return;
  }
  DPRINTF("http_server: tcp_bind on port %d...\n", HTTP_SERVER_PORT);
  err_t err = tcp_bind(pcb, IP_ANY_TYPE, HTTP_SERVER_PORT);
  if (err != ERR_OK) {
    DPRINTF("http_server: tcp_bind failed: %d\n", err);
    tcp_close(pcb);
    return;
  }
  DPRINTF("http_server: tcp_listen_with_backlog...\n");
  struct tcp_pcb *listen_pcb = tcp_listen_with_backlog(pcb, 4);
  if (listen_pcb == NULL) {
    DPRINTF("http_server: tcp_listen failed\n");
    return;
  }
  tcp_accept(listen_pcb, srv_accept_cb);
  g_listen_pcb = listen_pcb;
  DPRINTF("http_server: listening on :%d\n", HTTP_SERVER_PORT);
}

void http_server_deinit(void) {
  if (g_listen_pcb != NULL) {
    tcp_close(g_listen_pcb);
    g_listen_pcb = NULL;
  }
  for (int i = 0; i < HTTP_SERVER_MAX_CONNECTIONS; i++) {
    if (g_conns[i].state != HC_FREE) {
      conn_close(&g_conns[i]);
    }
  }
  // Not inside a callback, so there is nobody to return ERR_ABRT: drop the
  // flag rather than leave it for the next one.
  (void)conn_takeAborted();
}

// --- Connection lifecycle ---

static http_conn_t *conn_alloc(void) {
  for (int i = 0; i < HTTP_SERVER_MAX_CONNECTIONS; i++) {
    if (g_conns[i].state == HC_FREE) {
      memset(&g_conns[i], 0, sizeof(g_conns[i]));
      g_conns[i].state = HC_READ_HEADERS;
      return &g_conns[i];
    }
  }
  return NULL;
}

static void conn_free(http_conn_t *c) {
  c->pcb = NULL;
  c->state = HC_FREE;
}

// Copy n body bytes out of seg (starting at off) into the upload file,
// in chunks of the response buffer. Returns false and the FatFs error on
// a short or failed write.
static bool upload_drain_pbuf(http_conn_t *c, struct pbuf *seg, size_t off,
                              size_t n, FRESULT *fr_out) {
  size_t done = 0;
  while (done < n) {
    size_t chunk = n - done;
    if (chunk > sizeof(c->resp)) chunk = sizeof(c->resp);
    // A window of data is several writes to the card, and the main loop waits
    // for all of them: serve the ST's disk calls, and SELECT, in between.
    http_spinTick();
    pbuf_copy_partial(seg, c->resp, (u16_t)chunk, (u16_t)(off + done));
    UINT written = 0;
    // Extending a multi-megabyte file makes FatFs walk the cluster chain, so
    // a single write can outlast the watchdog. Feed it either side, the way
    // the GEMDRIVE write path does, and name the phase so a real hang here
    // is still reported as one (CLAUDE.md).
    health_setPhase(HEALTH_PHASE_HTTP_REQUEST);
    health_feed();
    uint32_t start_us = time_us_32();
    FRESULT fr = f_write(&c->upload_file, c->resp, (UINT)chunk, &written);
    uint32_t took_us = time_us_32() - start_us;
    if (took_us > c->upload_longest_us) c->upload_longest_us = took_us;
    health_feed();
    if (fr != FR_OK || written != chunk) {
      DPRINTF("http_server: upload f_write failed (%d, %u/%zu) after %lu ms\n",
              (int)fr, (unsigned)written, chunk,
              (unsigned long)(took_us / 1000u));
      *fr_out = fr;
      return false;
    }
    done += chunk;
  }
  return true;
}

// What a spin-wait owes the rest of the firmware. Six HTTP handlers block
// inside srv_recv_cb while the ST answers -- up to 10 s for a Runner load --
// and nothing else runs meanwhile, so each turn of those loops has to feed the
// watchdog, drain the cartridge ring the ST is waiting on, poll SELECT so the
// button still resets the device, and push queued console bytes out of USB.
// An upload owes the same between its writes (upload_drain_pbuf). It runs inside
// an lwIP callback: nothing here may use the network.
static void http_spinTick(void) {
  health_feed();
  health_setPhase(HEALTH_PHASE_HTTP_WAIT);
  chandler_loop();
  select_checkPushReset();
  usbcdc_drain();
}

// Where a buffered request body goes, and how much of one fits. A rom4 PUT
// can fill the whole area, more than c->body holds, so it is gathered in
// c->resp, which nothing uses until the response is written.
_Static_assert(ROM4_SIZE <= HTTP_RESPONSE_BUF_BYTES,
               "c->resp must hold a whole rom4 PUT body");
static char *body_buffer(http_conn_t *c, size_t *cap) {
  if (c->method == HM_PUT && strcmp(c->path, "/api/v1/rom4") == 0) {
    *cap = ROM4_SIZE;
    return c->resp;
  }
  *cap = sizeof(c->body);
  return c->body;
}

// Traffic in either direction keeps a connection alive for the sweeper.
static void conn_touch(http_conn_t *c) {
  c->last_activity_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
}

// Close an upload that will not be kept and delete what it wrote. When FatFs
// cannot write a file out it keeps it open, and an open file cannot be
// deleted, or replaced by a later upload, until the card is mounted again: so
// a close that fails is tried once more. Returns whether the file is gone.
static bool upload_discard(http_conn_t *c) {
  if (c->upload_file_open) {
    health_setPhase(HEALTH_PHASE_HTTP_REQUEST);
    health_feed();  // a failing card uses up its timeouts each time
    if (f_close(&c->upload_file) != FR_OK) {
      health_feed();
      f_close(&c->upload_file);
      health_feed();
    }
    c->upload_file_open = false;
  }
  return c->upload_abs[0] != '\0' && f_unlink(c->upload_abs) == FR_OK;
}

// Everything this connection holds that is not the pcb. Split out of
// conn_close so the error path can release it too: lwIP frees the pcb itself
// and calls srv_err_cb, which used to drop the slot and leak the rest -- the
// body-stream lock (every later transfer answering 503 busy until a reset),
// FatFs handles counted against FF_FS_LOCK and shared with GEMDRIVE, and a
// half-written upload left on the card.
static void conn_release_resources(http_conn_t *c) {
  if (c->stream_dir_open) {
    f_closedir(&c->stream_dir);
    c->stream_dir_open = false;
  }
  if (c->stream_file_open) {
    f_close(&c->stream_file);
    c->stream_file_open = false;
  }
  // upload_finish_ok closes the upload file cleanly before the
  // response is sent. If it's still open when conn_close runs, the
  // upload was interrupted (peer aborted, idle timeout, write error)
  // — close the FIL and unlink the partial file so we don't leave
  // junk on disk.
  if (c->upload_file_open) upload_discard(c);
  if (c->holds_body_lock) {
    g_body_stream_busy = false;
    c->holds_body_lock = false;
  }
}

// Set when conn_close had to abort a pcb. lwIP requires the callback that
// caused the abort to return ERR_ABRT (core/tcp.c, tcp_abort docs), and
// conn_close is called from deep inside the response writers, so it reports
// through this flag rather than a return value threaded through every call
// site. Each callback clears it with conn_takeAborted() on the way out.
static bool g_conn_aborted;

static bool conn_takeAborted(void) {
  bool aborted = g_conn_aborted;
  g_conn_aborted = false;
  return aborted;
}

static void conn_close(http_conn_t *c) {
  conn_release_resources(c);
  if (c->pcb != NULL) {
    struct tcp_pcb *pcb = c->pcb;
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_sent(pcb, NULL);
    tcp_poll(pcb, NULL, 0);
    tcp_err(pcb, NULL);
    // tcp_close only fails on a NULL pcb in this lwIP (ERR_MEM is deferred
    // through TF_CLOSEPEND), so the abort is unreachable today -- but if it
    // ever runs, the callback we are inside has to return ERR_ABRT.
    // With room not given back, lwIP takes the data for unread and sends a
    // reset, which can cost the client the answer.
    if (c->upload_held > 0) tcp_recved(pcb, c->upload_held);
    err_t err = tcp_close(pcb);
    if (err != ERR_OK) {
      tcp_abort(pcb);
      g_conn_aborted = true;
    }
  }
  conn_free(c);
}

// --- TCP callbacks ---

static err_t srv_accept_cb(void *arg, struct tcp_pcb *newpcb, err_t err) {
  (void)arg;
  if (err != ERR_OK || newpcb == NULL) {
    return ERR_VAL;
  }
  http_conn_t *c = conn_alloc();
  if (c == NULL) {
    DPRINTF("http_server: connection pool full, rejecting\n");
    tcp_abort(newpcb);
    return ERR_ABRT;
  }
  c->pcb = newpcb;
  conn_touch(c);
  tcp_arg(newpcb, c);
  tcp_recv(newpcb, srv_recv_cb);
  tcp_sent(newpcb, srv_sent_cb);
  tcp_poll(newpcb, srv_poll_cb, HTTP_POLL_INTERVAL);
  tcp_err(newpcb, srv_err_cb);
  return ERR_OK;
}

static err_t __not_in_flash_func(srv_recv_cb)(void *arg, struct tcp_pcb *pcb, struct pbuf *p,
                         err_t err) {
  http_conn_t *c = (http_conn_t *)arg;
  if (c == NULL) {
    // Nobody owns this pcb. Returning any other error would make lwIP keep
    // the pbuf we just freed and deliver it again (core/tcp_in.c), so abort
    // and report the abort, which is the one contract-legal way out.
    if (p != NULL) {
      pbuf_free(p);
    }
    tcp_abort(pcb);
    return ERR_ABRT;
  }
  if (err != ERR_OK || p == NULL) {
    // Peer closed or error; either way the connection is done.
    if (p != NULL) {
      pbuf_free(p);
    }
    conn_close(c);
    return conn_takeAborted() ? ERR_ABRT : ERR_OK;
  }
  conn_touch(c);
  // Account for the segment here, once. A response writer can close the
  // connection (a failed write, a FatFs error, a Runner timeout), and
  // tcp_recved() on a closed pcb touches one lwIP has already purged and
  // queued to be freed. An upload's room is given back from the main loop.
  if (c->state == HC_STREAM_UPLOAD) {
    c->upload_held = (uint16_t)(c->upload_held + p->tot_len);
  } else {
    tcp_recved(pcb, p->tot_len);
  }

  if (c->state == HC_READ_HEADERS) {
    // Only the headers go into c->hdr. Body bytes that shared this
    // segment with them stay in the pbuf and are handed to the
    // dispatcher by offset: copying them into c->hdr would drop
    // everything past HTTP_HEADER_BUF_BYTES while the tcp_recved above
    // still tells the peer they arrived.
    size_t hdr_before = c->hdr_len;
    size_t to_copy = p->tot_len;
    size_t remaining =
        (c->hdr_len < HTTP_HEADER_BUF_BYTES - 1)
            ? HTTP_HEADER_BUF_BYTES - 1 - c->hdr_len
            : 0;
    if (to_copy > remaining) {
      to_copy = remaining;
    }
    if (to_copy > 0) {
      pbuf_copy_partial(p, c->hdr + c->hdr_len, (u16_t)to_copy, 0);
      c->hdr_len += to_copy;
      c->hdr[c->hdr_len] = '\0';
    }

    char *eoh = strstr(c->hdr, "\r\n\r\n");
    if (eoh != NULL) {
      // The terminator completed in this segment, so the first body
      // byte is that many bytes into it.
      size_t header_bytes = (size_t)(eoh + 4 - c->hdr);
      size_t body_off = header_bytes - hdr_before;
      parse_and_dispatch(c, p, body_off);
    } else if (c->hdr_len >= HTTP_HEADER_BUF_BYTES - 1) {
      write_error(c, 400, "Bad Request", "bad_request", "Headers too large");
    }
    pbuf_free(p);
  } else if (c->state == HC_READ_BODY) {
    size_t need = c->content_length - c->body_received;
    size_t take = (p->tot_len < need) ? p->tot_len : need;
    size_t cap;
    if (take > 0) {
      pbuf_copy_partial(p, body_buffer(c, &cap) + c->body_received, (u16_t)take,
                        0);
      c->body_received += take;
    }
    pbuf_free(p);
    if (c->body_received >= c->content_length) {
      route(c);
    }
  } else if (c->state == HC_STREAM_UPLOAD) {
    // Drain pbuf segments straight into FatFs in <= sizeof(c->resp)
    // chunks. Once content_length bytes are written we send the
    // success response and close.
    size_t want = c->content_length - c->upload_received;
    size_t take = (p->tot_len < want) ? p->tot_len : want;
    FRESULT fr = FR_OK;
    bool written = upload_drain_pbuf(c, p, 0, take, &fr);
    pbuf_free(p);
    if (!written) {
      write_upload_error(c, fr);
      return conn_takeAborted() ? ERR_ABRT : ERR_OK;
    }
    c->upload_received += take;
    if (c->upload_received >= c->content_length) {
      upload_finish_ok(c);
    }
  } else if (c->state == HC_STREAM_LOAD) {
    // Drain the HTTP body straight into the APP_FREE chunk staging
    // buffer (byte-pair-swapped). Bytes past adv_load_total are
    // silently dropped — the cap-and-truncate decision means the
    // client may have sent more than we'll honour.
    size_t want = (size_t)(c->adv_load_total - c->adv_load_received);
    size_t take = (p->tot_len < want) ? p->tot_len : want;
    bool drained = (take == 0) || adv_load_drain_pbuf(c, p, 0, take);
    pbuf_free(p);
    if (!drained) {
      // A chunk dispatch timed out; the 504 is already written and the
      // load is over. Finishing it here would re-fire the failed chunk.
      return conn_takeAborted() ? ERR_ABRT : ERR_OK;
    }
    if (c->adv_load_received >= c->adv_load_total) {
      adv_load_finish_ok(c);
    }
  } else {
    // Already writing the response (or draining); discard any extra
    // bytes the client sent.
    pbuf_free(p);
  }
  return conn_takeAborted() ? ERR_ABRT : ERR_OK;
}

static err_t __not_in_flash_func(srv_sent_cb)(void *arg, struct tcp_pcb *pcb, u16_t len) {
  (void)pcb;
  http_conn_t *c = (http_conn_t *)arg;
  if (c == NULL) {
    return ERR_OK;
  }
  conn_touch(c);
  c->resp_sent += len;
  if (c->state == HC_WRITE_RESPONSE && c->resp_sent >= c->resp_len) {
    c->state = HC_DRAINING;
    conn_close(c);
  } else if (c->state == HC_STREAM_LISTING) {
    // Peer ack'd some bytes — keep pumping more chunks.
    stream_listing_drive(c);
  } else if (c->state == HC_STREAM_DOWNLOAD) {
    stream_download_drive(c);
  } else if (c->state == HC_STREAM_DEBUG) {
    stream_debug_drive(c);
  } else if (c->state == HC_DRAINING && c->stream_body_done) {
    // Streaming finished and the chunked terminator has now been
    // ack'd; safe to close.
    conn_close(c);
  }
  return conn_takeAborted() ? ERR_ABRT : ERR_OK;
}

static err_t srv_poll_cb(void *arg, struct tcp_pcb *pcb) {
  (void)pcb;
  http_conn_t *c = (http_conn_t *)arg;
  if (c == NULL) {
    return ERR_OK;
  }
  // /api/v1/debug/log is a long-lived `tail -f` stream — the producer
  // (m68k debug emits) can be quiet for hours. Don't sweep it on idle.
  // Try to push any bytes that may have arrived since the last drive.
  if (c->state == HC_STREAM_DEBUG) {
    stream_debug_drive(c);
    return conn_takeAborted() ? ERR_ABRT : ERR_OK;
  }
  // Anything lwIP had no room for is still owed to the client, and a writer
  // that stopped on ERR_MEM with nothing unacknowledged never gets a sent
  // callback to wake it -- poll is the only thing that can retry. Falls
  // through to the idle check below, so a peer that has really gone away is
  // still swept.
  if (c->state == HC_WRITE_RESPONSE && !c->resp_queued) {
    send_buffered_try(c);
  } else if (c->state == HC_STREAM_DOWNLOAD) {
    stream_download_drive(c);
  } else if (c->state == HC_STREAM_LISTING) {
    stream_listing_drive(c);
  }
  if (c->state == HC_FREE) {
    return conn_takeAborted() ? ERR_ABRT : ERR_OK;  // the retry closed it
  }
  uint32_t idle_ms =
      (uint32_t)to_ms_since_boot(get_absolute_time()) - c->last_activity_ms;
  if (idle_ms < HTTP_IDLE_TIMEOUT_MS) {
    return ERR_OK;
  }
  DPRINTF(
      "http_server: idle for %lu ms, closing connection (state %d, "
      "upload %lu/%lu)\n",
      (unsigned long)idle_ms, (int)c->state, (unsigned long)c->upload_received,
      (unsigned long)c->content_length);
  conn_close(c);
  return conn_takeAborted() ? ERR_ABRT : ERR_OK;
}

static void srv_err_cb(void *arg, err_t err) {
  http_conn_t *c = (http_conn_t *)arg;
  if (c != NULL) {
    // The pcb is already gone per lwIP's contract, but everything else this
    // connection holds is ours to release.
    DPRINTF("http_server: connection killed by lwIP (err %d), releasing\n",
            (int)err);
    c->pcb = NULL;
    conn_release_resources(c);
    conn_free(c);
  }
}

// --- Request parsing ---

static int strncasecmp_n(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++) {
    char ca = a[i];
    char cb = b[i];
    if (ca >= 'A' && ca <= 'Z') {
      ca = (char)(ca - 'A' + 'a');
    }
    if (cb >= 'A' && cb <= 'Z') {
      cb = (char)(cb - 'A' + 'a');
    }
    if (ca != cb) {
      return ca - cb;
    }
    if (ca == '\0') {
      return 0;
    }
  }
  return 0;
}

static hc_method_t parse_method(const char *s, size_t n) {
  if (n == 3 && memcmp(s, "GET", 3) == 0) return HM_GET;
  if (n == 4 && memcmp(s, "HEAD", 4) == 0) return HM_HEAD;
  if (n == 4 && memcmp(s, "POST", 4) == 0) return HM_POST;
  if (n == 3 && memcmp(s, "PUT", 3) == 0) return HM_PUT;
  if (n == 6 && memcmp(s, "DELETE", 6) == 0) return HM_DELETE;
  return HM_UNKNOWN;
}

// Decimal digits only, with blanks allowed after them. A length that does not
// fit in 32 bits becomes the largest that does, which is over every cap, so
// it is refused as too large instead of being taken for its low bits.
static bool parse_content_length(const char *value, size_t *length) {
  uint32_t n = 0;
  const char *p = value;
  for (; *p >= '0' && *p <= '9'; p++) {
    uint32_t digit = (uint32_t)(*p - '0');
    n = (n > (UINT32_MAX - digit) / 10u) ? UINT32_MAX : n * 10u + digit;
  }
  if (p == value) return false;
  while (*p == ' ' || *p == '\t') p++;
  *length = n;
  return *p == '\0';
}

static void parse_and_dispatch(http_conn_t *c, struct pbuf *seg,
                               size_t body_off) {
  // Request line
  char *eol = strstr(c->hdr, "\r\n");
  if (eol == NULL) {
    write_error(c, 400, "Bad Request", "bad_request", "Malformed request line");
    return;
  }
  *eol = '\0';
  char *line = c->hdr;

  char *sp1 = strchr(line, ' ');
  if (sp1 == NULL) {
    write_error(c, 400, "Bad Request", "bad_request", "Malformed request line");
    return;
  }
  *sp1 = '\0';
  c->method = parse_method(line, (size_t)(sp1 - line));

  char *uri = sp1 + 1;
  char *sp2 = strchr(uri, ' ');
  if (sp2 == NULL) {
    write_error(c, 400, "Bad Request", "bad_request", "Malformed request line");
    return;
  }
  *sp2 = '\0';

  const char *ver = sp2 + 1;
  if (strcmp(ver, "HTTP/1.1") != 0) {
    write_error(c, 400, "Bad Request", "bad_request",
                "Only HTTP/1.1 supported");
    return;
  }

  // A path or query cut to fit its buffer names a different file, and a PUT
  // or DELETE would act on that one, so refuse it rather than truncate.
  char *qmark = strchr(uri, '?');
  if (qmark != NULL) {
    *qmark = '\0';
    int qn = snprintf(c->query, sizeof(c->query), "%s", qmark + 1);
    if (qn < 0 || (size_t)qn >= sizeof(c->query)) {
      write_error(c, 414, "URI Too Long", "uri_too_long",
                  "Query string too long");
      return;
    }
  }
  int pn = snprintf(c->path, sizeof(c->path), "%s", uri);
  if (pn < 0 || (size_t)pn >= sizeof(c->path)) {
    write_error(c, 414, "URI Too Long", "uri_too_long", "URL path too long");
    return;
  }

  // Headers
  char *p = eol + 2;  // past CRLF
  while (1) {
    char *next_eol = strstr(p, "\r\n");
    if (next_eol == NULL) {
      break;
    }
    if (next_eol == p) {
      break;  // empty line — end of headers
    }
    *next_eol = '\0';

    char *colon = strchr(p, ':');
    if (colon != NULL) {
      *colon = '\0';
      const char *name = p;
      const char *value = colon + 1;
      while (*value == ' ' || *value == '\t') {
        value++;
      }

      if (strncasecmp_n(name, "Host", 5) == 0) {
        c->has_host = true;
      } else if (strncasecmp_n(name, "Transfer-Encoding", 18) == 0) {
        if (strncasecmp_n(value, "chunked", 8) == 0) {
          c->has_chunked_te = true;
        }
      } else if (strncasecmp_n(name, "Content-Length", 15) == 0) {
        // A second one is refused too: which of them the body follows
        // cannot be known.
        if (c->has_content_length ||
            !parse_content_length(value, &c->content_length)) {
          c->content_length_invalid = true;
        }
        c->has_content_length = true;
      } else if (strncasecmp_n(name, "Content-Type", 13) == 0) {
        // Match the media-type prefix; ignore any "; charset=..." tail.
        if (strncasecmp_n(value, "application/json", 16) == 0) {
          c->content_type_json = true;
        }
      } else if (strncasecmp_n(name, "Range", 6) == 0) {
        // Forms: "bytes=N-M" / "bytes=N-" / "bytes=-N". A comma in
        // the value means a multi-range request, which we reject as
        // 416 at handler time.
        c->has_range = true;
        c->range_invalid = false;
        c->range_start = 0;
        c->range_end_inclusive = 0xFFFFFFFFu;
        c->range_suffix = false;
        if (strncasecmp_n(value, "bytes=", 6) != 0) {
          c->range_invalid = true;
        } else {
          const char *p2 = value + 6;
          if (strchr(p2, ',') != NULL) {
            c->range_invalid = true;
          } else if (*p2 == '-') {
            // Suffix form: last N bytes.
            c->range_suffix = true;
            c->range_start = (uint32_t)atoi(p2 + 1);
            if (c->range_start == 0) c->range_invalid = true;
          } else {
            // Closed or open-ended form.
            c->range_start = (uint32_t)atoi(p2);
            const char *dash = strchr(p2, '-');
            if (dash == NULL) {
              c->range_invalid = true;
            } else if (dash[1] == '\0') {
              // bytes=N- → open ended.
              c->range_end_inclusive = 0xFFFFFFFFu;
            } else {
              c->range_end_inclusive = (uint32_t)atoi(dash + 1);
            }
          }
        }
      }
    }

    p = next_eol + 2;
  }

  // Cross-cutting validation
  if (!c->has_host) {
    write_error(c, 400, "Bad Request", "bad_request", "Missing Host header");
    return;
  }
  if (c->has_chunked_te) {
    write_error(c, 411, "Length Required", "length_required",
                "chunked transfer-encoding not supported; send Content-Length");
    return;
  }
  if (c->content_length_invalid) {
    write_error(c, 400, "Bad Request", "bad_request",
                "Content-Length must be one number");
    return;
  }
  if (c->method == HM_UNKNOWN) {
    write_error(c, 405, "Method Not Allowed", "method_not_allowed",
                "Unknown HTTP method");
    return;
  }

  c->is_head = (c->method == HM_HEAD);

  // Body bytes that fell after the headers in the same TCP segment are
  // still in the pbuf at body_off. Used both by the streaming paths
  // (which drain them straight to their destination) and by the
  // generic JSON-body path (which buffers them into c->body).
  size_t body_leftover =
      (seg != NULL && seg->tot_len > body_off) ? seg->tot_len - body_off : 0;

  // Special-case PUT-on-/api/v1/gemdrive/files/ for streaming upload — it
  // bypasses the small JSON-body buffer (which has a 256-byte cap)
  // and writes directly into FatFs as bytes arrive.
  static const char files_prefix[] = "/api/v1/gemdrive/files/";
  static const size_t files_prefix_len = sizeof(files_prefix) - 1;
  if (c->method == HM_PUT &&
      strncmp(c->path, files_prefix, files_prefix_len) == 0) {
    size_t leftover = body_leftover;
    if (leftover > c->content_length) leftover = c->content_length;
    if (!handle_file_upload_init(c, seg, body_off, leftover)) {
      return;  // upload_init already wrote the error response
    }
    if (c->upload_received >= c->content_length) {
      // Whole body already in the first segment (or Content-Length 0).
      upload_finish_ok(c);
      return;
    }
    c->state = HC_STREAM_UPLOAD;
    return;
  }

  // Special-case POST /api/v1/runner/adv/load — same reason: bodies
  // can be megabytes, much bigger than HTTP_REQUEST_BODY_BUF_BYTES.
  // We drain straight into APP_FREE in 8 KB chunks and dispatch each
  // chunk to the m68k VBL ISR via RUNNER_ADV_CMD_LOAD_CHUNK.
  if (c->method == HM_POST &&
      strcmp(c->path, "/api/v1/runner/adv/load") == 0) {
    size_t leftover = body_leftover;
    if (leftover > c->content_length) leftover = c->content_length;
    if (!handle_runner_adv_load_init(c, seg, body_off, leftover)) {
      return;  // init wrote the error response
    }
    if (c->adv_load_received >= c->adv_load_total) {
      adv_load_finish_ok(c);
      return;
    }
    c->state = HC_STREAM_LOAD;
    return;
  }

  // For body-bearing methods (POST, PUT) with Content-Length > 0, peel
  // any leftover bytes from the header buffer that fell after
  // \r\n\r\n into the body buffer, then transition to HC_READ_BODY
  // (or dispatch immediately if the entire body was already in the
  // first segment).
  bool body_bearing = (c->method == HM_POST) || (c->method == HM_PUT);
  if (body_bearing && c->content_length > 0) {
    size_t cap;
    char *body = body_buffer(c, &cap);
    if (c->content_length > cap) {
      write_error(c, 413, "Payload Too Large", "payload_too_large",
                  "Body too large for this route");
      return;
    }
    size_t leftover = body_leftover;
    if (leftover > c->content_length) leftover = c->content_length;
    if (leftover > 0) {
      pbuf_copy_partial(seg, body, (u16_t)leftover, (u16_t)body_off);
      c->body_received = leftover;
    }
    if (c->body_received >= c->content_length) {
      route(c);
      return;
    }
    c->state = HC_READ_BODY;
    return;
  }

  route(c);
}

// --- URL decoding + query parsing ---

static int hex_digit(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Decode percent-encoding in `src` into `dst`. Treats '+' as literal
// (we don't accept form-encoded query strings as space-encoded).
// Returns false on bad encoding, NUL byte in result, or buffer
// overflow.
static bool url_decode(const char *src, char *dst, size_t dst_cap) {
  size_t out = 0;
  while (*src != '\0') {
    if (out + 1 >= dst_cap) return false;
    char c = *src++;
    if (c == '%') {
      int hi = hex_digit((unsigned char)*src);
      if (hi < 0) return false;
      src++;
      int lo = hex_digit((unsigned char)*src);
      if (lo < 0) return false;
      src++;
      int v = (hi << 4) | lo;
      if (v == 0) return false;  // NUL not allowed in paths
      dst[out++] = (char)v;
    } else {
      dst[out++] = c;
    }
  }
  dst[out] = '\0';
  return true;
}

// Find `key` in a URL-encoded query string `?a=1&b=2&...`. Writes the
// URL-decoded value into `out`. Returns true on hit (even when value
// is empty), false if key not present or buffer would overflow.
static bool query_get(const char *query, const char *key, char *out,
                      size_t out_cap) {
  size_t key_len = strlen(key);
  const char *p = query;
  while (*p != '\0') {
    const char *amp = strchr(p, '&');
    const char *eq = strchr(p, '=');
    const char *seg_end = (amp != NULL) ? amp : (p + strlen(p));
    if (eq != NULL && eq < seg_end && (size_t)(eq - p) == key_len &&
        memcmp(p, key, key_len) == 0) {
      // Decode value [eq+1 .. seg_end).
      char tmp[HTTP_QUERY_BUF_BYTES];
      size_t v_len = (size_t)(seg_end - (eq + 1));
      if (v_len >= sizeof(tmp)) return false;
      memcpy(tmp, eq + 1, v_len);
      tmp[v_len] = '\0';
      return url_decode(tmp, out, out_cap);
    }
    if (amp == NULL) break;
    p = amp + 1;
  }
  return false;
}

// Whether `key` appears in the query at all, with or without a value that
// query_get() can decode: a caller that changes behaviour on a key's presence
// must not take an undecodable value for an absent key.
static bool query_has(const char *query, const char *key) {
  size_t key_len = strlen(key);
  const char *p = query;
  while (*p != '\0') {
    const char *amp = strchr(p, '&');
    const char *seg_end = (amp != NULL) ? amp : (p + strlen(p));
    if ((size_t)(seg_end - p) >= key_len && memcmp(p, key, key_len) == 0 &&
        (p[key_len] == '=' || p + key_len == seg_end)) {
      return true;
    }
    if (amp == NULL) break;
    p = amp + 1;
  }
  return false;
}

// --- Path normalisation and jailing ---

// Reads gconfig PARAM_HOSTNAME (used for the API's mDNS name); we
// don't actually need it here but the GEMDRIVE_FOLDER lookup is the
// real prize.
static const char *get_gemdrive_folder(void) {
  SettingsConfigEntry *entry =
      settings_find_entry(aconfig_getContext(), ACONFIG_PARAM_GEMDRIVE_FOLDER);
  if (entry == NULL || entry->value[0] == '\0') return "/devops";
  return entry->value;
}

// Normalise `rel` (already URL-decoded) into `out` as a forward-slash-
// separated relative path with leading slash. Collapses "//" and "/.",
// strips trailing "/". Rejects "..", non-ASCII, and control chars.
// Result is always "/" or "/foo[/bar...]" — never empty.
//
// '\' separates segments exactly like '/'. FatFs treats it as a separator
// too and follows "..", so splitting on '/' alone let "\.." through to
// FatFs and out of the GEMDRIVE folder. It also keeps the ST's own form
// (`GAMES\ARKANOID`) working, and the result never contains a '\'.
typedef enum {
  NORM_OK = 0,
  NORM_BAD_PATH,
  NORM_TOO_LONG,
} norm_status_t;

static norm_status_t normalize_rel(const char *rel, char *out,
                                   size_t out_cap) {
  if (out_cap < 2) return NORM_TOO_LONG;
  out[0] = '/';
  out[1] = '\0';
  if (rel == NULL || rel[0] == '\0' || strcmp(rel, "/") == 0) {
    return NORM_OK;
  }
  if (out_cap < 2) return NORM_TOO_LONG;

  size_t i = 0;
  size_t out_len = 0;
  out[0] = '\0';

  // Skip a single leading slash (we always re-emit one).
  if (rel[i] == '/' || rel[i] == '\\') i++;

  while (rel[i] != '\0') {
    // Find next segment end.
    size_t seg_start = i;
    while (rel[i] != '\0' && rel[i] != '/' && rel[i] != '\\') {
      char ch = rel[i];
      if ((unsigned char)ch < 0x20 || (unsigned char)ch >= 0x80) {
        return NORM_BAD_PATH;
      }
      i++;
    }
    size_t seg_len = i - seg_start;
    if (seg_len == 0) {
      // Repeated slash; skip.
    } else if (seg_len == 1 && rel[seg_start] == '.') {
      // "." segment; skip.
    } else if (seg_len == 2 && rel[seg_start] == '.' &&
               rel[seg_start + 1] == '.') {
      return NORM_BAD_PATH;  // ".." escapes the root.
    } else {
      if (out_len + 1 + seg_len + 1 > out_cap) return NORM_TOO_LONG;
      out[out_len++] = '/';
      // FAT 8.3 names are stored uppercase. Case-fold ASCII letters
      // here so every FatFs call (mkdir / unlink / rename / stat /
      // open) goes through with the canonical uppercase form. Names
      // pre-existing on disk in mixed case still match because LFN
      // matching is case-insensitive.
      for (size_t k = 0; k < seg_len; k++) {
        char ch = rel[seg_start + k];
        if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
        out[out_len++] = ch;
      }
      out[out_len] = '\0';
    }
    if (rel[i] == '/' || rel[i] == '\\') i++;
  }

  if (out_len == 0) {
    out[0] = '/';
    out[1] = '\0';
  }
  return NORM_OK;
}

// Build absolute on-disk path: GEMDRIVE_FOLDER + normalised rel.
// rel can be NULL/empty (treated as "/").
static norm_status_t resolve_jail(const char *rel, char *out,
                                  size_t out_cap) {
  char norm[HTTP_PATH_BUF_BYTES];
  norm_status_t s = normalize_rel(rel, norm, sizeof(norm));
  if (s != NORM_OK) return s;

  const char *root = get_gemdrive_folder();
  size_t root_len = strlen(root);
  size_t norm_len = strlen(norm);

  // GEMDRIVE_FOLDER is expected to be "/foo" (no trailing slash). If
  // norm is just "/", drop the duplicate slash to yield exactly the
  // root.
  if (norm_len == 1) {
    if (root_len + 1 > out_cap) return NORM_TOO_LONG;
    memcpy(out, root, root_len + 1);
    return NORM_OK;
  }
  if (root_len + norm_len + 1 > out_cap) return NORM_TOO_LONG;
  memcpy(out, root, root_len);
  memcpy(out + root_len, norm, norm_len + 1);
  return NORM_OK;
}

// --- 8.3 filename validation ---

// Returns true iff `c` is in the FAT 8.3 illegal-character set. We
// accept the strict set: control chars, the ten classic separators
// the FAT spec calls out, and a few extras that DOS/Windows
// historically rejected ('+', ',', ';', '=', '[', ']'). Lower-case
// letters are allowed at validation time and case-folded by FatFs;
// our jail returns the canonical uppercase form to clients.
static bool fat_illegal_char(unsigned char ch) {
  if (ch < 0x20) return true;
  if (ch >= 0x80) return true;
  static const char banned[] = "\"*/:<>?\\|+,;=[]";
  for (const char *q = banned; *q != '\0'; q++) {
    if (ch == (unsigned char)*q) return true;
  }
  return false;
}

// Validate the LAST segment of a normalised relative path against
// FAT 8.3 (stem ≤ 8, ext ≤ 3, illegal chars rejected). On success
// returns NORM_OK; on stem/ext length violation returns NORM_TOO_LONG
// (caller maps to name_too_long); on illegal-char or empty/dot-only
// names returns NORM_BAD_PATH (caller maps to bad_path).
//
// `norm` is the leading-slash form produced by normalize_rel (e.g.
// "/foo/bar.txt"). This function only inspects the segment after the
// last '/'.
static norm_status_t validate_8_3_last(const char *norm) {
  const char *last_slash = strrchr(norm, '/');
  const char *seg = (last_slash != NULL) ? last_slash + 1 : norm;
  size_t seg_len = strlen(seg);
  if (seg_len == 0) return NORM_BAD_PATH;
  if (seg[0] == '.' || seg[0] == ' ') return NORM_BAD_PATH;
  if (seg[seg_len - 1] == ' ' || seg[seg_len - 1] == '.') {
    return NORM_BAD_PATH;
  }

  // Walk the segment counting stem and ext lengths, with at most one
  // dot allowed.
  size_t stem_len = 0;
  size_t ext_len = 0;
  bool seen_dot = false;
  for (size_t i = 0; i < seg_len; i++) {
    unsigned char ch = (unsigned char)seg[i];
    if (ch == '.') {
      if (seen_dot) return NORM_BAD_PATH;  // multiple dots
      seen_dot = true;
      continue;
    }
    if (fat_illegal_char(ch)) return NORM_BAD_PATH;
    if (!seen_dot) {
      stem_len++;
    } else {
      ext_len++;
    }
  }
  if (stem_len == 0) return NORM_BAD_PATH;     // ".ext"-style
  if (stem_len > 8) return NORM_TOO_LONG;
  if (ext_len > 3) return NORM_TOO_LONG;
  return NORM_OK;
}

// --- Tiny JSON {"key":"value"} extractor ---
//
// Hand-rolled per the locked decision: scoped to flat string-valued
// objects, no arrays, no numbers, no Unicode escapes. Tolerates
// whitespace and recognises \", \\ and \/ within string values. Used
// by rename routes to read the `to` field and nothing else.

typedef enum {
  JSON_OK = 0,
  JSON_BAD,           // malformed (return as bad_json)
  JSON_KEY_MISSING,   // syntactically valid but key absent / not a string
} json_status_t;

static const char *skip_ws(const char *p, const char *end) {
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
    p++;
  }
  return p;
}

static json_status_t json_extract_string(const char *body, size_t body_len,
                                         const char *key, char *out,
                                         size_t out_cap) {
  const char *p = body;
  const char *end = body + body_len;
  size_t key_len = strlen(key);

  p = skip_ws(p, end);
  if (p >= end || *p != '{') return JSON_BAD;
  p++;

  while (1) {
    p = skip_ws(p, end);
    if (p >= end) return JSON_BAD;
    if (*p == '}') return JSON_KEY_MISSING;
    if (*p != '"') return JSON_BAD;
    p++;

    // Read key.
    const char *key_start = p;
    while (p < end && *p != '"') {
      if (*p == '\\') p++;  // skip escape
      if (p < end) p++;
    }
    if (p >= end || *p != '"') return JSON_BAD;
    size_t this_key_len = (size_t)(p - key_start);
    bool key_match = (this_key_len == key_len) &&
                     (memcmp(key_start, key, key_len) == 0);
    p++;  // past closing quote

    p = skip_ws(p, end);
    if (p >= end || *p != ':') return JSON_BAD;
    p++;
    p = skip_ws(p, end);

    // Value: only string values supported. A non-string value on the
    // sought key is unprocessable; on an unsought key we still need
    // to skip it.
    if (p >= end) return JSON_BAD;
    if (*p != '"') {
      if (key_match) return JSON_KEY_MISSING;
      // Skip a primitive-or-object value crudely.
      int depth = 0;
      bool started = false;
      while (p < end) {
        char ch = *p;
        if (ch == '{' || ch == '[') {
          depth++;
          started = true;
        } else if (ch == '}' || ch == ']') {
          if (depth == 0) break;
          depth--;
        } else if (depth == 0 && (ch == ',' || ch == '\r' || ch == '\n')) {
          break;
        }
        p++;
        if (started && depth == 0) break;
      }
    } else {
      p++;  // opening quote
      // Read value (with escape handling).
      size_t out_off = 0;
      while (p < end && *p != '"') {
        char ch = *p;
        if (ch == '\\' && (p + 1) < end) {
          p++;
          char esc = *p;
          if (esc == '"' || esc == '\\' || esc == '/') {
            ch = esc;
          } else if (esc == 'n') {
            ch = '\n';
          } else if (esc == 't') {
            ch = '\t';
          } else if (esc == 'r') {
            ch = '\r';
          } else {
            return JSON_BAD;
          }
        }
        if (key_match) {
          if (out_off + 1 >= out_cap) return JSON_BAD;
          out[out_off++] = ch;
        }
        p++;
      }
      if (p >= end || *p != '"') return JSON_BAD;
      p++;
      if (key_match) {
        out[out_off] = '\0';
        return JSON_OK;
      }
    }

    p = skip_ws(p, end);
    if (p >= end) return JSON_BAD;
    if (*p == ',') {
      p++;
      continue;
    }
    if (*p == '}') {
      return JSON_KEY_MISSING;
    }
    return JSON_BAD;
  }
}

// FAT date+time → ISO-8601 "YYYY-MM-DDTHH:MM:SS". Returns false if
// the date field is zero (FatFs uses 0 for "no date set") so the
// caller can emit `null`.
static bool fat_to_iso8601(WORD fdate, WORD ftime, char *out,
                           size_t out_cap) {
  if (fdate == 0) return false;
  unsigned year = 1980u + ((fdate >> 9) & 0x7F);
  unsigned month = (fdate >> 5) & 0x0F;
  unsigned day = fdate & 0x1F;
  unsigned hour = (ftime >> 11) & 0x1F;
  unsigned minute = (ftime >> 5) & 0x3F;
  unsigned second = (ftime & 0x1F) * 2;
  int n = snprintf(out, out_cap, "%04u-%02u-%02uT%02u:%02u:%02u", year,
                   month, day, hour, minute, second);
  return (n > 0 && (size_t)n < out_cap);
}

// --- Route handlers ---

static void handle_ping(http_conn_t *c) {
  uint64_t uptime_us =
      (uint64_t)absolute_time_diff_us(g_boot_time, get_absolute_time());
  uint64_t uptime_s = uptime_us / 1000000ULL;
  char body[160];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"version\":\"%s\",\"uptime_s\":%llu}\n",
                   RELEASE_VERSION, (unsigned long long)uptime_s);
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

static const char *fat_type_name(BYTE fs_type) {
  switch (fs_type) {
    case FS_FAT12: return "FAT12";
    case FS_FAT16: return "FAT16";
    case FS_FAT32: return "FAT32";
    case FS_EXFAT: return "EXFAT";
    default: return "UNKNOWN";
  }
}

static void handle_volume(http_conn_t *c) {
  FATFS *fs = NULL;
  DWORD free_clusters = 0;
  FRESULT res = f_getfree("", &free_clusters, &fs);
  if (res != FR_OK || fs == NULL) {
    DPRINTF("http_server: /volume f_getfree failed (%d)\n", (int)res);
    write_fs_error(c, res, "f_getfree failed");
    return;
  }
  uint64_t bytes_per_sector =
#if FF_MAX_SS == FF_MIN_SS
      (uint64_t)FF_MIN_SS;
#else
      (uint64_t)fs->ssize;
#endif
  uint64_t cluster_bytes = (uint64_t)fs->csize * bytes_per_sector;
  uint64_t total_bytes = (uint64_t)(fs->n_fatent - 2) * cluster_bytes;
  uint64_t free_bytes = (uint64_t)free_clusters * cluster_bytes;
  char body[200];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"total_b\":%llu,\"free_b\":%llu,"
                   "\"fs_type\":\"%s\"}\n",
                   (unsigned long long)total_bytes,
                   (unsigned long long)free_bytes, fat_type_name(fs->fs_type));
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

static const char *runner_last_command_str(runner_last_command_t cmd) {
  switch (cmd) {
    case RUNNER_LAST_RESET: return "RESET";
    case RUNNER_LAST_EXECUTE: return "EXECUTE";
    case RUNNER_LAST_CD: return "CD";
    case RUNNER_LAST_RES: return "RES";
    case RUNNER_LAST_MEMINFO: return "MEMINFO";
    case RUNNER_LAST_JUMP: return "JUMP";
    case RUNNER_LAST_LOAD: return "LOAD";
    case RUNNER_LAST_PEXEC_LOAD: return "PEXEC_LOAD";
    case RUNNER_LAST_PEXEC_EXEC: return "PEXEC_EXEC";
    case RUNNER_LAST_PEXEC_UNLOAD: return "PEXEC_UNLOAD";
    default: return NULL;  // RUNNER_LAST_NONE → JSON null
  }
}

// GET /api/v1/runner —
//
// Reports whether the user picked Runner mode at boot (the cmdRunner
// menu handler flips emul_isRunnerActive() the moment it sends
// DISPLAY_COMMAND_START_RUNNER) and the most-recent Runner command
// the RP submitted.
//
// The active flag is owned RP-side because the m68k Runner cannot
// write to the cartridge address space (read-only ROM emulation),
// so an m68k → RP handshake via the shared region is impossible.
//
// busy / cwd / exit-code fields are populated as RUNNER_EXECUTE / CD
// commands land.
static void handle_runner_status(http_conn_t *c) {
  bool active = emul_isRunnerActive();
  bool tsr = emul_isRunnerTsrMode();
  bool accessory = emul_isRunnerAccessoryAttached();
  bool busy = emul_isRunnerBusy();
  const char *last_cmd = runner_last_command_str(emul_getRunnerLastCommand());
  const char *last_path = emul_getRunnerLastPath();
  const char *cwd = emul_getRunnerCwd();
  int32_t exit_code = 0;
  bool has_exit = emul_getRunnerLastExitCode(&exit_code);
  int32_t cd_errno = 0;
  bool has_cd_errno = emul_getRunnerLastCdErrno(&cd_errno);
  int32_t res_errno = 0;
  bool has_res_errno = emul_getRunnerLastResErrno(&res_errno);

  char last_started_buf[24];
  char last_finished_buf[24];
  if (last_cmd != NULL) {
    snprintf(last_started_buf, sizeof(last_started_buf), "%lu",
             (unsigned long)emul_getRunnerLastStartedMs());
    uint32_t finished = emul_getRunnerLastFinishedMs();
    if (finished == 0) {
      snprintf(last_finished_buf, sizeof(last_finished_buf), "null");
    } else {
      snprintf(last_finished_buf, sizeof(last_finished_buf), "%lu",
               (unsigned long)finished);
    }
  } else {
    snprintf(last_started_buf, sizeof(last_started_buf), "null");
    snprintf(last_finished_buf, sizeof(last_finished_buf), "null");
  }

  char last_exit_buf[24];
  if (has_exit) {
    snprintf(last_exit_buf, sizeof(last_exit_buf), "%ld", (long)exit_code);
  } else {
    snprintf(last_exit_buf, sizeof(last_exit_buf), "null");
  }

  char last_cd_errno_buf[24];
  if (has_cd_errno) {
    snprintf(last_cd_errno_buf, sizeof(last_cd_errno_buf), "%ld",
             (long)cd_errno);
  } else {
    snprintf(last_cd_errno_buf, sizeof(last_cd_errno_buf), "null");
  }

  char last_res_errno_buf[24];
  if (has_res_errno) {
    snprintf(last_res_errno_buf, sizeof(last_res_errno_buf), "%ld",
             (long)res_errno);
  } else {
    snprintf(last_res_errno_buf, sizeof(last_res_errno_buf), "null");
  }

  // Pexec load+exec split state.
  int32_t pending_basepage = emul_getRunnerPendingBasepage();
  int32_t load_errno = 0;
  bool has_load_errno = emul_getRunnerLastLoadErrno(&load_errno);
  char loaded_basepage_buf[24];
  if (pending_basepage != 0) {
    snprintf(loaded_basepage_buf, sizeof(loaded_basepage_buf), "%ld",
             (long)pending_basepage);
  } else {
    snprintf(loaded_basepage_buf, sizeof(loaded_basepage_buf), "null");
  }
  char last_load_errno_buf[24];
  if (has_load_errno) {
    snprintf(last_load_errno_buf, sizeof(last_load_errno_buf), "%ld",
             (long)load_errno);
  } else {
    snprintf(last_load_errno_buf, sizeof(last_load_errno_buf), "null");
  }

  static char body[704];
  int n = snprintf(
      body, sizeof(body),
      "{\"ok\":true,\"active\":%s,\"tsr\":%s,\"accessory\":%s,"
      "\"busy\":%s,\"cwd\":\"%s\","
      "\"last_command\":%s%s%s,"
      "\"last_path\":%s%s%s,"
      "\"last_exit_code\":%s,"
      "\"last_cd_errno\":%s,"
      "\"last_res_errno\":%s,"
      "\"loaded_basepage\":%s,"
      "\"last_load_errno\":%s,"
      "\"last_started_at_ms\":%s,\"last_finished_at_ms\":%s}\n",
      active ? "true" : "false",
      tsr ? "true" : "false",
      accessory ? "true" : "false",
      busy ? "true" : "false",
      (cwd != NULL) ? cwd : "",
      (last_cmd != NULL) ? "\"" : "",
      (last_cmd != NULL) ? last_cmd : "null",
      (last_cmd != NULL) ? "\"" : "",
      (last_path != NULL && last_path[0] != '\0') ? "\"" : "",
      (last_path != NULL && last_path[0] != '\0') ? last_path : "null",
      (last_path != NULL && last_path[0] != '\0') ? "\"" : "",
      last_exit_buf,
      last_cd_errno_buf,
      last_res_errno_buf,
      loaded_basepage_buf,
      last_load_errno_buf,
      last_started_buf, last_finished_buf);
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// Forward decls for path-resolution helpers defined further down
// (with the file-mutation handlers from S3-S4).
static void write_path_error(http_conn_t *c, norm_status_t s);
// Defined further down with the other byte-pair-swapped APP_FREE
// writers; forward-decl'd here so handle_runner_exec
// can stage the cached basepage before the runner_write_rez block.
static void runner_write_u32(uint32_t offset, uint32_t value);
static norm_status_t resolve_pair(const char *url_rel, char *norm,
                                  size_t norm_cap, char *abs,
                                  size_t abs_cap);
static bool finfo_is_dir(const FILINFO *info);

// If `input` doesn't start with '/' it's interpreted as relative to
// the Runner's current cwd. Compose "<cwd>/<input>"
// into `out`. Absolute paths and paths with no cwd in effect are
// copied verbatim. Returns true on success, false if the resolved
// string would overflow `out_cap`.
static bool runner_resolve_relative(const char *input,
                                                          char *out,
                                                          size_t out_cap) {
  if (input == NULL || out == NULL || out_cap == 0) return false;
  size_t in_len = strlen(input);
  // A leading '\' is absolute too: the m68k gets the path as typed, and
  // GEMDOS reads `\GAMES` as the drive root's GAMES, not the cwd's.
  if (input[0] == '/' || input[0] == '\\') {
    if (in_len + 1 > out_cap) return false;
    memcpy(out, input, in_len + 1);
    return true;
  }
  const char *cwd = emul_getRunnerCwd();
  if (cwd == NULL || cwd[0] == '\0' || strcmp(cwd, "/") == 0) {
    // No cwd (or cwd == root) → treat as root-relative.
    if (1 + in_len + 1 > out_cap) return false;
    out[0] = '/';
    memcpy(out + 1, input, in_len + 1);
    return true;
  }
  size_t cwd_len = strlen(cwd);
  bool need_sep = (cwd[cwd_len - 1] != '/');
  size_t total = cwd_len + (need_sep ? 1 : 0) + in_len + 1;
  if (total > out_cap) return false;
  memcpy(out, cwd, cwd_len);
  size_t pos = cwd_len;
  if (need_sep) out[pos++] = '/';
  memcpy(out + pos, input, in_len + 1);
  return true;
}

// Runner sub-region writers. m68k can only READ the cartridge area;
// the RP populates path / cmdline buffers in APP_FREE so the m68k
// Runner can dereference them directly when it runs Pexec.
static uintptr_t runner_app_free_address(void) {
  return (uintptr_t)&__rom_in_ram_start__ + CHANDLER_APP_FREE_OFFSET;
}

// Byte-pair-swapped write into the cartridge mirror. The bus
// emulator presents 16-bit words to the m68k in BE order, so RP
// little-endian byte-storage at offset 0,1 appears at m68k addr+1,+0
// for byte reads. We pre-swap each pair so the m68k's byte reads
// land in the right order. Same idea as writeAppFreeBytesSwapped in
// gemdrive.c.
static void runner_memcpy_swapped(uint8_t *dst,
                                                       const char *src,
                                                       size_t n) {
  for (size_t i = 0; i < n; i++) {
    dst[i ^ 1u] = (uint8_t)src[i];
  }
}

static void runner_write_path(const char *path) {
  uint8_t *dst = (uint8_t *)(runner_app_free_address() + RUNNER_PATH_OFFSET);
  size_t n = strlen(path);
  if (n >= RUNNER_PATH_LEN - 1) n = RUNNER_PATH_LEN - 2;
  // Zero the buffer first so any stale bytes don't leak through.
  memset(dst, 0, RUNNER_PATH_LEN);
  runner_memcpy_swapped(dst, path, n);
  // NUL terminator at swapped offset for the (n)th byte.
  dst[n ^ 1u] = '\0';
}

// TOS Pexec cmdline format: <u8 length><bytes...>, no NUL. The
// length byte is BYTE 0; the m68k passes a pointer to this buffer
// straight to GEMDOS Pexec. Same byte-pair swap as the path.
static void runner_write_cmdline(const char *cmdline) {
  uint8_t *dst =
      (uint8_t *)(runner_app_free_address() + RUNNER_CMDLINE_OFFSET);
  size_t n = strlen(cmdline);
  if (n > 127) n = 127;
  memset(dst, 0, RUNNER_CMDLINE_LEN);
  // Length byte at logical offset 0 → swapped offset 1.
  dst[1] = (uint8_t)n;
  // Payload bytes at logical offsets 1..n → each XOR'd with 1.
  for (size_t i = 0; i < n; i++) {
    dst[(1 + i) ^ 1u] = (uint8_t)cmdline[i];
  }
}

// The Runner's preconditions, one helper each, so every handler refuses with
// the same code and words. Each writes the error and returns false.
static bool runner_require_active(http_conn_t *c) {
  if (emul_isRunnerActive()) return true;
  write_error(c, 409, "Conflict", "runner_inactive",
              "Runner is not active; boot via [U], or [G] with the "
              "GEMDRIVE Runner on");
  return false;
}

// In TSR mode the foreground Runner commands are served by DEVOPS.ACC,
// which GEM only starts once the ST has booted to the desktop. Until it
// reports in there is nothing on the ST to pick a command up.
static bool runner_require_accessory(http_conn_t *c) {
  if (!emul_isRunnerTsrMode() || emul_isRunnerAccessoryAttached()) {
    return true;
  }
  write_error(c, 409, "Conflict", "accessory_not_loaded",
              "GEMDRIVE Runner: DEVOPS.ACC has not reported in yet; GEM "
              "starts it once the ST reaches the desktop");
  return false;
}

// From `runner reset` until the Runner's HELLO. The reset waits in the
// sentinel for the hook to take it, and a command written there in that time
// replaced it: the reset never happened, or it did and the command was lost.
static bool runner_require_not_restarting(http_conn_t *c) {
  if (!emul_isRunnerRestarting()) return true;
  write_error(c, 503, "Service Unavailable", "busy",
              "Runner is restarting after a reset");
  return false;
}

static bool runner_require_idle(http_conn_t *c) {
  if (!emul_isRunnerBusy()) return true;
  write_error(c, 503, "Service Unavailable", "busy",
              "Runner is busy with another command");
  return false;
}

// Every foreground command: a Runner, something on the ST to serve the
// command, and no other command in flight.
static bool runner_require_foreground(http_conn_t *c) {
  return runner_require_active(c) && runner_require_not_restarting(c) &&
         runner_require_accessory(c) && runner_require_idle(c);
}

// An Advanced Runner command, keeping a foreground command it replaces in
// the sentinel, to be put back when it is answered (runner.c).
static void runner_send_adv(uint32_t command) {
  emul_recordRunnerAdvSent(
      READ_AND_SWAP_LONGWORD(display_getCommandAddress(), 0));
  SEND_COMMAND_TO_DISPLAY(command);
}

// A synchronous command that timed out is still in the sentinel, and the
// ST would run it whenever it next looks: in TSR mode, as soon as the
// accessory gets a turn again. Withdraw it, unless an Advanced Runner
// command has replaced it since. If the ST picked it up just before, its
// late reply still updates the state.
static void runner_withdraw_command(uint32_t command) {
  if (READ_AND_SWAP_LONGWORD(display_getCommandAddress(), 0) == command) {
    SEND_COMMAND_TO_DISPLAY(0);
  }
}

// POST /api/v1/runner/run —
//
// JSON body: {"path": "<rel>", "cmdline": "<≤127>"}.
// Validates active + not busy + path jailed under GEMDRIVE_FOLDER +
// path exists + cmdline ≤127 chars. Writes path + cmdline into the
// Runner sub-region of APP_FREE so the m68k can read them, marks
// the Runner busy, fires RUNNER_CMD_EXECUTE on the cartridge
// sentinel. The m68k's Pexec result is reported asynchronously via
// the chandler RUNNER_CMD_DONE_EXECUTE callback (runner.c).
static void handle_runner_run(http_conn_t *c) {
  if (!runner_require_foreground(c)) return;
  if (c->content_length == 0) {
    write_error(c, 411, "Length Required", "length_required",
                "JSON body required");
    return;
  }
  if (!c->content_type_json) {
    write_error(c, 415, "Unsupported Media Type", "unsupported_media",
                "Content-Type must be application/json");
    return;
  }

  static char path[RUNNER_PATH_LEN];
  json_status_t js = json_extract_string(c->body, c->body_received, "path",
                                         path, sizeof(path));
  if (js == JSON_BAD) {
    write_error(c, 422, "Unprocessable Entity", "bad_json",
                "Malformed JSON body");
    return;
  }
  if (js != JSON_OK) {
    write_error(c, 422, "Unprocessable Entity", "unprocessable",
                "Missing or non-string `path` field");
    return;
  }

  char cmdline[128] = {0};
  js = json_extract_string(c->body, c->body_received, "cmdline", cmdline,
                           sizeof(cmdline));
  if (js == JSON_BAD) {
    write_error(c, 422, "Unprocessable Entity", "bad_json",
                "Malformed JSON body");
    return;
  }
  // cmdline missing is fine — empty string by default.
  if (js != JSON_OK) {
    cmdline[0] = '\0';
  }
  if (strlen(cmdline) > 127) {
    write_error(c, 400, "Bad Request", "bad_request",
                "cmdline exceeds 127 chars");
    return;
  }

  // For server-side validation: resolve relative paths against the
  // Runner's cwd so we can jail-check + f_stat the right file. The
  // rebased form is *only* used for validation — the path written
  // for the m68k stays in user-supplied form (see below) so a bare
  // filename gets resolved by GEMDOS against the m68k's TOS cwd
  // (which the previous Dsetpath kept in sync with our cwd mirror).
  static char rebased[RUNNER_PATH_LEN];
  if (!runner_resolve_relative(path, rebased, sizeof(rebased))) {
    write_error(c, 400, "Bad Request", "name_too_long",
                "Path too long after cwd resolution");
    return;
  }
  static char norm[HTTP_PATH_BUF_BYTES];
  static char abs_path[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(rebased, norm, sizeof(norm), abs_path,
                                 sizeof(abs_path));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  if (strcmp(norm, "/") == 0) {
    write_error(c, 400, "Bad Request", "bad_path",
                "Cannot execute root");
    return;
  }
  FILINFO info;
  FRESULT fr = f_stat(abs_path, &info);
  if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found", "Program file not found");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_stat failed");
    return;
  }
  if (finfo_is_dir(&info)) {
    write_error(c, 404, "Not Found", "is_directory",
                "Path is a directory; cannot execute");
    return;
  }

  // Pass the user-supplied path verbatim to the m68k (just '/' -> '\').
  // If the user gave a relative path, GEMDOS Pexec resolves it against
  // the m68k's TOS cwd, which the previous CD's Dsetpath set. Absolute
  // paths still work — they just don't depend on cwd. The Runner
  // Dsetdrvs to the emulated drive before each Pexec, so a bare
  // backslash form (no drive letter) resolves on our drive.
  static char st_path[RUNNER_PATH_LEN];
  size_t out = 0;
  for (size_t i = 0; path[i] != '\0' && out < sizeof(st_path) - 1; i++) {
    char ch = path[i];
    st_path[out++] = (ch == '/') ? '\\' : ch;
  }
  st_path[out] = '\0';

  // Stage path + cmdline into APP_FREE for the m68k.
  runner_write_path(st_path);
  runner_write_cmdline(cmdline);

  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerExecuteSubmit(norm, now_ms);
  SEND_COMMAND_TO_DISPLAY(RUNNER_CMD_EXECUTE);

  char body[80];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"accepted\":true}\n");
  if (n < 0) n = 0;
  write_response(c, 202, "Accepted", "application/json", body, (size_t)n);
}

// POST /api/v1/runner/load —
//
// JSON body: { "remote": "<rel>", "cmdline": "<args>" } — same
// shape as /runner/run. Loads the program into m68k RAM via
// GEMDOS Pexec mode 3 (load only). On success the response
// envelope reports the basepage pointer, and a subsequent
// /runner/exec will run it. Strict-refuse: a 409
// program_already_loaded if a prior load is still pending
// (the user must `exec` it or restart Runner first).
//
// Synchronous (spin-waits on chandler_loop until the m68k's
// DONE_LOAD callback lands). Pexec(3) typically completes well
// under 1 s for normal-sized TOS programs; uses the same 10 s
// outer timeout as a generous worst-case.
#define RUNNER_LOAD_TIMEOUT_US 10000000
static void handle_runner_load(http_conn_t *c) {
  if (!runner_require_foreground(c)) return;
  if (emul_isRunnerLoadPending()) {
    write_error(c, 409, "Conflict", "program_already_loaded",
                "A program is already loaded; exec it or reset Runner first");
    return;
  }
  if (c->content_length == 0) {
    write_error(c, 411, "Length Required", "length_required",
                "JSON body required");
    return;
  }
  if (!c->content_type_json) {
    write_error(c, 415, "Unsupported Media Type", "unsupported_media",
                "Content-Type must be application/json");
    return;
  }

  static char path[RUNNER_PATH_LEN];
  json_status_t js = json_extract_string(c->body, c->body_received, "path",
                                         path, sizeof(path));
  if (js == JSON_BAD) {
    write_error(c, 422, "Unprocessable Entity", "bad_json",
                "Malformed JSON body");
    return;
  }
  if (js != JSON_OK) {
    write_error(c, 422, "Unprocessable Entity", "unprocessable",
                "Missing or non-string `path` field");
    return;
  }

  char cmdline[128] = {0};
  js = json_extract_string(c->body, c->body_received, "cmdline", cmdline,
                           sizeof(cmdline));
  if (js == JSON_BAD) {
    write_error(c, 422, "Unprocessable Entity", "bad_json",
                "Malformed JSON body");
    return;
  }
  if (js != JSON_OK) {
    cmdline[0] = '\0';
  }
  if (strlen(cmdline) > 127) {
    write_error(c, 400, "Bad Request", "bad_request",
                "cmdline exceeds 127 chars");
    return;
  }

  // Same path-resolution + jail-check + f_stat as /runner/run.
  static char rebased[RUNNER_PATH_LEN];
  if (!runner_resolve_relative(path, rebased, sizeof(rebased))) {
    write_error(c, 400, "Bad Request", "name_too_long",
                "Path too long after cwd resolution");
    return;
  }
  static char norm[HTTP_PATH_BUF_BYTES];
  static char abs_path[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(rebased, norm, sizeof(norm), abs_path,
                                 sizeof(abs_path));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  if (strcmp(norm, "/") == 0) {
    write_error(c, 400, "Bad Request", "bad_path",
                "Cannot load root");
    return;
  }
  FILINFO info;
  FRESULT fr = f_stat(abs_path, &info);
  if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found", "Program file not found");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_stat failed");
    return;
  }
  if (finfo_is_dir(&info)) {
    write_error(c, 404, "Not Found", "is_directory",
                "Path is a directory; cannot load");
    return;
  }

  // Same backslash-form path translation as /runner/run.
  static char st_path[RUNNER_PATH_LEN];
  size_t out = 0;
  for (size_t i = 0; path[i] != '\0' && out < sizeof(st_path) - 1; i++) {
    char ch = path[i];
    st_path[out++] = (ch == '/') ? '\\' : ch;
  }
  st_path[out] = '\0';

  runner_write_path(st_path);
  runner_write_cmdline(cmdline);

  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerLoadSubmit(norm, now_ms);
  SEND_COMMAND_TO_DISPLAY(RUNNER_CMD_LOAD);

  // Spin-wait on chandler_loop until DONE_LOAD lands (which
  // clears busy via emul_recordRunnerLoadDone). Generous 10 s
  // timeout to cover slow disk loads.
  absolute_time_t deadline =
      delayed_by_us(get_absolute_time(), RUNNER_LOAD_TIMEOUT_US);
  while (emul_isRunnerBusy()) {
    http_spinTick();
    if (absolute_time_diff_us(get_absolute_time(), deadline) <= 0) {
      uint32_t fail_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
      // Treat the timeout as a load failure with a synthetic
      // errno so the RP-side state stays consistent (busy=false,
      // pendingBasepage=0, load errno populated).
      emul_recordRunnerLoadDone(0, fail_ms);
      runner_withdraw_command(RUNNER_CMD_LOAD);
      write_error(c, 504, "Gateway Timeout", "gateway_timeout",
                  "Runner did not respond within 10 s");
      return;
    }
  }

  // DONE_LOAD landed. Inspect the result.
  int32_t load_errno = 0;
  if (emul_getRunnerLastLoadErrno(&load_errno)) {
    char body[160];
    int n = snprintf(body, sizeof(body),
                     "{\"ok\":false,\"code\":\"pexec_failed\","
                     "\"gemdos_errno\":%ld,"
                     "\"message\":\"GEMDOS Pexec(3) returned %ld\"}\n",
                     (long)load_errno, (long)load_errno);
    if (n < 0) n = 0;
    write_response(c, 422, "Unprocessable Entity", "application/json",
                   body, (size_t)n);
    return;
  }
  int32_t basepage = emul_getRunnerPendingBasepage();
  char body[120];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"loaded\":true,\"basepage\":%ld}\n",
                   (long)basepage);
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// POST /api/v1/runner/exec —
//
// Empty body. Executes the program previously loaded via
// /runner/load (GEMDOS Pexec mode 4 — just go). The basepage
// pointer cached by the m68k at load time is the input;
// nothing to validate beyond "is something loaded?".
//
// Fire-and-forget like /runner/run: returns 202 Accepted as
// soon as RUNNER_CMD_EXEC is on the sentinel. The exit code
// arrives asynchronously via DONE_EXEC and surfaces on the
// next /runner/status as last_exit_code.
static void handle_runner_exec(http_conn_t *c) {
  if (!runner_require_foreground(c)) return;
  if (!emul_isRunnerLoadPending()) {
    write_error(c, 409, "Conflict", "no_program_loaded",
                "No program is loaded; call /runner/load first");
    return;
  }

  // Stage the cached basepage pointer into the m68k-readable
  // RUNNER_BASEPAGE slot so the Runner's exec handler picks up
  // the right pointer when it does `move.l RUNNER_BASEPAGE, ...`.
  // The m68k can't write that slot itself (read-only ROM emulation
  // from its perspective); the RP owns every cartridge-region
  // write. Must happen BEFORE we fire the sentinel, otherwise the
  // m68k may read the slot before the RP gets there.
  int32_t basepage = emul_getRunnerPendingBasepage();
  runner_write_u32(RUNNER_BASEPAGE_OFFSET, (uint32_t)basepage);

  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerExecSubmit(now_ms);
  SEND_COMMAND_TO_DISPLAY(RUNNER_CMD_EXEC);

  char body[80];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"accepted\":true}\n");
  if (n < 0) n = 0;
  write_response(c, 202, "Accepted", "application/json", body, (size_t)n);
}

// POST /api/v1/runner/unload —
//
// Empty body. Frees the basepage previously loaded via
// /runner/load via GEMDOS Mfree. Synchronous like /load —
// Mfree is fast (typically << 1 ms) but spin-wait + 5 s
// timeout for safety.
//
// Returns 200 with the freed basepage on success, 422
// mfree_failed with the GEMDOS errno on failure (rare —
// usually means the basepage was never allocated). 409
// no_program_loaded if nothing to free.
#define RUNNER_UNLOAD_TIMEOUT_US 5000000
static void handle_runner_unload(http_conn_t *c) {
  if (!runner_require_foreground(c)) return;
  if (!emul_isRunnerLoadPending()) {
    write_error(c, 409, "Conflict", "no_program_loaded",
                "No program is loaded; nothing to unload");
    return;
  }

  int32_t basepage_before = emul_getRunnerPendingBasepage();

  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerUnloadSubmit(now_ms);
  SEND_COMMAND_TO_DISPLAY(RUNNER_CMD_UNLOAD);

  absolute_time_t deadline =
      delayed_by_us(get_absolute_time(), RUNNER_UNLOAD_TIMEOUT_US);
  while (emul_isRunnerBusy()) {
    http_spinTick();
    if (absolute_time_diff_us(get_absolute_time(), deadline) <= 0) {
      uint32_t fail_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
      // Synthetic timeout failure — keeps state consistent
      // (busy=false, load errno populated, basepage preserved).
      emul_recordRunnerUnloadDone(-1, fail_ms);
      runner_withdraw_command(RUNNER_CMD_UNLOAD);
      write_error(c, 504, "Gateway Timeout", "gateway_timeout",
                  "Runner did not respond within 5 s");
      return;
    }
  }

  int32_t mfree_errno = 0;
  if (emul_getRunnerLastLoadErrno(&mfree_errno)) {
    char body[160];
    int n = snprintf(body, sizeof(body),
                     "{\"ok\":false,\"code\":\"mfree_failed\","
                     "\"gemdos_errno\":%ld,"
                     "\"message\":\"GEMDOS Mfree returned %ld\"}\n",
                     (long)mfree_errno, (long)mfree_errno);
    if (n < 0) n = 0;
    write_response(c, 422, "Unprocessable Entity", "application/json",
                   body, (size_t)n);
    return;
  }
  char body[120];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"unloaded\":true,\"basepage\":%ld}\n",
                   (long)basepage_before);
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// POST /api/v1/runner/cd —
//
// JSON body: {"path": "<rel>"}.
// Validates active + not busy + path jailed under GEMDRIVE_FOLDER +
// path exists + path is a directory. Writes the bare backslash-form
// path into the Runner sub-region of APP_FREE (no drive letter — the
// m68k Runner Dsetdrvs to the emulated drive before Dsetpath, so a
// path like "\\GAMES" resolves against the right drive). Marks the
// Runner busy and fires RUNNER_CMD_CD on the cartridge sentinel; the
// m68k's Dsetpath result lands asynchronously via the chandler
// RUNNER_CMD_DONE_CD callback (runner.c).
static void handle_runner_cd(http_conn_t *c) {
  if (!runner_require_foreground(c)) return;
  if (c->content_length == 0) {
    write_error(c, 411, "Length Required", "length_required",
                "JSON body required");
    return;
  }
  if (!c->content_type_json) {
    write_error(c, 415, "Unsupported Media Type", "unsupported_media",
                "Content-Type must be application/json");
    return;
  }

  static char path[RUNNER_PATH_LEN];
  json_status_t js = json_extract_string(c->body, c->body_received, "path",
                                         path, sizeof(path));
  if (js == JSON_BAD) {
    write_error(c, 422, "Unprocessable Entity", "bad_json",
                "Malformed JSON body");
    return;
  }
  if (js != JSON_OK) {
    write_error(c, 422, "Unprocessable Entity", "unprocessable",
                "Missing or non-string `path` field");
    return;
  }

  // Resolve relative paths against the current cwd so e.g. `cd SUB`
  // from /TEST lands on /TEST/SUB.
  static char rebased[RUNNER_PATH_LEN];
  if (!runner_resolve_relative(path, rebased, sizeof(rebased))) {
    write_error(c, 400, "Bad Request", "name_too_long",
                "Path too long after cwd resolution");
    return;
  }
  static char norm[HTTP_PATH_BUF_BYTES];
  static char abs_path[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(rebased, norm, sizeof(norm), abs_path,
                                 sizeof(abs_path));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  // Allow "/" — that's a Dsetpath to the GEMDRIVE drive root.
  if (strcmp(norm, "/") != 0) {
    FILINFO info;
    FRESULT fr = f_stat(abs_path, &info);
    if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
      write_error(c, 404, "Not Found", "not_found", "Directory not found");
      return;
    }
    if (fr != FR_OK) {
      write_fs_error(c, fr, "f_stat failed");
      return;
    }
    if (!finfo_is_dir(&info)) {
      write_error(c, 400, "Bad Request", "bad_path",
                  "Path is not a directory");
      return;
    }
  }

  // Pass the user-supplied path verbatim to the m68k Dsetpath ('/'
  // -> '\\'). For relative inputs, GEMDOS Dsetpath resolves against
  // the m68k's existing TOS cwd, which the previous CD kept in sync
  // with our cwd mirror — so `cd /TEST` then `cd ARKANOID` lands the
  // m68k on /TEST/ARKANOID just like our mirror. Absolute inputs work
  // independently of cwd. The Runner Dsetdrvs before Dsetpath so a
  // bare backslash path resolves on the GEMDRIVE drive.
  static char st_path[RUNNER_PATH_LEN];
  size_t out = 0;
  for (size_t i = 0; path[i] != '\0' && out < sizeof(st_path) - 1; i++) {
    char ch = path[i];
    st_path[out++] = (ch == '/') ? '\\' : ch;
  }
  st_path[out] = '\0';

  runner_write_path(st_path);

  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  // Mirror updates with the *resolved* canonical form so the status
  // endpoint always shows the absolute cwd, no matter whether the
  // user typed a relative or absolute target.
  emul_recordRunnerCdSubmit(norm, now_ms);
  SEND_COMMAND_TO_DISPLAY(RUNNER_CMD_CD);

  char body[80];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"accepted\":true}\n");
  if (n < 0) n = 0;
  write_response(c, 202, "Accepted", "application/json", body, (size_t)n);
}

// Stage the requested rez (low | med) into the RUNNER_REZ slot of
// Write a 32-bit value (e.g. the Pexec(3) basepage pointer cached
// for a future RUNNER_CMD_EXEC,) into the
// m68k-readable cartridge slot. Byte-pair-swapped so the m68k's
// `move.l RUNNER_BASEPAGE, ...` lands the right value, same
// cartridge-bus quirk as runner_write_path.
static void runner_write_u32(uint32_t offset,
                                                   uint32_t value) {
  uint8_t *dst = (uint8_t *)(runner_app_free_address() + offset);
  uint8_t b0 = (uint8_t)((value >> 24) & 0xFF);
  uint8_t b1 = (uint8_t)((value >> 16) & 0xFF);
  uint8_t b2 = (uint8_t)((value >> 8) & 0xFF);
  uint8_t b3 = (uint8_t)(value & 0xFF);
  dst[0 ^ 1u] = b0;
  dst[1 ^ 1u] = b1;
  dst[2 ^ 1u] = b2;
  dst[3 ^ 1u] = b3;
}

// APP_FREE so the m68k handler can read it. u16 in the low half of
// the longword. Byte-pair-swapped so the m68k's word-load lands
// the right value (cartridge-bus quirk — same as runner_write_path).
static void runner_write_rez(uint16_t rez) {
  uint8_t *dst = (uint8_t *)(runner_app_free_address() + RUNNER_REZ_OFFSET);
  // Zero the 4-byte slot, then write the u16 swapped.
  uint8_t hi = (uint8_t)((rez >> 8) & 0xFF);
  uint8_t lo = (uint8_t)(rez & 0xFF);
  dst[0 ^ 1u] = hi;
  dst[1 ^ 1u] = lo;
  dst[2 ^ 1u] = 0;
  dst[3 ^ 1u] = 0;
}

// POST /api/v1/runner/res —
//
// JSON body: {"rez": "low"|"med"}. Stateless — caller passes the
// target. The m68k Runner reads RUNNER_REZ, calls XBIOS Getrez to
// detect monochrome (rez == 2) and refuse, otherwise XBIOS Setscreen
// with the requested rez. Errno (i32) returns via RUNNER_CMD_DONE_RES
// and surfaces as `last_res_errno` in the status envelope.
static void handle_runner_res(http_conn_t *c) {
  if (!runner_require_active(c)) return;
  if (emul_isRunnerTsrMode()) {
    write_error(c, 409, "Conflict", "unsupported_in_tsr",
                "GEMDRIVE Runner: changing resolution under GEM is not "
                "supported");
    return;
  }
  if (!runner_require_not_restarting(c)) return;
  if (!runner_require_idle(c)) return;
  if (c->content_length == 0) {
    write_error(c, 411, "Length Required", "length_required",
                "JSON body required");
    return;
  }
  if (!c->content_type_json) {
    write_error(c, 415, "Unsupported Media Type", "unsupported_media",
                "Content-Type must be application/json");
    return;
  }

  char rez_str[8];
  json_status_t js = json_extract_string(c->body, c->body_received, "rez",
                                         rez_str, sizeof(rez_str));
  if (js == JSON_BAD) {
    write_error(c, 422, "Unprocessable Entity", "bad_json",
                "Malformed JSON body");
    return;
  }
  if (js != JSON_OK) {
    write_error(c, 422, "Unprocessable Entity", "unprocessable",
                "Missing or non-string `rez` field");
    return;
  }
  uint16_t rez;
  if (strcmp(rez_str, "low") == 0) {
    rez = 0;
  } else if (strcmp(rez_str, "med") == 0) {
    rez = 1;
  } else {
    write_error(c, 400, "Bad Request", "bad_request",
                "rez must be \"low\" or \"med\"");
    return;
  }

  runner_write_rez(rez);

  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerResSubmit(now_ms);
  SEND_COMMAND_TO_DISPLAY(RUNNER_CMD_RES);

  char body[80];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"accepted\":true}\n");
  if (n < 0) n = 0;
  write_response(c, 202, "Accepted", "application/json", body, (size_t)n);
}

// 1 s deadline for any meminfo round-trip — used by both the
// foreground and the VBL paths. The m68k typically responds in
// well under one frame; the timeout is just a safety net for a
// genuinely-wedged ST.
#ifndef RUNNER_MEMINFO_TIMEOUT_US
#define RUNNER_MEMINFO_TIMEOUT_US 1000000
#endif

// POST /api/v1/runner/adv/jump —
//
// Body: {"address": "<int>"} where the value is a JSON string in
// either decimal or 0x-hex form. The CLI normalises any user input
// (decimal / "$..." / "0x...") into 0x-hex before sending, so the
// RP only sees `strtoul`-parseable forms.
//
// Hard constraints:
//  - VBL hook only — etv_timer rte trap frame sits past TOS' MFP
//    scratch and we'd need a TOS-version-fragile walk. 409 wrong_hook.
//  - Address must be even (m68k 68000 instruction alignment) and
//    fit in the 24-bit address bus ($0..$FFFFFF).
//
// Mechanism: stash the address in shared-var slot 17 (m68k reads
// it indirectly), fire the sentinel, return 202. The m68k VBL ISR
// patches its own trap frame's saved PC, sends a no-payload
// RUNNER_ADV_CMD_DONE_JUMP via send_sync (the chandler clears the
// sentinel so subsequent VBLs don't re-jump in a loop), then rte's
// to the patched PC.
//
// No busy-lock gate — escaping wedged state is the whole point.
static void handle_runner_adv_jump(http_conn_t *c) {
  if (!runner_require_active(c)) return;
  if (!runner_require_not_restarting(c)) return;
  if (emul_getRunnerAdvHookVector() != RUNNER_HOOK_VECTOR_VBL) {
    write_error(c, 409, "Conflict", "wrong_hook",
                "adv jump requires the VBL hook ($70). Switch "
                "ADV_HOOK_VECTOR to \"vbl\" in the setup menu, or "
                "fall back to a different recovery path.");
    return;
  }
  if (c->content_length == 0) {
    write_error(c, 411, "Length Required", "length_required",
                "JSON body required");
    return;
  }
  if (!c->content_type_json) {
    write_error(c, 415, "Unsupported Media Type", "unsupported_media",
                "Content-Type must be application/json");
    return;
  }

  char addr_str[24] = {0};
  json_status_t js = json_extract_string(c->body, c->body_received,
                                         "address", addr_str,
                                         sizeof(addr_str));
  if (js == JSON_BAD) {
    write_error(c, 422, "Unprocessable Entity", "bad_json",
                "Malformed JSON body");
    return;
  }
  if (js != JSON_OK) {
    write_error(c, 422, "Unprocessable Entity", "unprocessable",
                "Missing or non-string `address` field");
    return;
  }
  char *endp = NULL;
  unsigned long addr = strtoul(addr_str, &endp, 0);
  if (endp == addr_str || (endp != NULL && *endp != '\0')) {
    write_error(c, 400, "Bad Request", "bad_request",
                "Could not parse `address` as integer");
    return;
  }
  if (addr > 0xFFFFFFul) {
    write_error(c, 400, "Bad Request", "bad_request",
                "address out of 24-bit range ($0..$FFFFFF)");
    return;
  }
  if ((addr & 1u) != 0) {
    write_error(c, 400, "Bad Request", "bad_request",
                "address must be even (68000 instruction alignment)");
    return;
  }

  // Stash the address in shared-var slot 17 so the m68k VBL ISR can
  // read it indirectly when RUNNER_ADV_CMD_JUMP arrives.
  uintptr_t base = (uintptr_t)&__rom_in_ram_start__;
  SET_SHARED_VAR(17 /* RUNNER_SVAR_ADV_JUMP_ADDR */, (uint32_t)addr,
                 base, CHANDLER_SHARED_VARIABLES_OFFSET);

  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerCommand(RUNNER_LAST_JUMP, now_ms);
  runner_send_adv(RUNNER_ADV_CMD_JUMP);

  char body[80];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"accepted\":true}\n");
  if (n < 0) n = 0;
  write_response(c, 202, "Accepted", "application/json", body, (size_t)n);
}

// POST /api/v1/runner/adv/load —
//
// Streams an arbitrary blob from the workstation into m68k RAM
// through the VBL ISR. Query params:
//   address=<int>   target start address (decimal, 0xHEX or $HEX)
//   size=<int>      optional cap; if absent or larger than the body,
//                   the body's Content-Length wins. If smaller, we
//                   take the first <size> body bytes and silently
//                   drop the rest (cap-and-truncate).
// Body: raw bytes (Content-Type ignored).
//
// Mechanism: drain the HTTP body into the APP_FREE chunk buffer
// (RUNNER_ADV_LOAD_BUF, byte-pair-swapped so the m68k word reads
// land native), 8 KB at a time. After each fill, publish chunk
// target + length in shared-var slots 18/19, fire
// RUNNER_ADV_CMD_LOAD_CHUNK, and spin chandler_loop until the m68k
// VBL handler reports back via the chunk-ack flag. Per-chunk
// timeout is 1 s — at 60 Hz the m68k typically responds in < 1
// frame, but a wedged ST may need to be escaped with adv reset.
//
// Hard constraints:
//   - VBL hook only (etv_timer's outer-rte trap layout differs;
//     same restriction as adv jump).
//   - Target must be even (m68k word-aligned writes).
//   - Target range must lie above 0x800 (system area) and below
//     the snapshot's phystop (writable RAM only).
#define ADV_LOAD_CHUNK_SIZE   8192u
#define ADV_LOAD_BUF_OFFSET   0x4000u  // in APP_FREE
_Static_assert(CHANDLER_APP_FREE_OFFSET + ADV_LOAD_BUF_OFFSET +
                       ADV_LOAD_CHUNK_SIZE <= ROM4_OFFSET,
               "the adv load staging buffer runs into the rom4 area");
#define ADV_LOAD_TIMEOUT_US   1000000

static uint8_t *adv_load_buf_base(void) {
  // RUNNER_ADV_LOAD_BUF_OFFSET in runner.s. Mirrors at APP_FREE +
  // 0x4000; APP_FREE is 46 KB so 0x4000..0x6000 (8 KB) is comfortably
  // inside the arena and clear of the GEMDRIVE / Runner-meta block
  // (which ends below 0x1A00).
  return (uint8_t *)(runner_app_free_address() + ADV_LOAD_BUF_OFFSET);
}

// Byte-pair-swapped append: drop `n` bytes from `p` (starting at
// pbuf offset `off`) into the chunk staging buffer, advancing the
// per-chunk write cursor. When the cursor hits ADV_LOAD_CHUNK_SIZE,
// dispatch the chunk and reset the cursor for the next one. The
// final partial chunk (chunk_pos > 0 at end-of-content) is flushed
// by adv_load_finish_ok().
static bool adv_load_drain_pbuf(http_conn_t *c, struct pbuf *p, size_t off,
                                size_t n) {
  uint8_t *base = adv_load_buf_base();
  // Walk pbuf segments to avoid an O(n) intermediate copy through
  // pbuf_copy_partial. Same shape as pbuf_get_at, but we can't use
  // that for spans — fall back to a tiny scratch loop.
  size_t remaining = n;
  size_t cursor = off;
  while (remaining > 0) {
    // Pull this segment's bytes one at a time. pbuf segments are
    // typically MSS-sized (~1.4 KB) so this is at most a few
    // thousand iterations per pbuf — well within VBL frame budget.
    uint8_t b = pbuf_get_at(p, (u16_t)cursor);
    base[(c->adv_load_chunk_pos) ^ 1u] = b;
    c->adv_load_chunk_pos++;
    c->adv_load_received++;
    cursor++;
    remaining--;
    if (c->adv_load_chunk_pos >= ADV_LOAD_CHUNK_SIZE) {
      // Buffer is full — dispatch and reset. If the dispatch fails
      // (timeout) we leave the conn in a state where the recv path
      // will keep draining bytes into nowhere; the response is
      // already a 504 so the client sees the failure.
      if (!adv_load_dispatch_chunk(c)) {
        return false;
      }
    }
  }
  return true;
}

// Publish (target, len) in shared-var slots 18/19, fire
// RUNNER_ADV_CMD_LOAD_CHUNK, spin chandler_loop until the m68k's
// VBL handler reports RUNNER_ADV_CMD_DONE_LOAD_CHUNK (via
// runner_command_cb -> emul_recordRunnerAdvLoadAck), then advance
// the destination cursor and reset the chunk cursor. Returns false
// on per-chunk timeout (1 s).
static bool adv_load_dispatch_chunk(http_conn_t *c) {
  uintptr_t base = (uintptr_t)&__rom_in_ram_start__;
  uint32_t len = c->adv_load_chunk_pos;
  if (len == 0) return true;
  emul_clearRunnerAdvLoadAck();
  SET_SHARED_VAR(18 /* SHARED_VAR_ADV_LOAD_TARGET */, c->adv_load_target,
                 base, CHANDLER_SHARED_VARIABLES_OFFSET);
  SET_SHARED_VAR(19 /* SHARED_VAR_ADV_LOAD_LEN */, len, base,
                 CHANDLER_SHARED_VARIABLES_OFFSET);
  runner_send_adv(RUNNER_ADV_CMD_LOAD_CHUNK);
  absolute_time_t deadline =
      delayed_by_us(get_absolute_time(), ADV_LOAD_TIMEOUT_US);
  while (!emul_isRunnerAdvLoadAcked()) {
    http_spinTick();
    if (absolute_time_diff_us(get_absolute_time(), deadline) <= 0) {
      DPRINTF("adv_load: chunk dispatch timed out at target=0x%lX len=%lu\n",
              (unsigned long)c->adv_load_target, (unsigned long)len);
      write_error(c, 504, "Gateway Timeout", "gateway_timeout",
                  "Runner did not ack chunk within 1 s");
      return false;
    }
  }
  c->adv_load_target += len;
  c->adv_load_chunk_pos = 0;
  return true;
}

// End of body — flush the final partial chunk (if any) and send
// the success envelope.
static void adv_load_finish_ok(http_conn_t *c) {
  if (c->adv_load_chunk_pos > 0) {
    if (!adv_load_dispatch_chunk(c)) {
      return;
    }
  }
  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerCommand(RUNNER_LAST_LOAD, now_ms);
  char body[160];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"loaded\":true,"
                   "\"address\":%lu,\"bytes\":%lu}\n",
                   (unsigned long)c->adv_load_start,
                   (unsigned long)c->adv_load_total);
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// Validate everything, fire one synchronous meminfo to lock down the
// RAM whitelist, set up streaming state, and consume the leftover
// body bytes that arrived in the same TCP segment as the headers.
// Returns false if any validation failed (an error response was
// already written).
static bool handle_runner_adv_load_init(http_conn_t *c, struct pbuf *seg,
                                        size_t body_off, size_t leftover) {
  if (!runner_require_active(c)) return false;
  if (!runner_require_not_restarting(c)) return false;
  if (emul_getRunnerAdvHookVector() != RUNNER_HOOK_VECTOR_VBL) {
    write_error(c, 409, "Conflict", "wrong_hook",
                "adv load requires the VBL hook ($70). Switch "
                "ADV_HOOK_VECTOR to \"vbl\" in the setup menu.");
    return false;
  }
  if (!c->has_content_length || c->content_length == 0) {
    write_error(c, 411, "Length Required", "length_required",
                "Content-Length required for streaming load");
    return false;
  }
  if (c->content_length > HTTP_MAX_LOAD_BYTES) {
    write_error(c, 413, "Payload Too Large", "payload_too_large",
                "Body exceeds the 4 MB load cap");
    return false;
  }

  // Parse query params. address required; size optional.
  char addr_str[24] = {0};
  if (!query_get(c->query, "address", addr_str, sizeof(addr_str)) ||
      addr_str[0] == '\0') {
    write_error(c, 400, "Bad Request", "bad_request",
                "Missing required query param `address`");
    return false;
  }
  char *endp = NULL;
  unsigned long addr = strtoul(addr_str, &endp, 0);
  if (endp == addr_str || (endp != NULL && *endp != '\0')) {
    write_error(c, 400, "Bad Request", "bad_request",
                "Could not parse `address` as integer");
    return false;
  }
  if (addr > 0xFFFFFFul) {
    write_error(c, 400, "Bad Request", "bad_request",
                "address out of 24-bit range ($0..$FFFFFF)");
    return false;
  }
  if ((addr & 1u) != 0) {
    write_error(c, 400, "Bad Request", "bad_request",
                "address must be even (m68k word alignment)");
    return false;
  }
  // Final RAM whitelist check (snap.membot lower bound) lands after
  // we've fetched a meminfo snapshot — see below.

  uint32_t total = (uint32_t)c->content_length;
  char size_str[24] = {0};
  if (query_get(c->query, "size", size_str, sizeof(size_str)) &&
      size_str[0] != '\0') {
    char *send = NULL;
    unsigned long sz = strtoul(size_str, &send, 0);
    if (send == size_str || (send != NULL && *send != '\0')) {
      write_error(c, 400, "Bad Request", "bad_request",
                  "Could not parse `size` as integer");
      return false;
    }
    if (sz == 0) {
      write_error(c, 400, "Bad Request", "bad_request",
                  "`size` must be > 0");
      return false;
    }
    if ((uint32_t)sz < total) total = (uint32_t)sz;
  }

  // Lazy meminfo fetch — we need phystop to range-check the target.
  // Skip the round-trip if a fresh-enough snapshot is already cached.
  runner_meminfo_t snap;
  if (!emul_isRunnerMeminfoReady() || !emul_getRunnerMeminfo(&snap)) {
    uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
    emul_recordRunnerMeminfoSubmit(now_ms, false);
    runner_send_adv(RUNNER_ADV_CMD_MEMINFO);
    absolute_time_t deadline =
        delayed_by_us(get_absolute_time(), RUNNER_MEMINFO_TIMEOUT_US);
    while (!emul_isRunnerMeminfoReady()) {
      http_spinTick();
      if (absolute_time_diff_us(get_absolute_time(), deadline) <= 0) {
        uint32_t fail_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
        emul_recordRunnerMeminfoTimeout(fail_ms);
        write_error(c, 504, "Gateway Timeout", "gateway_timeout",
                    "Runner did not respond to meminfo within 1 s");
        return false;
      }
    }
    if (!emul_getRunnerMeminfo(&snap)) {
      write_error(c, 500, "Internal Server Error", "no_snapshot",
                  "Runner meminfo round-trip returned no snapshot");
      return false;
    }
  }

  uint32_t end = (uint32_t)addr + total;
  if (end < (uint32_t)addr || (uint32_t)addr < snap.membot ||
      end > snap.phystop) {
    char msg[112];
    snprintf(msg, sizeof(msg),
             "target range [%lu..%lu) outside RAM [%lu..%lu)",
             (unsigned long)addr, (unsigned long)end,
             (unsigned long)snap.membot, (unsigned long)snap.phystop);
    write_error(c, 400, "Bad Request", "ram_overflow", msg);
    return false;
  }

  c->adv_load_start = (uint32_t)addr;
  c->adv_load_target = (uint32_t)addr;
  c->adv_load_total = total;
  c->adv_load_received = 0;
  c->adv_load_chunk_pos = 0;

  // Pump the leftover bytes that arrived in the same TCP segment as
  // the headers directly into the chunk buffer.
  size_t pump = leftover;
  if (pump > c->adv_load_total) pump = c->adv_load_total;
  if (pump > 0 && !adv_load_drain_pbuf(c, seg, body_off, pump)) {
    return false;  // dispatch timed out; the 504 is already written
  }
  return true;
}

// POST /api/v1/runner/adv/meminfo —
//
// Same wire-format / chandler path as the foreground meminfo (the
// m68k ships RUNNER_CMD_DONE_MEMINFO with the 24-byte struct, the
// existing runner_command_cb records it via emul_recordRunnerMeminfoDone),
// but the read happens inside the m68k VBL ISR rather than the
// foreground poll loop — so it works against wedged programs the
// foreground meminfo can't reach. Synchronous: spin on chandler_loop
// until the snapshot lands, with a 1 s timeout.
//
// Intentionally skips the busy-lock gate — the busy state is what
// we want to escape (a wedged Pexec'd program holds it set forever).
static void handle_runner_adv_meminfo(http_conn_t *c) {
  if (!runner_require_active(c)) return;
  if (!runner_require_not_restarting(c)) return;

  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerMeminfoSubmit(now_ms, false);
  runner_send_adv(RUNNER_ADV_CMD_MEMINFO);

  absolute_time_t deadline =
      delayed_by_us(get_absolute_time(), RUNNER_MEMINFO_TIMEOUT_US);
  while (!emul_isRunnerMeminfoReady()) {
    http_spinTick();
    if (absolute_time_diff_us(get_absolute_time(), deadline) <= 0) {
      uint32_t fail_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
      emul_recordRunnerMeminfoTimeout(fail_ms);
      write_error(c, 504, "Gateway Timeout", "gateway_timeout",
                  "Runner did not respond within 1 s");
      return;
    }
  }

  runner_meminfo_t snap;
  if (!emul_getRunnerMeminfo(&snap)) {
    write_error(c, 500, "Internal Server Error", "no_snapshot",
                "Runner returned but no snapshot recorded");
    return;
  }

  bool decoded = (snap.bank0_kb != 0) || (snap.bank1_kb != 0);
  char body[400];
  int n = snprintf(
      body, sizeof(body),
      "{\"ok\":true,"
      "\"membottom\":%lu,\"memtop\":%lu,\"phystop\":%lu,"
      "\"screenmem\":%lu,\"basepage\":%lu,"
      "\"bank0_kb\":%u,\"bank1_kb\":%u,\"decoded\":%s}\n",
      (unsigned long)snap.membot, (unsigned long)snap.memtop,
      (unsigned long)snap.phystop, (unsigned long)snap.screenmem,
      (unsigned long)snap.basepage,
      (unsigned)snap.bank0_kb, (unsigned)snap.bank1_kb,
      decoded ? "true" : "false");
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// GET /api/v1/runner/adv —
//
// Reports whether the m68k Runner has installed its Advanced Runner
// hook, and which vector it landed on ("vbl" at $70 or "etv_timer"
// at $400 — chosen via the ACONFIG_PARAM_ADV_HOOK_VECTOR setting in
// the setup menu). The flag and vector ID arrive together in the
// HELLO payload; both clear on emul_resetRunnerSession.
static void handle_runner_adv_status(http_conn_t *c) {
  bool active = emul_isRunnerActive();
  bool installed = active && emul_isRunnerAdvancedInstalled();
  uint8_t vec = installed ? emul_getRunnerAdvHookVector()
                          : RUNNER_HOOK_VECTOR_UNKNOWN;
  const char *vec_str;
  switch (vec) {
    case RUNNER_HOOK_VECTOR_VBL:       vec_str = "vbl"; break;
    case RUNNER_HOOK_VECTOR_ETV_TIMER: vec_str = "etv_timer"; break;
    default:                           vec_str = "unknown"; break;
  }
  char body[128];
  int n = snprintf(
      body, sizeof(body),
      "{\"ok\":true,\"active\":%s,\"installed\":%s,\"hook_vector\":\"%s\"}\n",
      active ? "true" : "false",
      installed ? "true" : "false",
      vec_str);
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// GET /api/v1/debug —
//
// Diagnostics envelope for the fast-debug-traces feature:
//   {
//     "ok": true,
//     "firmware_mode": <bool>,        // emul_isFirmwareMode()
//     "ring_used": <bytes pending drain>,
//     "ring_capacity": <ring size>,
//     "bytes_dropped": <producer-side drops; always 0 — the
//                      producer overwrites and per-cursor drops are
//                      surfaced on each consumer instead>,
//     "usbcdc_attached": <true iff a USB CDC host has the port open
//                        with DTR asserted>,
//     "usbcdc_dropped": <bytes lost on the USB CDC sink's cursor
//                       — sum of (a) bytes emitted while no host
//                       was attached (the unread lag is folded into
//                       `dropped` on every (re)attach), and
//                       (b) in-session drops where the producer
//                       wrapped past the cursor while the host's
//                       TX FIFO stalled. Cumulative since boot.>
//   }
static void handle_debug_status(http_conn_t *c) {
  uint32_t ring_used = 0;
  uint32_t ring_capacity = 0;
  uint32_t bytes_dropped = 0;
  debugcap_getRingStats(&ring_used, &ring_capacity, &bytes_dropped);

  uint32_t usbcdc_dropped = 0;
  bool usbcdc_attached = false;
  usbcdc_getStats(&usbcdc_dropped, &usbcdc_attached);

  char body[224];
  int n = snprintf(
      body, sizeof(body),
      "{\"ok\":true,\"firmware_mode\":%s,"
      "\"ring_used\":%lu,\"ring_capacity\":%lu,\"bytes_dropped\":%lu,"
      "\"usbcdc_attached\":%s,\"usbcdc_dropped\":%lu}\n",
      emul_isFirmwareMode() ? "true" : "false",
      (unsigned long)ring_used,
      (unsigned long)ring_capacity,
      (unsigned long)bytes_dropped,
      usbcdc_attached ? "true" : "false",
      (unsigned long)usbcdc_dropped);
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// GET /api/v1/debug/log —
//
// Streaming endpoint that pours debug bytes captured by the
// chandler ingest filter into the response body using HTTP/1.1
// chunked transfer-encoding. The response stays open until the
// client disconnects (tail -f shape, not "show all"). Each
// connection holds its own per-cursor (debugcap_cursor_t) so
// concurrent consumers — HTTP tail + future USB CDC — don't
// steal bytes from each other.
//
// Content-Type is application/octet-stream because the body is
// raw bytes the m68k emitted. Treating it as text would force
// us to encode binary or non-printable bytes; the contract for
// the public ABI is "you get exactly what was emitted", so
// octet-stream is honest.
static void stream_debug_drive(http_conn_t *c) {
  // Take bytes out of the ring only when the whole chunk fits in the send
  // buffer: pulled and then refused (ERR_MEM), they were gone, and the stream
  // was closed for it. Left in the ring, they go on the next drive. A chunk is
  // its size line, the bytes and a CRLF; three writes need three queue slots.
  u16_t room = tcp_sndbuf(c->pcb);
  if (room <= DEBUG_CHUNK_OVERHEAD ||
      tcp_sndqueuelen(c->pcb) + 3 > TCP_SND_QUEUELEN) {
    return;
  }
  uint32_t max = (uint32_t)room - DEBUG_CHUNK_OVERHEAD;
  if (max > (uint32_t)sizeof(c->resp)) max = (uint32_t)sizeof(c->resp);
  uint8_t *buf = (uint8_t *)c->resp;
  uint32_t take = debugcap_cursor_pull(&c->debug_cursor, buf, max);
  if (take == 0) {
    // Nothing new. No zero-length chunk: that is the terminator, and it
    // would end the stream.
    return;
  }
  if (stream_send_chunk(c, (const char *)buf, (size_t)take) != ERR_OK) {
    conn_close(c);
  }
}

void http_server_driveStreams(void) {
  // The debug stream was only driven from lwIP's sent and poll callbacks:
  // with nothing in flight there is no sent callback, and poll comes every
  // 4 s, so bytes the ST emitted reached a quiet `debug tail` up to 4 s late.
  static uint32_t lastDriveMs;
  uint32_t now = (uint32_t)to_ms_since_boot(get_absolute_time());
  if (now - lastDriveMs < DEBUG_STREAM_DRIVE_MS) return;
  lastDriveMs = now;
  for (size_t i = 0; i < HTTP_SERVER_MAX_CONNECTIONS; i++) {
    http_conn_t *c = &g_conns[i];
    if (c->state == HC_STREAM_DEBUG && c->pcb != NULL) {
      stream_debug_drive(c);
      // Outside an lwIP callback nobody returns ERR_ABRT for us.
      (void)conn_takeAborted();
    }
  }
}

// The radio's driver goes on for as long as packets keep coming, and an upload
// is written to the card inside that loop. Given back there, the room kept the
// packets coming, and the main loop away until the upload ended: no Runner
// after an ST reset, no Wi-Fi rejoin, no timers. Given back here, the driver
// runs out of packets after one window.
void http_server_resumeUploads(void) {
  for (size_t i = 0; i < HTTP_SERVER_MAX_CONNECTIONS; i++) {
    http_conn_t *c = &g_conns[i];
    if (c->pcb != NULL && c->upload_held > 0) {
      uint16_t held = c->upload_held;
      c->upload_held = 0;
      tcp_recved(c->pcb, held);
    }
  }
}

static void handle_debug_log(http_conn_t *c) {
  // Send status line + headers (chunked encoding, no Content-Length).
  int hn = snprintf(c->resp, sizeof(c->resp),
                    "HTTP/1.1 200 OK\r\n"
                    "Server: md-devops/%s\r\n"
                    "Connection: close\r\n"
                    "Content-Type: application/octet-stream\r\n"
                    "Transfer-Encoding: chunked\r\n"
                    "\r\n",
                    RELEASE_VERSION);
  if (hn < 0 || (size_t)hn >= sizeof(c->resp)) {
    conn_close(c);
    return;
  }
  err_t err = tcp_write(c->pcb, c->resp, (u16_t)hn,
                        TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE);
  if (err != ERR_OK) {
    conn_close(c);
    return;
  }
  tcp_output(c->pcb);

  // HEAD: the headers and nothing else. Not even the chunked terminator,
  // which is part of a body a HEAD answer must not have.
  if (c->is_head) {
    conn_close(c);
    return;
  }

  // Initialise the per-conn cursor at the current producer
  // position so the client sees only bytes emitted from now on.
  debugcap_cursor_initSnapshot(&c->debug_cursor);

  c->state = HC_STREAM_DEBUG;

  // The idle sweep spares this stream, which can be quiet for hours, so a
  // client that went away without closing (asleep, off the network) kept its
  // connection slot until the next reboot. With keepalive, lwIP asks the
  // peer after a quiet spell and aborts the connection when it stops
  // answering; srv_err_cb then frees the slot.
  ip_set_option(c->pcb, SOF_KEEPALIVE);
  c->pcb->keep_idle = HTTP_DEBUG_KEEPALIVE_IDLE_MS;
  c->pcb->keep_intvl = HTTP_DEBUG_KEEPALIVE_INTERVAL_MS;
  c->pcb->keep_cnt = HTTP_DEBUG_KEEPALIVE_COUNT;

  // Kick the first drive immediately — if there are bytes already
  // queued (unlikely for a freshly-snapshotted cursor, but cheap
  // to check), they go out without waiting for sent_cb. Otherwise
  // it's a no-op and the next sent_cb / poll_cb picks up.
  stream_debug_drive(c);
}

// --- rom4 area ---
//
// 1 KB of the cartridge window that the workstation writes and any ST
// program reads (rom4.h). No mode, Runner or busy gate: the area is
// there from RP boot in every mode.

// One frame's header: [u16 offset][u16 length], big-endian.
static void rom4_frame_header(const uint8_t *p, uint32_t *offset,
                              uint32_t *len) {
  *offset = ((uint32_t)p[0] << 8) | p[1];
  *len = ((uint32_t)p[2] << 8) | p[3];
}

// PUT /api/v1/rom4?offset=N  — the body is one write at offset N.
// PUT /api/v1/rom4           — the body is frames
//                               [u16 offset][u16 length][length bytes],
//                               applied in order.
// Offsets are relative to the area. The body, gathered in c->resp (see
// body_buffer), is checked whole before any of it is written, so a bad
// request changes nothing.
static void handle_rom4_put(http_conn_t *c) {
  const uint8_t *body = (const uint8_t *)c->resp;
  size_t len = c->content_length;
  uint32_t writes = 0;
  char offset_str[24];
  if (!c->has_content_length) {
    write_error(c, 411, "Length Required", "length_required",
                "Content-Length required");
    return;
  }
  if (query_has(c->query, "offset")) {
    // Present but not decodable (a bad %-escape, too long) is a bad offset,
    // not frame mode: the body would have been written as frames.
    char *endp = NULL;
    unsigned long offset = 0;
    bool decoded =
        query_get(c->query, "offset", offset_str, sizeof(offset_str));
    if (decoded) offset = strtoul(offset_str, &endp, 0);
    if (!decoded || offset_str[0] == '\0' || *endp != '\0') {
      write_error(c, 400, "Bad Request", "bad_request",
                  "Could not parse `offset` as integer");
      return;
    }
    if (!rom4_write((uint32_t)offset, body, (uint32_t)len)) {
      write_error(c, 400, "Bad Request", "out_of_range",
                  "offset + body length is past the end of the area");
      return;
    }
    writes = 1;
  } else {
    uint32_t offset = 0, n = 0;
    for (size_t pos = 0; pos < len; pos += 4 + n, writes++) {
      if (len - pos < 4) {
        write_error(c, 400, "Bad Request", "bad_request",
                    "Truncated frame header");
        return;
      }
      rom4_frame_header(body + pos, &offset, &n);
      if (n > len - pos - 4) {
        write_error(c, 400, "Bad Request", "bad_request",
                    "Frame length runs past the end of the body");
        return;
      }
      if (offset > ROM4_SIZE || n > ROM4_SIZE - offset) {
        write_error(c, 400, "Bad Request", "out_of_range",
                    "Frame runs past the end of the area");
        return;
      }
    }
    for (size_t pos = 0; pos < len; pos += 4 + n) {
      rom4_frame_header(body + pos, &offset, &n);
      rom4_write(offset, body + pos + 4, n);
    }
  }
  char resp[64];
  int n = snprintf(resp, sizeof(resp), "{\"ok\":true,\"writes\":%lu}\n",
                   (unsigned long)writes);
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", resp, (size_t)n);
}

// GET /api/v1/rom4 —
//   {"ok":true,"address":<ST address>,"size":<bytes>,"magic":<slot 20>}
// PUT /api/v1/rom4 — handle_rom4_put.
static void handle_rom4(http_conn_t *c) {
  if (c->method == HM_PUT) {
    handle_rom4_put(c);
    return;
  }
  char body[96];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"address\":%lu,\"size\":%u,"
                   "\"magic\":%lu}\n",
                   (unsigned long)rom4_getAddress(), (unsigned)ROM4_SIZE,
                   (unsigned long)ROM4_MAGIC);
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// GET /api/v1/rom4/data — the whole area, ROM4_SIZE bytes in ST order.
//
// Headers and body together are more than c->resp holds, so they go to
// lwIP as two copied writes. An idle connection's send buffer takes both;
// a fuller one gets a 503 rather than a body cut short.
static void handle_rom4_data(http_conn_t *c) {
  if (c->is_head) {
    write_response(c, 200, "OK", "application/octet-stream", NULL, ROM4_SIZE);
    return;
  }
  int n = snprintf(c->resp, sizeof(c->resp),
                   "HTTP/1.1 200 OK\r\n"
                   "Server: md-devops/%s\r\n"
                   "Connection: close\r\n"
                   "Content-Type: application/octet-stream\r\n"
                   "Content-Length: %u\r\n"
                   "\r\n",
                   RELEASE_VERSION, (unsigned)ROM4_SIZE);
  if (n < 0 || (size_t)n >= sizeof(c->resp)) {
    conn_close(c);
    return;
  }
  if (tcp_sndbuf(c->pcb) < (size_t)n + ROM4_SIZE ||
      tcp_write(c->pcb, c->resp, (u16_t)n,
                TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE) != ERR_OK) {
    write_error(c, 503, "Service Unavailable", "busy", "Send buffer full");
    return;
  }
  rom4_read((uint8_t *)c->resp);
  if (tcp_write(c->pcb, c->resp, (u16_t)ROM4_SIZE, TCP_WRITE_FLAG_COPY) !=
      ERR_OK) {
    conn_close(c);  // the headers are already queued
    return;
  }
  tcp_output(c->pcb);
  // Close once the peer has acknowledged both writes (srv_sent_cb).
  c->resp_len = (size_t)n + ROM4_SIZE;
  c->resp_sent = 0;
  c->resp_queued = true;
  c->state = HC_WRITE_RESPONSE;
}

// GET /api/v1/runner/meminfo —
//
// Synchronous: writes RUNNER_CMD_MEMINFO to the cartridge sentinel,
// then spins on chandler_loop until the m68k Runner replies with
// RUNNER_CMD_DONE_MEMINFO (handled by runner.c, which stashes the
// 24-byte snapshot via emul_recordRunnerMeminfoDone). Times out
// after ~1 s so a wedged m68k doesn't lock the HTTP server forever.
// Inactive runner / busy lock return early without firing the
// sentinel. The handler emits a JSON envelope with the 5 u32 system
// addresses, the two decoded bank sizes (0/0 = unrecognised MMU
// config), and a simple "decoded" boolean derived from the banks.
#define RUNNER_MEMINFO_TIMEOUT_US 1000000
static void handle_runner_meminfo(http_conn_t *c) {
  if (!runner_require_active(c)) return;
  if (!runner_require_not_restarting(c)) return;
  if (!runner_require_idle(c)) return;
  // HEAD asks whether the answer is there, not for the ST to be stopped and
  // asked: no round trip.
  if (c->is_head) {
    write_response(c, 200, "OK", "application/json", NULL, 0);
    return;
  }

  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerMeminfoSubmit(now_ms, true);
  // TSR mode has no poll loop; the interrupt hook sends the same reply.
  SEND_COMMAND_TO_DISPLAY(emul_isRunnerTsrMode() ? RUNNER_ADV_CMD_MEMINFO
                                                 : RUNNER_CMD_MEMINFO);

  absolute_time_t deadline =
      delayed_by_us(get_absolute_time(), RUNNER_MEMINFO_TIMEOUT_US);
  while (!emul_isRunnerMeminfoReady()) {
    http_spinTick();
    if (absolute_time_diff_us(get_absolute_time(), deadline) <= 0) {
      // Timeout — clear busy and report.
      uint32_t fail_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
      emul_recordRunnerMeminfoTimeout(fail_ms);  // unblocks busy
      write_error(c, 504, "Gateway Timeout", "gateway_timeout",
                  "Runner did not respond within 1 s");
      return;
    }
  }

  runner_meminfo_t snap;
  if (!emul_getRunnerMeminfo(&snap)) {
    write_error(c, 500, "Internal Server Error", "no_snapshot",
                "Runner returned but no snapshot recorded");
    return;
  }

  bool decoded = (snap.bank0_kb != 0) || (snap.bank1_kb != 0);
  char body[400];
  int n = snprintf(
      body, sizeof(body),
      "{\"ok\":true,"
      "\"membottom\":%lu,\"memtop\":%lu,\"phystop\":%lu,"
      "\"screenmem\":%lu,\"basepage\":%lu,"
      "\"bank0_kb\":%u,\"bank1_kb\":%u,\"decoded\":%s}\n",
      (unsigned long)snap.membot, (unsigned long)snap.memtop,
      (unsigned long)snap.phystop, (unsigned long)snap.screenmem,
      (unsigned long)snap.basepage,
      (unsigned)snap.bank0_kb, (unsigned)snap.bank1_kb,
      decoded ? "true" : "false");
  if (n < 0) n = 0;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// POST /api/v1/runner/reset —, rewired in
//
// Fire-and-forget. Writes RUNNER_ADV_CMD_RESET into the cartridge
// sentinel; the m68k Runner's VBL hook (installed at $70 or $400
// per the ACONFIG_PARAM_ADV_HOOK_VECTOR aconfig setting) sees it
// from inside the ISR and jumps through the reset vector at $4.w.
// This replaced the previous foreground RUNNER_CMD_RESET dispatch
// because the VBL path also escapes wedged programs (infinite
// loops, bombs already painted) that the foreground poll loop
// can't reach.
//
// Intentionally no busy-lock gate — the busy state is exactly what
// we want to escape. 409 runner_inactive when the user hasn't
// picked [U] at boot.
static void handle_runner_reset(http_conn_t *c) {
  if (!runner_require_active(c)) return;
  uint32_t now_ms = (uint32_t)to_ms_since_boot(get_absolute_time());
  emul_recordRunnerCommand(RUNNER_LAST_RESET, now_ms);
  SEND_COMMAND_TO_DISPLAY(RUNNER_ADV_CMD_RESET);
  // Schedule the auto-relaunch into Runner mode once the ST has
  // had time to cold-boot back to its CA_INIT polling loop. 3 s is
  // generous; TOS typically reaches CA_INIT well within 1.5 s. This
  // is what keeps Runner mode sticky across resets so the dev
  // iteration loop (upload → run → reset on failure) doesn't need
  // the operator to re-press [U].
  emul_scheduleRunnerRelaunch(now_ms + 3000);
  char body[80];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"accepted\":true}\n");
  if (n < 0) n = 0;
  write_response(c, 202, "Accepted", "application/json", body, (size_t)n);
}

// Append printf-formatted text to the response body buffer, advancing
// *body_len. Returns false if the buffer is full (caller should set
// truncated and stop appending).
static bool body_appendf(char *body, size_t cap, size_t *len,
                         const char *fmt, ...) __attribute__((format(printf, 4, 5)));

static bool body_appendf(char *body, size_t cap, size_t *len,
                         const char *fmt, ...) {
  if (*len >= cap) return false;
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(body + *len, cap - *len, fmt, args);
  va_end(args);
  if (n < 0 || (size_t)n >= cap - *len) {
    return false;
  }
  *len += (size_t)n;
  return true;
}

// GET /api/v1/system/health — device health without a console.
//
// Heap and stack high-water marks, code copied to RAM, why the RP last
// rebooted, ROM3 ring overruns and debug-byte drops. With a debug build
// and DEVOPS_LWIP_STATS, also lwIP's pool counters as [used, max, err].
// See docs/api.md for the field reference. Not time-critical, so it stays
// in flash, unlike the rest of this file.
// The machine's family from its _MCH cookie. TOS 1.00 to 1.04 have no
// cookie jar, and an ST, a Mega ST or an STE on TOS 1.06 publish nothing
// more than 0: "st" says ST-class, not which one.
static const char *machine_name(uint32_t mch) {
  switch (mch) {
    case 0x00000000u:
      return "st";
    case 0x00010000u:
      return "ste";
    case 0x00010010u:
      return "megaste";
    case 0x00020000u:
      return "tt";
    case 0x00030000u:
      return "falcon";
    default:
      return NULL;
  }
}

// GET /api/v1/system/machine: what the ST told the cartridge about itself
// at its last boot. Until it has, since the RP started, every field but
// checked_in is null.
static void handle_system_machine(http_conn_t *c) {
  gemdrive_machine_t m;
  gemdrive_getMachine(&m);
  static char body[512];
  size_t len = 0;
  bool fits;
  if (!m.checkedIn) {
    fits = body_appendf(body, sizeof(body), &len,
                        "{\"ok\":true,\"checked_in\":false,\"mch\":null,"
                        "\"machine\":null,\"tos\":null,\"phystop\":null,"
                        "\"ram_kb\":null,\"phystop_mismatch\":null,"
                        "\"screen_base\":null}\n");
  } else {
    const char *name = machine_name(m.machine);
    char nameJson[16] = "null";
    if (name != NULL) snprintf(nameJson, sizeof(nameJson), "\"%s\"", name);
    char ramJson[12] = "null";
    if (m.totalRamKb != 0) snprintf(ramJson, sizeof(ramJson), "%lu", (unsigned long)m.totalRamKb);
    char tos[160] = "null";
    if (m.tosKnown) {
      // os_version and os_date are BCD: $0104 is 1.04, $04061989 is 1989-04-06.
      snprintf(tos, sizeof(tos),
               "{\"version\":\"%X.%02X\",\"date\":\"%04lX-%02lX-%02lX\","
               "\"country\":%u,\"pal\":%s}",
               (unsigned)(m.tosVersion >> 8), (unsigned)(m.tosVersion & 0xFFu),
               (unsigned long)(m.tosDate & 0xFFFFu), (unsigned long)(m.tosDate >> 24),
               (unsigned long)((m.tosDate >> 16) & 0xFFu), (unsigned)(m.tosConf >> 1),
               (m.tosConf & 1u) ? "true" : "false");
    }
    fits = body_appendf(body, sizeof(body), &len,
                        "{\"ok\":true,\"checked_in\":true,\"mch\":\"0x%08lx\","
                        "\"machine\":%s,\"tos\":%s,\"phystop\":%lu,\"ram_kb\":%s,"
                        "\"phystop_mismatch\":%s,\"screen_base\":%lu}\n",
                        (unsigned long)m.machine, nameJson, tos, (unsigned long)m.phystop,
                        ramJson, m.phystopMismatch ? "true" : "false",
                        (unsigned long)m.screenBase);
  }
  if (!fits) {
    write_error(c, 500, "Internal Server Error", "internal",
                "Machine report does not fit the response buffer");
    return;
  }
  write_response(c, 200, "OK", "application/json", body, len);
}

static void handle_system_health(http_conn_t *c) {
  health_report_t r;
  health_getReport(&r);

  uint32_t ring_used = 0;
  uint32_t ring_capacity = 0;
  uint32_t bytes_dropped = 0;
  debugcap_getRingStats(&ring_used, &ring_capacity, &bytes_dropped);
  uint32_t usbcdc_dropped = 0;
  usbcdc_getStats(&usbcdc_dropped, NULL);

  bool crashed = r.boot == HEALTH_BOOT_PANIC ||
                 r.boot == HEALTH_BOOT_HARDFAULT || r.boot == HEALTH_BOOT_HANG;
  char phase[24] = "null";
  if (r.boot == HEALTH_BOOT_HANG) {
    snprintf(phase, sizeof(phase), "\"%s\"", health_phaseName(r.boot_phase));
  }
  char pc[16] = "null";
  char lr[16] = "null";
  char sp[16] = "null";
  if (crashed && r.boot != HEALTH_BOOT_HANG) {
    snprintf(pc, sizeof(pc), "\"0x%08lx\"", (unsigned long)r.boot_pc);
    snprintf(sp, sizeof(sp), "\"0x%08lx\"", (unsigned long)r.boot_sp);
    if (r.boot == HEALTH_BOOT_HARDFAULT) {
      snprintf(lr, sizeof(lr), "\"0x%08lx\"", (unsigned long)r.boot_lr);
    }
  }

  // Static: the body is too big for the 2 KB core-0 stack. Sized for the
  // longest possible report (567 bytes, 803 with the lwIP counters).
#if LWIP_STATS && MEM_STATS && MEMP_STATS
  static char body[816];
#else
  static char body[576];
#endif
  size_t len = 0;
  bool fits = body_appendf(
      body, sizeof(body), &len,
      "{\"ok\":true,\"version\":\"%s\",\"build\":\"%s\",\"debug\":%s,"
      "\"uptime_s\":%lu,"
      "\"heap\":{\"total\":%lu,\"free\":%lu,\"min_free\":%lu,"
      "\"sbrk_high_water\":%lu},"
      "\"stack\":{\"reserved\":%lu,\"high_water\":%lu,\"painted\":%lu,"
      "\"overflow\":%s},"
      "\"code_in_ram\":%lu,"
      "\"reset\":{\"reason\":\"%s\",\"phase\":%s,\"pc\":%s,\"lr\":%s,"
      "\"sp\":%s,\"crash_count\":%u,\"crash_loop\":%s},"
      "\"watchdog\":%s,\"rom3_overruns\":%lu,\"debugcap_dropped\":%lu,"
      "\"usbcdc_dropped\":%lu",
      RELEASE_VERSION, RELEASE_BUILD_ID, (_DEBUG != 0) ? "true" : "false",
      (unsigned long)(r.uptime_ms / 1000u), (unsigned long)r.heap_total,
      (unsigned long)r.heap_free, (unsigned long)r.heap_min_free,
      (unsigned long)r.sbrk_high_water, (unsigned long)r.stack_reserved,
      (unsigned long)r.stack_high_water, (unsigned long)r.stack_painted,
      r.stack_overflow ? "true" : "false", (unsigned long)r.code_in_ram,
      health_bootName(r.boot), phase, pc, lr, sp, (unsigned)r.crash_count,
      r.crash_loop ? "true" : "false", r.watchdog_enabled ? "true" : "false",
      (unsigned long)commemul_getOverruns(), (unsigned long)bytes_dropped,
      (unsigned long)usbcdc_dropped);

  // Wi-Fi supervision. power_save is read back from the radio, not
  // the value we asked for: the driver reapplies its own default on every
  // bring-up, so the only honest answer is what the chip reports.
  uint32_t pm = 0;
  char pm_str[16];
  if (network_getPowerSaveMode(&pm)) {
    snprintf(pm_str, sizeof(pm_str), "%lu", (unsigned long)pm);
  } else {
    snprintf(pm_str, sizeof(pm_str), "null");
  }
  fits = fits && body_appendf(body, sizeof(body), &len,
                              ",\"wifi\":{\"link_up\":%s,\"power_save\":%s,"
                              "\"rejoins\":%lu,\"unreachable\":%lu}",
                              network_isLinkHealthy() ? "true" : "false",
                              pm_str,
                              (unsigned long)network_getRejoinAttempts(),
                              (unsigned long)network_getProbeFailures());
#if LWIP_STATS && MEM_STATS && MEMP_STATS
  const struct stats_mem *pools[] = {
      &lwip_stats.mem, lwip_stats.memp[MEMP_PBUF_POOL],
      lwip_stats.memp[MEMP_TCP_PCB], lwip_stats.memp[MEMP_TCP_SEG],
      lwip_stats.memp[MEMP_SYS_TIMEOUT]};
  const char *names[] = {"mem", "pbuf_pool", "tcp_pcb", "tcp_seg",
                         "sys_timeout"};
  fits = fits && body_appendf(body, sizeof(body), &len, ",\"lwip\":{");
  for (size_t i = 0; fits && i < sizeof(pools) / sizeof(pools[0]); i++) {
    fits = body_appendf(
        body, sizeof(body), &len, "%s\"%s\":[%lu,%lu,%lu]", (i == 0) ? "" : ",",
        names[i], (unsigned long)pools[i]->used, (unsigned long)pools[i]->max,
        (unsigned long)pools[i]->err);
  }
  fits = fits && body_appendf(body, sizeof(body), &len, "}");
#endif
  fits = fits && body_appendf(body, sizeof(body), &len, "}\n");
  if (!fits) {
    write_error(c, 500, "Internal Server Error", "internal",
                "Health report does not fit the response buffer");
    return;
  }
  write_response(c, 200, "OK", "application/json", body, len);
}

#if defined(_DEBUG) && (_DEBUG != 0)
// POST /api/v1/debug/test/<panic|hardfault|hang|stall|stack-overflow|http-hang> —
// debug builds only. Injects a fault to verify crash and hang recovery.
// All but http-hang answer 202 and fire from the main loop shortly
// after; http-hang never answers and hangs inside this handler.
static void handle_debug_test(http_conn_t *c) {
  static const char prefix[] = "/api/v1/debug/test/";
  const char *what = c->path + sizeof(prefix) - 1;
  health_test_t test = HEALTH_TEST_NONE;
  if (strcmp(what, "panic") == 0) {
    test = HEALTH_TEST_PANIC;
  } else if (strcmp(what, "hardfault") == 0) {
    test = HEALTH_TEST_HARDFAULT;
  } else if (strcmp(what, "hang") == 0) {
    test = HEALTH_TEST_HANG;
  } else if (strcmp(what, "stall") == 0) {
    test = HEALTH_TEST_STALL;
  } else if (strcmp(what, "stack-overflow") == 0) {
    test = HEALTH_TEST_STACK_OVERFLOW;
  } else if (strcmp(what, "http-hang") == 0) {
    DPRINTF("health: test hang inside an HTTP handler\n");
    for (;;) tight_loop_contents();
  }
  if (test == HEALTH_TEST_NONE) {
    write_error(c, 404, "Not Found", "not_found", "Unknown test");
    return;
  }
  health_requestTest(test);
  char body[64];
  int n = snprintf(body, sizeof(body), "{\"ok\":true,\"test\":\"%s\"}\n", what);
  if (n < 0) n = 0;
  write_response(c, 202, "Accepted", "application/json", body, (size_t)n);
}
#endif

// --- Streaming directory listing (chunked transfer-encoding) ---
//
// The response is built as multiple HTTP/1.1 chunked-encoding chunks
// drained out as fast as the TCP send buffer can absorb them. Per
// chunk: `<hex-size>\r\n<body>\r\n`. End-of-body: `0\r\n\r\n`.
//
// We keep the FatFs DIR open across recv/sent callbacks; conn_close
// (also invoked on error/abort) releases it.

// Bytes reserved at the tail of each chunk so the closing JSON
// envelope (`],"truncated":<bool>}\n`) can always fit on whichever
// chunk turns out to be the last.
#define STREAM_CLOSE_RESERVE 32

// Room one entry can need: a 255-character long name plus the JSON around
// it (about 85 bytes). Checked before f_readdir, because an entry that has
// been read and then does not fit cannot be put back.
#define STREAM_MAX_ENTRY_BYTES (FF_MAX_LFN + 96)

// Append one entry (with its leading comma when needed) to `out`.
// Returns false if the formatted entry didn't fit.
static bool stream_append_entry(http_conn_t *c,
                                                     char *out,
                                                     size_t out_cap,
                                                     size_t *out_len,
                                                     const FILINFO *finfo) {
  // FAT 8.3 names are uppercase by convention. Some entries on disk
  // may have been written in mixed case (LFN preserves case); we
  // case-fold to upper for the wire so the API always returns the
  // canonical form regardless of how the entry was stored.
  char name_upper[FF_MAX_LFN + 1];
  size_t i = 0;
  for (; finfo->fname[i] != '\0' && i < sizeof(name_upper) - 1; i++) {
    char ch = finfo->fname[i];
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    name_upper[i] = ch;
  }
  name_upper[i] = '\0';

  char mtime[24];
  bool has_mtime =
      fat_to_iso8601(finfo->fdate, finfo->ftime, mtime, sizeof(mtime));
  bool is_dir = (finfo->fattrib & AM_DIR) != 0;
  uint32_t size = is_dir ? 0u : (uint32_t)finfo->fsize;
  const char *sep = c->stream_first_entry ? "" : ",";
  int n;
  if (has_mtime) {
    n = snprintf(out + *out_len, out_cap - *out_len,
                 "%s{\"name\":\"%s\",\"size\":%lu,\"is_dir\":%s,"
                 "\"mtime\":\"%s\"}",
                 sep, name_upper, (unsigned long)size,
                 is_dir ? "true" : "false", mtime);
  } else {
    n = snprintf(out + *out_len, out_cap - *out_len,
                 "%s{\"name\":\"%s\",\"size\":%lu,\"is_dir\":%s,"
                 "\"mtime\":null}",
                 sep, name_upper, (unsigned long)size,
                 is_dir ? "true" : "false");
  }
  if (n < 0 || (size_t)n >= out_cap - *out_len) return false;
  *out_len += (size_t)n;
  c->stream_first_entry = false;
  c->stream_entry_count++;
  return true;
}

// Build the body of one chunk. The optional `prefix` is emitted once
// at the very start (the `{"ok":true,"path":"<norm>","entries":[`
// envelope opener for the first chunk; NULL for subsequent chunks).
// Returns the body length. Side effects: may set
// c->stream_truncated and c->stream_body_done.
static size_t stream_build_body(http_conn_t *c,
                                                     const char *prefix,
                                                     char *out,
                                                     size_t out_cap) {
  size_t out_len = 0;
  if (prefix != NULL) {
    int n = snprintf(out, out_cap, "%s", prefix);
    if (n < 0 || (size_t)n >= out_cap) return 0;
    out_len = (size_t)n;
  }

  // Walk entries until cap, dir exhausted, or buffer ~full.
  while (1) {
    if (c->stream_entry_count >= HTTP_LISTING_MAX_ENTRIES) {
      c->stream_truncated = true;
      break;
    }
    if (out_len + STREAM_MAX_ENTRY_BYTES + STREAM_CLOSE_RESERVE >= out_cap) {
      // No room for the largest possible entry plus the closing
      // envelope; stop here and let the next chunk pick up. (Not done —
      // body_done stays false so we'll come back.)
      return out_len;
    }
    FILINFO finfo;
    FRESULT fr = f_readdir(&c->stream_dir, &finfo);
    if (fr != FR_OK || finfo.fname[0] == '\0') break;  // dir exhausted
    if (!stream_append_entry(c, out, out_cap, &out_len, &finfo)) {
      // Entry didn't fit even though we had reserve space — abnormal
      // (LFN ate more than expected). Drop and mark truncated.
      c->stream_truncated = true;
      break;
    }
  }

  // Dir exhausted (or cap hit). Append closing envelope.
  int n = snprintf(out + out_len, out_cap - out_len,
                   "],\"truncated\":%s}\n",
                   c->stream_truncated ? "true" : "false");
  if (n > 0 && (size_t)n < out_cap - out_len) {
    out_len += (size_t)n;
    c->stream_body_done = true;
  }
  return out_len;
}

// Send one chunk: `<hex-size>\r\n<body>\r\n`. Returns lwIP err.
static err_t __not_in_flash_func(stream_send_chunk)(http_conn_t *c,
                                                    const char *body,
                                                    size_t body_len) {
  char hdr[16];
  int hn = snprintf(hdr, sizeof(hdr), "%lX\r\n", (unsigned long)body_len);
  if (hn < 0 || hn >= (int)sizeof(hdr)) return ERR_VAL;
  // A chunk is three writes, and a client cannot make sense of a size line
  // with no body after it. Only start one the send buffer can hold whole.
  if (tcp_sndbuf(c->pcb) < (u16_t)hn + body_len + 2) {
    return ERR_MEM;
  }
  err_t err = tcp_write(c->pcb, hdr, (u16_t)hn,
                        TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE);
  if (err != ERR_OK) return err;
  if (body_len > 0) {
    err = tcp_write(c->pcb, body, (u16_t)body_len,
                    TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE);
    if (err != ERR_OK) return err;
  }
  err = tcp_write(c->pcb, "\r\n", 2, TCP_WRITE_FLAG_COPY);
  if (err != ERR_OK) return err;
  tcp_output(c->pcb);
  return ERR_OK;
}

// Send the chunked-encoding terminator (zero-length chunk).
static err_t stream_send_terminator(http_conn_t *c) {
  err_t err = tcp_write(c->pcb, "0\r\n\r\n", 5, TCP_WRITE_FLAG_COPY);
  if (err != ERR_OK) return err;
  tcp_output(c->pcb);
  return ERR_OK;
}

// Pump one round of streaming: build the next body, send it as a
// chunk, decide whether to also send the terminator and close.
// Called both from handle_files_list (initial round) and from
// srv_sent_cb (subsequent rounds, driven by peer acks).
static void stream_listing_drive(http_conn_t *c) {
  // Worst-case bytes we'd queue this round: chunk header + body +
  // CRLF + terminator. Need send buffer headroom for it.
  size_t needed = HTTP_RESPONSE_BUF_BYTES + 16 + 8;
  if (tcp_sndbuf(c->pcb) < needed) {
    return;  // try again on next sent_cb
  }

  if (c->stream_body_done) {
    // Body emitted on a previous round; just send the terminator and
    // close once it's ack'd.
    if (stream_send_terminator(c) != ERR_OK) {
      conn_close(c);
      return;
    }
    c->state = HC_DRAINING;
    return;
  }

  size_t body_len =
      stream_build_body(c, NULL, c->resp, sizeof(c->resp));
  if (stream_send_chunk(c, c->resp, body_len) != ERR_OK) {
    conn_close(c);
    return;
  }
  if (c->stream_body_done) {
    if (stream_send_terminator(c) != ERR_OK) {
      conn_close(c);
      return;
    }
    c->state = HC_DRAINING;
  }
}

static void handle_files_list(http_conn_t *c) {
  // Extract ?path=, default to "/".
  static char rel[HTTP_PATH_BUF_BYTES];
  rel[0] = '\0';
  if (c->query[0] != '\0') {
    if (!query_get(c->query, "path", rel, sizeof(rel))) {
      if (strstr(c->query, "path=") != NULL) {
        write_error(c, 400, "Bad Request", "bad_path",
                    "Malformed path query parameter");
        return;
      }
    }
  }

  static char abs_path[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_jail(rel, abs_path, sizeof(abs_path));
  if (s == NORM_BAD_PATH) {
    write_error(c, 400, "Bad Request", "bad_path", "Path not allowed");
    return;
  }
  if (s == NORM_TOO_LONG) {
    write_error(c, 400, "Bad Request", "bad_path", "Path too long");
    return;
  }

  // Canonical normalised path to echo in the envelope, and the first
  // chunk's envelope opener. Built before anything is opened or sent, so a
  // path that does not fit is still an error response, not a 200 that
  // closes with no body.
  static char norm[HTTP_PATH_BUF_BYTES];
  if (normalize_rel(rel, norm, sizeof(norm)) != NORM_OK) {
    norm[0] = '/';
    norm[1] = '\0';
  }
  static char prefix[HTTP_ONE_PATH_BODY_BYTES];
  int pn = snprintf(prefix, sizeof(prefix),
                    "{\"ok\":true,\"path\":\"%s\",\"entries\":[", norm);
  if (pn < 0 || (size_t)pn >= sizeof(prefix)) {
    write_error(c, 400, "Bad Request", "bad_path", "Path too long");
    return;
  }

  FILINFO info;
  FRESULT fr = f_stat(abs_path, &info);
  if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
    bool is_root = (rel[0] == '\0' || strcmp(rel, "/") == 0);
    if (!is_root) {
      write_error(c, 404, "Not Found", "not_found", "Path not found");
      return;
    }
  } else if (fr != FR_OK) {
    write_fs_error(c, fr, "f_stat failed");
    return;
  } else if (!(info.fattrib & AM_DIR)) {
    write_error(c, 422, "Unprocessable Entity", "is_file",
                "Path is a file; use GET /api/v1/gemdrive/files/<rel> to download");
    return;
  }

  // Open the directory for streaming. conn_close releases it.
  fr = f_opendir(&c->stream_dir, abs_path);
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_opendir failed");
    return;
  }
  c->stream_dir_open = true;
  c->stream_first_entry = true;
  c->stream_entry_count = 0;
  c->stream_truncated = false;
  c->stream_body_done = false;

  // Send status line + headers (chunked encoding, no Content-Length).
  int hn = snprintf(c->resp, sizeof(c->resp),
                    "HTTP/1.1 200 OK\r\n"
                    "Server: md-devops/%s\r\n"
                    "Connection: close\r\n"
                    "Content-Type: application/json\r\n"
                    "Transfer-Encoding: chunked\r\n"
                    "\r\n",
                    RELEASE_VERSION);
  if (hn < 0 || (size_t)hn >= sizeof(c->resp)) {
    conn_close(c);
    return;
  }
  err_t err = tcp_write(c->pcb, c->resp, (u16_t)hn,
                        TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE);
  if (err != ERR_OK) {
    conn_close(c);
    return;
  }

  // HEAD: the headers and nothing else. Not even the chunked terminator,
  // which is part of a body a HEAD answer must not have.
  if (c->is_head) {
    conn_close(c);
    return;
  }

  // First chunk: envelope opener + first batch of entries.
  size_t body_len =
      stream_build_body(c, prefix, c->resp, sizeof(c->resp));
  if (stream_send_chunk(c, c->resp, body_len) != ERR_OK) {
    conn_close(c);
    return;
  }

  c->state = HC_STREAM_LISTING;
  if (c->stream_body_done) {
    if (stream_send_terminator(c) != ERR_OK) {
      conn_close(c);
      return;
    }
    c->state = HC_DRAINING;
  }
}

// --- Folder mutation handlers ---
//
// `rel` is the URL path component AFTER /api/v1/gemdrive/folders/, possibly
// still containing percent-encoded bytes. The handlers URL-decode,
// normalise, jail, validate 8.3 on the last segment, then call FatFs.

static void write_path_error(http_conn_t *c, norm_status_t s) {
  if (s == NORM_TOO_LONG) {
    write_error(c, 400, "Bad Request", "name_too_long",
                "Path or name exceeds FAT 8.3 limits");
  } else {
    write_error(c, 400, "Bad Request", "bad_path", "Path not allowed");
  }
}

// Resolve a URL-decoded relative path into normalised form (norm) and
// FatFs absolute form (abs). Returns NORM_OK on success or a status
// the caller maps to the right HTTP error.
static norm_status_t resolve_pair(const char *url_rel, char *norm,
                                  size_t norm_cap, char *abs,
                                  size_t abs_cap) {
  char decoded[HTTP_PATH_BUF_BYTES];
  if (!url_decode(url_rel, decoded, sizeof(decoded))) return NORM_BAD_PATH;
  norm_status_t s = normalize_rel(decoded, norm, norm_cap);
  if (s != NORM_OK) return s;
  // Re-jail the now-normalised relative path.
  return resolve_jail(norm, abs, abs_cap);
}

// Test whether the FILINFO returned by f_stat indicates a directory.
// Only valid when f_stat returned FR_OK.
static bool finfo_is_dir(const FILINFO *info) {
  return (info->fattrib & AM_DIR) != 0;
}

static void handle_folder_create(http_conn_t *c, const char *url_rel) {
  static char norm[HTTP_PATH_BUF_BYTES];
  static char abs_path[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(url_rel, norm, sizeof(norm), abs_path,
                                 sizeof(abs_path));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  // Root is always present; can't create.
  if (strcmp(norm, "/") == 0) {
    write_error(c, 409, "Conflict", "conflict",
                "Root folder already exists");
    return;
  }
  // 8.3 check on the last segment (the new folder name).
  norm_status_t v = validate_8_3_last(norm);
  if (v != NORM_OK) {
    if (v == NORM_TOO_LONG) {
      write_error(c, 400, "Bad Request", "name_too_long",
                  "Folder name exceeds FAT 8.3 limits");
    } else {
      write_error(c, 400, "Bad Request", "bad_path",
                  "Folder name has illegal characters");
    }
    return;
  }
  // Check existence to disambiguate 409 (exists) vs 404 (parent missing).
  FILINFO info;
  FRESULT fr = f_stat(abs_path, &info);
  if (fr == FR_OK) {
    write_error(c, 409, "Conflict", "conflict", "Folder already exists");
    return;
  }
  if (fr != FR_NO_FILE && fr != FR_NO_PATH) {
    write_fs_error(c, fr, "f_stat failed");
    return;
  }
  fr = f_mkdir(abs_path);
  if (fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found",
                "Parent folder does not exist");
    return;
  }
  if (fr == FR_EXIST) {
    write_error(c, 409, "Conflict", "conflict", "Folder already exists");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_mkdir failed");
    return;
  }

  char body[HTTP_ONE_PATH_BODY_BYTES];
  int n = snprintf(body, sizeof(body), "{\"ok\":true,\"path\":\"%s\"}\n",
                   norm);
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(body)) n = (int)sizeof(body) - 1;
  char extra[256];
  int en = snprintf(extra, sizeof(extra),
                    "Location: /api/v1/gemdrive/folders%s\r\n", norm);
  if (en < 0 || (size_t)en >= sizeof(extra)) extra[0] = '\0';
  write_response_ex(c, 201, "Created", "application/json",
                    (extra[0] != '\0') ? extra : NULL, body, (size_t)n);
}

static void handle_folder_delete(http_conn_t *c, const char *url_rel) {
  char norm[HTTP_PATH_BUF_BYTES];
  char abs_path[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(url_rel, norm, sizeof(norm), abs_path,
                                 sizeof(abs_path));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  if (strcmp(norm, "/") == 0) {
    write_error(c, 409, "Conflict", "conflict", "Cannot delete root");
    return;
  }

  FILINFO info;
  FRESULT fr = f_stat(abs_path, &info);
  if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found", "Folder not found");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_stat failed");
    return;
  }
  if (!finfo_is_dir(&info)) {
    write_error(c, 404, "Not Found", "is_file",
                "Path is a file; use DELETE /api/v1/gemdrive/files/<rel>");
    return;
  }
  fr = f_unlink(abs_path);
  if (fr == FR_DENIED) {
    // FR_DENIED can mean: folder is non-empty, the target is locked
    // open by another FIL, or the read-only attribute is set.
    write_error(c, 409, "Conflict", "conflict",
                "Folder is not empty, locked open, or read-only");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_unlink failed");
    return;
  }
  // 204 No Content — body intentionally empty.
  write_response(c, 204, "No Content", "application/json", NULL, 0);
}

static void handle_folder_rename(http_conn_t *c, const char *url_rel) {
  if (c->content_length == 0) {
    write_error(c, 411, "Length Required", "length_required",
                "JSON body required");
    return;
  }
  // Per spec rename routes accept application/json only. The parser
  // captures the flag as it walks headers (in-place NUL-termination
  // means we can't re-scan c->hdr afterwards).
  if (!c->content_type_json) {
    write_error(c, 415, "Unsupported Media Type", "unsupported_media",
                "Content-Type must be application/json");
    return;
  }

  static char to_url[HTTP_PATH_BUF_BYTES];
  json_status_t js = json_extract_string(c->body, c->body_received, "to",
                                         to_url, sizeof(to_url));
  if (js == JSON_BAD) {
    write_error(c, 422, "Unprocessable Entity", "bad_json",
                "Malformed JSON body");
    return;
  }
  if (js != JSON_OK) {
    write_error(c, 422, "Unprocessable Entity", "unprocessable",
                "Missing or non-string `to` field");
    return;
  }

  // Resolve source.
  static char src_norm[HTTP_PATH_BUF_BYTES];
  static char src_abs[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(url_rel, src_norm, sizeof(src_norm), src_abs,
                                 sizeof(src_abs));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  if (strcmp(src_norm, "/") == 0) {
    write_error(c, 409, "Conflict", "conflict", "Cannot rename root");
    return;
  }

  // Resolve target. `to` is taken as-is (already-decoded JSON string).
  static char dst_norm[HTTP_PATH_BUF_BYTES];
  s = normalize_rel(to_url, dst_norm, sizeof(dst_norm));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  static char dst_abs[HTTP_FAT_PATH_BUF_BYTES];
  s = resolve_jail(dst_norm, dst_abs, sizeof(dst_abs));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  if (strcmp(dst_norm, "/") == 0) {
    write_error(c, 409, "Conflict", "conflict",
                "Cannot rename onto root");
    return;
  }
  // 8.3 on the new last segment.
  norm_status_t v = validate_8_3_last(dst_norm);
  if (v != NORM_OK) {
    write_path_error(c, v);
    return;
  }

  // No-op rename.
  if (strcmp(src_norm, dst_norm) == 0) {
    char body[HTTP_TWO_PATH_BODY_BYTES];
    int n = snprintf(body, sizeof(body),
                     "{\"ok\":true,\"from\":\"%s\",\"to\":\"%s\"}\n", src_norm,
                     dst_norm);
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(body)) n = (int)sizeof(body) - 1;
    write_response(c, 200, "OK", "application/json", body, (size_t)n);
    return;
  }

  // Cycle: target inside source subtree.
  size_t src_len = strlen(src_norm);
  if (strncmp(dst_norm, src_norm, src_len) == 0 && dst_norm[src_len] == '/') {
    write_error(c, 422, "Unprocessable Entity", "unprocessable",
                "Cannot rename into own descendant");
    return;
  }

  // Source must exist as a directory.
  FILINFO info;
  FRESULT fr = f_stat(src_abs, &info);
  if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found", "Folder not found");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_stat failed");
    return;
  }
  if (!finfo_is_dir(&info)) {
    write_error(c, 404, "Not Found", "is_file",
                "Path is a file; use POST /api/v1/gemdrive/files/<rel>/rename");
    return;
  }

  // Target must NOT exist.
  fr = f_stat(dst_abs, &info);
  if (fr == FR_OK) {
    write_error(c, 409, "Conflict", "conflict", "Target already exists");
    return;
  }
  if (fr != FR_NO_FILE && fr != FR_NO_PATH) {
    write_fs_error(c, fr, "f_stat failed (target)");
    return;
  }

  fr = f_rename(src_abs, dst_abs);
  if (fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found",
                "Target parent does not exist");
    return;
  }
  if (fr == FR_EXIST) {
    write_error(c, 409, "Conflict", "conflict", "Target already exists");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_rename failed");
    return;
  }

  char body[HTTP_TWO_PATH_BODY_BYTES];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"from\":\"%s\",\"to\":\"%s\"}\n", src_norm,
                   dst_norm);
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(body)) n = (int)sizeof(body) - 1;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// --- Streaming file download ---
//
// Body bytes are sent via tcp_write in chunks of up to ~1 KB driven
// by tcp_sent acks. Content-Length is known up-front (file size or
// Range slice length) so we use plain raw bytes — no chunked
// transfer-encoding. Range is supported for resumable downloads.

static void __not_in_flash_func(stream_download_drive)(http_conn_t *c) {
  if (!c->stream_file_open || c->stream_pos >= c->stream_end) {
    // Nothing left to send. Close once everything is acked.
    if (c->stream_pos >= c->stream_end) {
      c->state = HC_DRAINING;
      if (c->stream_file_open) {
        f_close(&c->stream_file);
        c->stream_file_open = false;
      }
      conn_close(c);
    }
    return;
  }

  // Pump as many chunks as fit in the current send window.
  while (c->stream_pos < c->stream_end) {
    size_t free_b = (size_t)tcp_sndbuf(c->pcb);
    if (free_b < 64) {
      return;  // wait for next sent_cb
    }
    size_t want = c->stream_end - c->stream_pos;
    if (want > sizeof(c->resp)) want = sizeof(c->resp);
    if (want > free_b) want = free_b;

    UINT got = 0;
    FRESULT fr = f_read(&c->stream_file, c->resp, (UINT)want, &got);
    if (fr != FR_OK || got == 0) {
      DPRINTF("http_server: download f_read failed (%d, got=%u)\n",
              (int)fr, (unsigned)got);
      // Body partially sent already; can't write a JSON error. Just
      // close the connection — client sees truncated stream.
      conn_close(c);
      return;
    }
    err_t err = tcp_write(c->pcb, c->resp, (u16_t)got, TCP_WRITE_FLAG_COPY);
    if (err != ERR_OK) {
      // Send buffer full or other error. f_read already advanced; we
      // need to seek back so the next round re-reads those bytes.
      f_lseek(&c->stream_file, c->stream_pos);
      if (err == ERR_MEM) return;
      conn_close(c);
      return;
    }
    tcp_output(c->pcb);
    c->stream_pos += got;
  }
}

static void handle_file_download(http_conn_t *c,
                                                      const char *url_rel) {
  // Body-stream lock. A streaming GET counts as a body request; if
  // another download or upload is already in flight, return 503.
  if (g_body_stream_busy) {
    write_error(c, 503, "Service Unavailable", "busy",
                "Another body request is in progress");
    return;
  }

  static char norm[HTTP_PATH_BUF_BYTES];
  static char abs_path[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(url_rel, norm, sizeof(norm), abs_path,
                                 sizeof(abs_path));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  if (strcmp(norm, "/") == 0) {
    write_error(c, 404, "Not Found", "not_found", "Path is root");
    return;
  }

  FILINFO info;
  FRESULT fr = f_stat(abs_path, &info);
  if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found", "File not found");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_stat failed");
    return;
  }
  if (finfo_is_dir(&info)) {
    write_error(c, 404, "Not Found", "is_directory",
                "Path is a directory; use GET /api/v1/gemdrive/files?path=<rel> to list");
    return;
  }

  uint32_t file_size = (uint32_t)info.fsize;

  // Resolve Range against the file size.
  uint32_t start = 0;
  uint32_t end_inclusive = (file_size == 0) ? 0 : (file_size - 1);
  bool partial = false;
  if (c->has_range) {
    if (c->range_invalid) {
      char extra[64];
      snprintf(extra, sizeof(extra), "Content-Range: bytes */%lu\r\n",
               (unsigned long)file_size);
      char body[200];
      int bn = snprintf(body, sizeof(body),
                        "{\"ok\":false,\"code\":\"range_invalid\","
                        "\"message\":\"Bad Range header\"}\n");
      if (bn < 0) bn = 0;
      write_response_ex(c, 416, "Range Not Satisfiable", "application/json",
                        extra, body, (size_t)bn);
      return;
    }
    if (c->range_suffix) {
      // Last N bytes (range_start holds N from "bytes=-N").
      uint32_t n = c->range_start;
      if (n == 0 || file_size == 0) {
        char extra[64];
        snprintf(extra, sizeof(extra), "Content-Range: bytes */%lu\r\n",
                 (unsigned long)file_size);
        char body[200];
        int bn = snprintf(body, sizeof(body),
                          "{\"ok\":false,\"code\":\"range_invalid\","
                          "\"message\":\"Suffix range exceeds file size\"}\n");
        if (bn < 0) bn = 0;
        write_response_ex(c, 416, "Range Not Satisfiable", "application/json",
                          extra, body, (size_t)bn);
        return;
      }
      if (n > file_size) n = file_size;
      start = file_size - n;
      end_inclusive = file_size - 1;
    } else {
      start = c->range_start;
      if (c->range_end_inclusive != 0xFFFFFFFFu &&
          c->range_end_inclusive < file_size) {
        end_inclusive = c->range_end_inclusive;
      } else {
        end_inclusive = (file_size == 0) ? 0 : (file_size - 1);
      }
    }
    if (file_size == 0 || start >= file_size || start > end_inclusive) {
      char extra[64];
      snprintf(extra, sizeof(extra), "Content-Range: bytes */%lu\r\n",
               (unsigned long)file_size);
      char body[200];
      int bn = snprintf(body, sizeof(body),
                        "{\"ok\":false,\"code\":\"range_invalid\","
                        "\"message\":\"Range outside file bounds\"}\n");
      if (bn < 0) bn = 0;
      write_response_ex(c, 416, "Range Not Satisfiable", "application/json",
                        extra, body, (size_t)bn);
      return;
    }
    partial = (start != 0) || (end_inclusive + 1 != file_size);
  }

  uint32_t send_len = (file_size == 0) ? 0 : (end_inclusive - start + 1);

  // Open the file. Released on close (normal or aborted).
  fr = f_open(&c->stream_file, abs_path, FA_READ);
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_open failed");
    return;
  }
  c->stream_file_open = true;
  if (start > 0) {
    fr = f_lseek(&c->stream_file, start);
    if (fr != FR_OK) {
      f_close(&c->stream_file);
      c->stream_file_open = false;
      write_fs_error(c, fr, "f_lseek failed");
      return;
    }
  }

  // Acquire body-stream lock.
  g_body_stream_busy = true;
  c->holds_body_lock = true;
  c->stream_pos = start;
  c->stream_end = (file_size == 0) ? 0 : (end_inclusive + 1);

  // Build status line + headers in c->resp.
  char extra[80];
  if (partial) {
    int en = snprintf(extra, sizeof(extra),
                      "Content-Range: bytes %lu-%lu/%lu\r\n",
                      (unsigned long)start, (unsigned long)end_inclusive,
                      (unsigned long)file_size);
    if (en < 0 || (size_t)en >= sizeof(extra)) extra[0] = '\0';
  } else {
    extra[0] = '\0';
  }
  int hn = snprintf(c->resp, sizeof(c->resp),
                    "HTTP/1.1 %d %s\r\n"
                    "Server: md-devops/%s\r\n"
                    "Connection: close\r\n"
                    "Accept-Ranges: bytes\r\n"
                    "%s"
                    "Content-Type: application/octet-stream\r\n"
                    "Content-Length: %lu\r\n"
                    "\r\n",
                    partial ? 206 : 200,
                    partial ? "Partial Content" : "OK", RELEASE_VERSION,
                    extra, (unsigned long)send_len);
  if (hn < 0 || (size_t)hn >= sizeof(c->resp)) {
    conn_close(c);
    return;
  }
  err_t err = tcp_write(c->pcb, c->resp, (u16_t)hn,
                        TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE);
  if (err != ERR_OK) {
    conn_close(c);
    return;
  }

  // HEAD: send headers, no body, close.
  if (c->is_head) {
    tcp_output(c->pcb);
    if (c->stream_file_open) {
      f_close(&c->stream_file);
      c->stream_file_open = false;
    }
    if (c->holds_body_lock) {
      g_body_stream_busy = false;
      c->holds_body_lock = false;
    }
    conn_close(c);
    return;
  }

  // Empty body — Content-Length: 0, no streaming round needed.
  if (send_len == 0) {
    tcp_output(c->pcb);
    if (c->stream_file_open) {
      f_close(&c->stream_file);
      c->stream_file_open = false;
    }
    if (c->holds_body_lock) {
      g_body_stream_busy = false;
      c->holds_body_lock = false;
    }
    // Nothing follows the headers, so the peer's ack of them is the end of
    // the response. Without this srv_sent_cb's HC_DRAINING branch never
    // fires and the connection sits on a slot until the idle sweep.
    c->stream_body_done = true;
    c->state = HC_DRAINING;
    return;
  }

  c->state = HC_STREAM_DOWNLOAD;
  // Pump first chunk(s) immediately.
  stream_download_drive(c);
}

// --- Streaming file upload ---
//
// PUT /api/v1/gemdrive/files/<rel>?overwrite=0|1 streams the body straight
// into FatFs as bytes arrive. The init step is invoked from
// parse_and_dispatch BEFORE the generic body-bearing block (whose
// 256-byte buffer is too small for real uploads). After validation
// and f_open, any leftover bytes from the same TCP segment as the
// headers are written immediately, then the conn enters
// HC_STREAM_UPLOAD and srv_recv_cb's upload branch keeps writing
// each pbuf chunk to the file until Content-Length bytes are in.

// An overwrite is written to a temporary file in the target's folder and
// only replaces the target once the whole body is on the card:
// FA_CREATE_ALWAYS on the target itself truncated it before any byte
// arrived, and an aborted upload then deleted it. The ST sees the folder
// as its GEMDRIVE drive, so the name is a valid 8.3 name; the digit is
// the connection's slot.
_Static_assert(HTTP_SERVER_MAX_CONNECTIONS <= 10,
               "upload temporary names carry a one-digit slot");

static bool upload_temp_path(const http_conn_t *c, const char *abs_path,
                             char *out, size_t out_cap) {
  const char *slash = strrchr(abs_path, '/');
  int dir_len = (slash != NULL) ? (int)(slash - abs_path) : 0;
  int n = snprintf(out, out_cap, "%.*s/UPLOAD~%u.TMP", dir_len, abs_path,
                   (unsigned)(c - g_conns));
  return n > 0 && (size_t)n < out_cap;
}

// Replace the target with the finished temporary file. Returns false
// after writing the error response. The temporary file is removed on
// failure, unless the target is already gone and it is the only copy.
static bool upload_replace_target(http_conn_t *c) {
  static char final_abs[HTTP_FAT_PATH_BUF_BYTES];
  if (resolve_jail(c->upload_norm, final_abs, sizeof(final_abs)) !=
      NORM_OK) {
    f_unlink(c->upload_abs);
    write_error(c, 500, "Internal Server Error", "internal_error",
                "Upload target no longer resolves; upload discarded");
    return false;
  }
  FRESULT fr = f_unlink(final_abs);
  if (fr != FR_OK && fr != FR_NO_FILE) {
    f_unlink(c->upload_abs);
    if (fr == FR_DENIED || fr == FR_LOCKED) {
      write_error(c, 409, "Conflict", "conflict",
                  "File is open elsewhere or marked read-only; "
                  "upload discarded");
    } else {
      write_fs_error(c, fr, "f_unlink failed; upload discarded");
    }
    return false;
  }
  fr = f_rename(c->upload_abs, final_abs);
  if (fr != FR_OK) {
    write_fs_error(c, fr,
                   "f_rename failed; upload kept under its temporary name");
    return false;
  }
  return true;
}

// Send the success response. Closes the FIL cleanly first so
// conn_close's interrupted-upload cleanup path (which unlinks) does
// NOT fire on success. If f_close fails we surface a 500 and unlink
// the partial file — leaving the upload's lock entry in FatFs's
// lock table (FF_FS_LOCK in ffconf.h) would block any future delete
// or overwrite of the same name until the next power cycle.
static void upload_finish_ok(http_conn_t *c) {
  uint32_t start_us = time_us_32();
  FRESULT close_fr = FR_OK;
  if (c->upload_file_open) {
    close_fr = f_close(&c->upload_file);
    c->upload_file_open = (close_fr != FR_OK);
  }
  if (c->holds_body_lock) {
    g_body_stream_busy = false;
    c->holds_body_lock = false;
  }
  if (close_fr != FR_OK) {
    DPRINTF("http_server: upload f_close failed (%d)\n", (int)close_fr);
    write_fs_error(c, close_fr,
                   upload_discard(c)
                       ? "f_close failed; partial upload removed"
                       : "f_close failed; partial upload left on the card");
    return;
  }
  if (c->upload_to_temp && !upload_replace_target(c)) return;
  uint32_t size = c->upload_received;
  // Both have to stay well under the watchdog's 8 s.
  DPRINTF("http_server: upload of %lu bytes, slowest write %lu ms, end %lu ms\n",
          (unsigned long)size, (unsigned long)(c->upload_longest_us / 1000u),
          (unsigned long)((time_us_32() - start_us) / 1000u));
  char body[HTTP_ONE_PATH_BODY_BYTES];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"path\":\"%s\",\"size\":%lu}\n",
                   c->upload_norm, (unsigned long)size);
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(body)) n = (int)sizeof(body) - 1;
  if (c->upload_was_overwrite) {
    write_response(c, 200, "OK", "application/json", body, (size_t)n);
  } else {
    char extra[256];
    int en = snprintf(extra, sizeof(extra),
                      "Location: /api/v1/gemdrive/files%s\r\n", c->upload_norm);
    if (en < 0 || (size_t)en >= sizeof(extra)) extra[0] = '\0';
    write_response_ex(c, 201, "Created", "application/json",
                      (extra[0] != '\0') ? extra : NULL, body, (size_t)n);
  }
}

// Validate path, parse query, open the file, write any leftover body
// bytes that arrived in the same TCP segment as the headers. Returns
// true on success (caller transitions to HC_STREAM_UPLOAD or, if the
// upload was already complete after the leftover write, calls
// upload_finish_ok); false means upload_init wrote the error response
// itself and the caller should just return.
static bool handle_file_upload_init(http_conn_t *c, struct pbuf *seg,
                                    size_t body_off, size_t leftover) {
  // A streaming PUT is dispatched before route(), so it makes route()'s
  // no-card check itself: without a card it went on to f_stat and answered
  // whatever that failed with.
  if (!sdcard_isMounted()) {
    write_no_card(c);
    return false;
  }

  // Single-streamer lock.
  if (g_body_stream_busy) {
    write_error(c, 503, "Service Unavailable", "busy",
                "Another body request is in progress");
    return false;
  }

  // Extract <rel> from /api/v1/gemdrive/files/<rel>; strip the trailing
  // /rename action suffix (which is POST-only — PUT here is 405).
  static const char prefix[] = "/api/v1/gemdrive/files/";
  static const size_t prefix_len = sizeof(prefix) - 1;
  const char *url_rel = c->path + prefix_len;
  if (url_rel[0] == '\0') {
    write_error(c, 404, "Not Found", "not_found", "Route not found");
    return false;
  }
  size_t rel_len = strlen(url_rel);
  if (rel_len > 7 &&
      memcmp(url_rel + rel_len - 7, "/rename", 7) == 0) {
    write_405(c, "POST");
    return false;
  }

  // PUT requires Content-Length (chunked TE was already rejected).
  if (!c->has_content_length) {
    write_error(c, 411, "Length Required", "length_required",
                "PUT requires Content-Length");
    return false;
  }
  if (c->content_length > HTTP_MAX_UPLOAD_BYTES) {
    write_error(c, 413, "Payload Too Large", "payload_too_large",
                "File exceeds the 64 MB upload cap");
    return false;
  }

  // Resolve and jail the path.
  char norm[HTTP_PATH_BUF_BYTES];
  char abs_path[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(url_rel, norm, sizeof(norm), abs_path,
                                 sizeof(abs_path));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return false;
  }
  if (strcmp(norm, "/") == 0) {
    write_error(c, 409, "Conflict", "conflict", "Cannot PUT root");
    return false;
  }
  norm_status_t v = validate_8_3_last(norm);
  if (v != NORM_OK) {
    write_path_error(c, v);
    return false;
  }

  // Parse ?overwrite=0|1 (default 0).
  bool overwrite = false;
  if (c->query[0] != '\0') {
    char ov[8];
    if (query_get(c->query, "overwrite", ov, sizeof(ov))) {
      if (strcmp(ov, "0") == 0) {
        overwrite = false;
      } else if (strcmp(ov, "1") == 0) {
        overwrite = true;
      } else {
        write_error(c, 400, "Bad Request", "bad_query",
                    "overwrite must be 0 or 1");
        return false;
      }
    }
  }

  // Stat target. is_directory blocks PUT regardless of overwrite.
  FILINFO info;
  FRESULT fr = f_stat(abs_path, &info);
  bool exists = (fr == FR_OK);
  if (exists && finfo_is_dir(&info)) {
    write_error(c, 409, "Conflict", "is_directory",
                "Target path is a directory");
    return false;
  }
  if (exists && !overwrite) {
    write_error(c, 409, "Conflict", "conflict",
                "File exists; pass ?overwrite=1 to replace");
    return false;
  }
  if (fr != FR_OK && fr != FR_NO_FILE && fr != FR_NO_PATH) {
    write_fs_error(c, fr, "f_stat failed");
    return false;
  }

  // An overwrite goes to the temporary file (see upload_temp_path). A
  // target that is itself named like it is written in place.
  const char *write_path = abs_path;
  static char temp_path[HTTP_FAT_PATH_BUF_BYTES];
  if (exists) {
    if (!upload_temp_path(c, abs_path, temp_path, sizeof(temp_path))) {
      write_path_error(c, NORM_TOO_LONG);
      return false;
    }
    if (strcmp(temp_path, abs_path) != 0) write_path = temp_path;
  }

  // Open for write. FA_CREATE_ALWAYS creates a new file or truncates.
  fr = f_open(&c->upload_file, write_path, FA_WRITE | FA_CREATE_ALWAYS);
  if (fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found",
                "Parent folder does not exist");
    return false;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_open failed");
    return false;
  }
  c->upload_file_open = true;
  c->upload_was_overwrite = exists;
  c->upload_to_temp = (write_path != abs_path);
  c->upload_received = 0;
  // Stash the canonical path for the response Location header.
  size_t nlen = strlen(norm);
  if (nlen >= sizeof(c->upload_norm)) nlen = sizeof(c->upload_norm) - 1;
  memcpy(c->upload_norm, norm, nlen);
  c->upload_norm[nlen] = '\0';
  // Stash the file being written for cleanup unlink on abort.
  size_t alen = strlen(write_path);
  if (alen >= sizeof(c->upload_abs)) alen = sizeof(c->upload_abs) - 1;
  memcpy(c->upload_abs, write_path, alen);
  c->upload_abs[alen] = '\0';

  // Acquire body-stream lock — released by upload_finish_ok or
  // conn_close.
  g_body_stream_busy = true;
  c->holds_body_lock = true;

  // Write any leftover bytes that arrived in the same TCP segment as
  // the headers.
  if (leftover > 0) {
    if (!upload_drain_pbuf(c, seg, body_off, leftover, &fr)) {
      write_upload_error(c, fr);
      return false;
    }
    c->upload_received = (uint32_t)leftover;
  }
  return true;
}

// --- File mutation handlers ---
//
// Mirror the folder routes but enforce that the resolved path is a
// regular file. Cross-namespace responses (e.g. DELETE /files/<dir>)
// return 404 with an `is_directory` code so the client can detect it
// and switch namespace.

static void handle_file_delete(http_conn_t *c,
                                                    const char *url_rel) {
  char norm[HTTP_PATH_BUF_BYTES];
  char abs_path[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(url_rel, norm, sizeof(norm), abs_path,
                                 sizeof(abs_path));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  if (strcmp(norm, "/") == 0) {
    write_error(c, 404, "Not Found", "not_found", "Cannot delete root");
    return;
  }
  FILINFO info;
  FRESULT fr = f_stat(abs_path, &info);
  if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found", "File not found");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_stat failed");
    return;
  }
  if (finfo_is_dir(&info)) {
    write_error(c, 404, "Not Found", "is_directory",
                "Path is a directory; use DELETE /api/v1/gemdrive/folders/<rel>");
    return;
  }
  fr = f_unlink(abs_path);
  if (fr == FR_DENIED) {
    // FatFs returns FR_DENIED when the target is open elsewhere
    // (e.g. GEMDRIVE on the ST side still holds it) or when its
    // read-only attribute is set. Either way the client can do
    // something about it (close the file, clear RO flag) so this is
    // 409 conflict, not a 500.
    write_error(c, 409, "Conflict", "conflict",
                "File is open elsewhere or marked read-only");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_unlink failed");
    return;
  }
  // 204 No Content.
  write_response(c, 204, "No Content", "application/json", NULL, 0);
}

static void handle_file_rename(http_conn_t *c,
                                                    const char *url_rel) {
  if (c->content_length == 0) {
    write_error(c, 411, "Length Required", "length_required",
                "JSON body required");
    return;
  }
  if (!c->content_type_json) {
    write_error(c, 415, "Unsupported Media Type", "unsupported_media",
                "Content-Type must be application/json");
    return;
  }

  static char to_url[HTTP_PATH_BUF_BYTES];
  json_status_t js = json_extract_string(c->body, c->body_received, "to",
                                         to_url, sizeof(to_url));
  if (js == JSON_BAD) {
    write_error(c, 422, "Unprocessable Entity", "bad_json",
                "Malformed JSON body");
    return;
  }
  if (js != JSON_OK) {
    write_error(c, 422, "Unprocessable Entity", "unprocessable",
                "Missing or non-string `to` field");
    return;
  }

  // Resolve source.
  static char src_norm[HTTP_PATH_BUF_BYTES];
  static char src_abs[HTTP_FAT_PATH_BUF_BYTES];
  norm_status_t s = resolve_pair(url_rel, src_norm, sizeof(src_norm), src_abs,
                                 sizeof(src_abs));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  if (strcmp(src_norm, "/") == 0) {
    write_error(c, 404, "Not Found", "not_found", "Cannot rename root");
    return;
  }

  // Resolve target. `to` was JSON-decoded already so we run it through
  // normalize_rel directly (no URL-decoding needed).
  static char dst_norm[HTTP_PATH_BUF_BYTES];
  s = normalize_rel(to_url, dst_norm, sizeof(dst_norm));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  static char dst_abs[HTTP_FAT_PATH_BUF_BYTES];
  s = resolve_jail(dst_norm, dst_abs, sizeof(dst_abs));
  if (s != NORM_OK) {
    write_path_error(c, s);
    return;
  }
  if (strcmp(dst_norm, "/") == 0) {
    write_error(c, 409, "Conflict", "conflict",
                "Cannot rename onto root");
    return;
  }
  norm_status_t v = validate_8_3_last(dst_norm);
  if (v != NORM_OK) {
    write_path_error(c, v);
    return;
  }

  // Source must exist as a regular file.
  FILINFO info;
  FRESULT fr = f_stat(src_abs, &info);
  if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found", "File not found");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_stat failed");
    return;
  }
  if (finfo_is_dir(&info)) {
    write_error(c, 404, "Not Found", "is_directory",
                "Path is a directory; use POST /api/v1/gemdrive/folders/<rel>/rename");
    return;
  }

  // No-op rename.
  if (strcmp(src_norm, dst_norm) == 0) {
    char body[HTTP_TWO_PATH_BODY_BYTES];
    int n = snprintf(body, sizeof(body),
                     "{\"ok\":true,\"from\":\"%s\",\"to\":\"%s\"}\n", src_norm,
                     dst_norm);
    if (n < 0) n = 0;
    if ((size_t)n >= sizeof(body)) n = (int)sizeof(body) - 1;
    write_response(c, 200, "OK", "application/json", body, (size_t)n);
    return;
  }

  // Target must NOT exist.
  fr = f_stat(dst_abs, &info);
  if (fr == FR_OK) {
    write_error(c, 409, "Conflict", "conflict", "Target already exists");
    return;
  }
  if (fr != FR_NO_FILE && fr != FR_NO_PATH) {
    write_fs_error(c, fr, "f_stat failed (target)");
    return;
  }

  fr = f_rename(src_abs, dst_abs);
  if (fr == FR_NO_PATH) {
    write_error(c, 404, "Not Found", "not_found",
                "Target parent does not exist");
    return;
  }
  if (fr == FR_EXIST) {
    write_error(c, 409, "Conflict", "conflict", "Target already exists");
    return;
  }
  if (fr != FR_OK) {
    write_fs_error(c, fr, "f_rename failed");
    return;
  }

  char body[HTTP_TWO_PATH_BODY_BYTES];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":true,\"from\":\"%s\",\"to\":\"%s\"}\n", src_norm,
                   dst_norm);
  if (n < 0) n = 0;
  if ((size_t)n >= sizeof(body)) n = (int)sizeof(body) - 1;
  write_response(c, 200, "OK", "application/json", body, (size_t)n);
}

// --- Route table ---

#define M_GET (1u << HM_GET)
#define M_HEAD (1u << HM_HEAD)
#define M_POST (1u << HM_POST)
#define M_PUT (1u << HM_PUT)
#define M_DELETE (1u << HM_DELETE)

typedef void (*route_handler_fn)(http_conn_t *c);

typedef struct {
  const char *path;        // exact match
  uint8_t methods_mask;    // bitmask of allowed verbs (M_*)
  route_handler_fn handler;
} route_t;

static const route_t g_routes[] = {
    {"/api/v1/ping", M_GET | M_HEAD, handle_ping},
    {"/api/v1/gemdrive/volume", M_GET | M_HEAD, handle_volume},
    {"/api/v1/gemdrive/files", M_GET | M_HEAD, handle_files_list},
    {"/api/v1/runner", M_GET | M_HEAD, handle_runner_status},
    {"/api/v1/debug", M_GET | M_HEAD, handle_debug_status},
    {"/api/v1/debug/log", M_GET | M_HEAD, handle_debug_log},
    {"/api/v1/rom4", M_GET | M_HEAD | M_PUT, handle_rom4},
    {"/api/v1/rom4/data", M_GET | M_HEAD, handle_rom4_data},
    {"/api/v1/system/health", M_GET | M_HEAD, handle_system_health},
    {"/api/v1/system/machine", M_GET | M_HEAD, handle_system_machine},
#if defined(_DEBUG) && (_DEBUG != 0)
    {"/api/v1/debug/test/panic", M_POST, handle_debug_test},
    {"/api/v1/debug/test/hardfault", M_POST, handle_debug_test},
    {"/api/v1/debug/test/hang", M_POST, handle_debug_test},
    {"/api/v1/debug/test/stall", M_POST, handle_debug_test},
    {"/api/v1/debug/test/stack-overflow", M_POST, handle_debug_test},
    {"/api/v1/debug/test/http-hang", M_POST, handle_debug_test},
#endif
};

#define ROUTES_COUNT (sizeof(g_routes) / sizeof(g_routes[0]))

// Build an "Allow:" header value string from a methods mask.
static void format_allow(uint8_t mask, char *out, size_t out_cap) {
  out[0] = '\0';
  size_t off = 0;
  const struct {
    uint8_t bit;
    const char *name;
  } table[] = {
      {M_GET, "GET"},     {M_HEAD, "HEAD"},     {M_POST, "POST"},
      {M_PUT, "PUT"},     {M_DELETE, "DELETE"},
  };
  for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++) {
    if (mask & table[i].bit) {
      int n = snprintf(out + off, out_cap - off, "%s%s",
                       (off == 0) ? "" : ", ", table[i].name);
      if (n < 0 || (size_t)n >= out_cap - off) return;
      off += (size_t)n;
    }
  }
}

// Detect a trailing "/rename" action suffix and (if present) chop it
// off in place by NUL-terminating before the slash. Returns true if
// the action was chopped.
static bool strip_rename_action(char *rel) {
  size_t len = strlen(rel);
  static const char suffix[] = "/rename";
  static const size_t suffix_len = sizeof(suffix) - 1;
  if (len > suffix_len && memcmp(rel + len - suffix_len, suffix, suffix_len) == 0) {
    rel[len - suffix_len] = '\0';
    return true;
  }
  return false;
}

static void route(http_conn_t *c) {
  health_setPhase(HEALTH_PHASE_HTTP_REQUEST);

  // Everything under /gemdrive needs the card, and so does loading a program
  // from it. One check here is what keeps the answer identical across volume,
  // listings, downloads, uploads, folder operations and the Runner.
  static const char gemdrive_prefix[] = "/api/v1/gemdrive";
  static const char runner_load_prefix[] = "/api/v1/runner/load";
  static const char runner_run_prefix[] = "/api/v1/runner/run";
  if (!sdcard_isMounted() &&
      (strncmp(c->path, gemdrive_prefix, sizeof(gemdrive_prefix) - 1) == 0 ||
       strncmp(c->path, runner_load_prefix, sizeof(runner_load_prefix) - 1) ==
           0 ||
       strncmp(c->path, runner_run_prefix, sizeof(runner_run_prefix) - 1) ==
           0)) {
    write_no_card(c);
    return;
  }

  // HEAD is treated as GET for matching purposes (the dispatcher
  // suppresses the body during write).
  uint8_t method_bit =
      (uint8_t)(1u << (c->method == HM_HEAD ? (uint8_t)HM_GET
                                            : (uint8_t)c->method));

  // Exact-match routes (read-only endpoints from S1+S2).
  for (size_t i = 0; i < ROUTES_COUNT; i++) {
    if (strcmp(c->path, g_routes[i].path) != 0) continue;
    uint8_t allowed = g_routes[i].methods_mask;
    bool verb_ok = (c->method == HM_HEAD) ? ((allowed & M_GET) != 0)
                                          : ((allowed & method_bit) != 0);
    if (verb_ok) {
      g_routes[i].handler(c);
      return;
    }
    char allow[40];
    format_allow(allowed, allow, sizeof(allow));
    write_405(c, allow);
    return;
  }

  // Prefix routes: /api/v1/gemdrive/folders/<rel> [+ /rename action].
  static const char folders_prefix[] = "/api/v1/gemdrive/folders/";
  static const size_t folders_prefix_len = sizeof(folders_prefix) - 1;
  if (strncmp(c->path, folders_prefix, folders_prefix_len) == 0) {
    char *rel = c->path + folders_prefix_len;
    bool is_rename = strip_rename_action(rel);
    if (rel[0] == '\0') {
      write_error(c, 404, "Not Found", "not_found", "Route not found");
      return;
    }
    if (is_rename) {
      if (c->method == HM_POST) {
        handle_folder_rename(c, rel);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (c->method == HM_POST) {
      handle_folder_create(c, rel);
      return;
    }
    if (c->method == HM_DELETE) {
      handle_folder_delete(c, rel);
      return;
    }
    write_405(c, "POST, DELETE");
    return;
  }

  // Prefix routes: /api/v1/gemdrive/files/<rel> [+ /rename action]. The
  // exact-match /api/v1/gemdrive/files (no trailing slash) is the listing
  // endpoint and is handled by g_routes above; only the slash-prefixed
  // form falls through here.
  static const char files_prefix[] = "/api/v1/gemdrive/files/";
  static const size_t files_prefix_len = sizeof(files_prefix) - 1;
  if (strncmp(c->path, files_prefix, files_prefix_len) == 0) {
    char *rel = c->path + files_prefix_len;
    bool is_rename = strip_rename_action(rel);
    if (rel[0] == '\0') {
      write_error(c, 404, "Not Found", "not_found", "Route not found");
      return;
    }
    if (is_rename) {
      if (c->method == HM_POST) {
        handle_file_rename(c, rel);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (c->method == HM_GET || c->method == HM_HEAD) {
      handle_file_download(c, rel);
      return;
    }
    if (c->method == HM_DELETE) {
      handle_file_delete(c, rel);
      return;
    }
    write_405(c, "GET, HEAD, DELETE");
    return;
  }

  // Prefix routes: /api/v1/runner/<action>. The exact-match
  // /api/v1/runner endpoint (status query) is in g_routes above; only
  // the slash-prefixed action paths fall through here.
  static const char runner_prefix[] = "/api/v1/runner/";
  static const size_t runner_prefix_len = sizeof(runner_prefix) - 1;
  if (strncmp(c->path, runner_prefix, runner_prefix_len) == 0) {
    const char *action = c->path + runner_prefix_len;
    if (strcmp(action, "reset") == 0) {
      if (c->method == HM_POST) {
        handle_runner_reset(c);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (strcmp(action, "run") == 0) {
      if (c->method == HM_POST) {
        handle_runner_run(c);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (strcmp(action, "load") == 0) {
      if (c->method == HM_POST) {
        handle_runner_load(c);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (strcmp(action, "exec") == 0) {
      if (c->method == HM_POST) {
        handle_runner_exec(c);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (strcmp(action, "unload") == 0) {
      if (c->method == HM_POST) {
        handle_runner_unload(c);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (strcmp(action, "cd") == 0) {
      if (c->method == HM_POST) {
        handle_runner_cd(c);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (strcmp(action, "res") == 0) {
      if (c->method == HM_POST) {
        handle_runner_res(c);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (strcmp(action, "meminfo") == 0) {
      if (c->method == HM_GET || c->method == HM_HEAD) {
        handle_runner_meminfo(c);
        return;
      }
      write_405(c, "GET");
      return;
    }
    if (strcmp(action, "adv") == 0) {
      if (c->method == HM_GET || c->method == HM_HEAD) {
        handle_runner_adv_status(c);
        return;
      }
      write_405(c, "GET");
      return;
    }
    if (strcmp(action, "adv/meminfo") == 0) {
      if (c->method == HM_POST) {
        handle_runner_adv_meminfo(c);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (strcmp(action, "adv/jump") == 0) {
      if (c->method == HM_POST) {
        handle_runner_adv_jump(c);
        return;
      }
      write_405(c, "POST");
      return;
    }
    if (strcmp(action, "adv/load") == 0) {
      // Streaming POST is handled in parse_and_dispatch via the
      // special-case before HC_READ_BODY; reaching this branch means
      // the request used the wrong method (the streaming path bypasses
      // the route table entirely for HM_POST).
      write_405(c, "POST");
      return;
    }
    write_error(c, 404, "Not Found", "not_found", "Route not found");
    return;
  }

  write_error(c, 404, "Not Found", "not_found", "Route not found");
}

// --- Response writers ---

// Try to hand the buffered response to lwIP. ERR_MEM means it queued
// nothing (core/tcp_out.c) and the application is expected to wait for the
// peer to acknowledge what is already in flight and try again -- so leave
// resp_queued false and let the poll callback come back to it. Dropping the
// response and closing, as this used to do, loses a reply the client is
// still waiting for.
static void __not_in_flash_func(send_buffered_try)(http_conn_t *c) {
  if (c->pcb == NULL || c->resp_queued) {
    return;
  }
  err_t err =
      tcp_write(c->pcb, c->resp, (u16_t)c->resp_len, TCP_WRITE_FLAG_COPY);
  if (err == ERR_OK) {
    c->resp_queued = true;
    tcp_output(c->pcb);
    return;
  }
  if (err == ERR_MEM) {
    return;  // nothing queued; srv_poll_cb retries, the idle sweep gives up
  }
  DPRINTF("http_server: tcp_write failed: %d\n", err);
  conn_close(c);
}

static void __not_in_flash_func(send_buffered)(http_conn_t *c) {
  c->state = HC_WRITE_RESPONSE;
  c->resp_sent = 0;
  c->resp_queued = false;
  send_buffered_try(c);
}

// Write a response with optional extra header lines (each must end
// with "\r\n"). Pass NULL for no extras. Used for 201 Created (which
// also emits a Location header) and 405 (which emits Allow:).
static void write_response_ex(http_conn_t *c, int status, const char *reason,
                              const char *content_type,
                              const char *extra_headers, const char *body,
                              size_t body_len) {
  // Every body passed here is text built by snprintf, so it ends at its NUL
  // even when a caller hands over snprintf's would-be length for a body that
  // did not fit. Never read past it. A NULL body keeps its length: HEAD
  // answers advertise a body they do not send.
  if (body != NULL) body_len = strnlen(body, body_len);
  char *out = c->resp;
  size_t cap = sizeof(c->resp);
  int n = snprintf(out, cap,
                   "HTTP/1.1 %d %s\r\n"
                   "Server: md-devops/%s\r\n"
                   "Connection: close\r\n"
                   "%s"
                   "Content-Type: %s\r\n"
                   "Content-Length: %zu\r\n"
                   "\r\n",
                   status, reason, RELEASE_VERSION,
                   (extra_headers != NULL) ? extra_headers : "", content_type,
                   body_len);
  if (n < 0 || (size_t)n >= cap) {
    DPRINTF("http_server: response headers too large for buffer\n");
    conn_close(c);
    return;
  }
  if (!c->is_head && body != NULL && body_len > 0) {
    if ((size_t)n + body_len >= cap) {
      DPRINTF("http_server: response body too large for static buffer\n");
      conn_close(c);
      return;
    }
    memcpy(out + n, body, body_len);
    n += (int)body_len;
  }
  c->resp_len = (size_t)n;
  send_buffered(c);
}

static void write_response(http_conn_t *c, int status, const char *reason,
                           const char *content_type, const char *body,
                           size_t body_len) {
  write_response_ex(c, status, reason, content_type, NULL, body, body_len);
}

static void write_error(http_conn_t *c, int status, const char *reason,
                        const char *code_symbol, const char *message) {
  char body[256];
  int n = snprintf(body, sizeof(body),
                   "{\"ok\":false,\"code\":\"%s\",\"message\":\"%s\"}\n",
                   code_symbol, message);
  if (n < 0) {
    n = 0;
  }
  // Everything that answers 503 is worth retrying, and says so.
  write_response_ex(c, status, reason, "application/json",
                    (status == 503) ? "Retry-After: 1\r\n" : NULL, body,
                    (size_t)n);
}

// A FatFs call failed. With the malloc panic off FatFs can
// report FR_NOT_ENOUGH_CORE instead of the device dying, so report that apart
// from a disk fault: the caller can retry when memory frees up.
// Every SD endpoint answers a missing card the same way.
// Before this, /volume said 503 "busy" while a listing said 500 "disk_error"
// for the same missing card, and a listing could even answer 200 with an empty
// directory from FatFs's cache.
static void write_no_card(http_conn_t *c) {
  write_error(c, 503, "Service Unavailable", "no_sd_card",
              "No SD card mounted");
}

static void write_fs_error(http_conn_t *c, FRESULT fr, const char *message) {
  // A disk error may mean the card is gone; let the SD layer start retrying
  // the mount.
  sdcard_noteResult(fr);
  // If that is what happened, say so rather than reporting a disk fault: the
  // card being out is a different thing from the card being broken.
  if (!sdcard_isMounted()) {
    write_no_card(c);
    return;
  }
  if (fr == FR_NOT_ENOUGH_CORE) {
    write_error(c, 503, "Service Unavailable", "insufficient_memory", message);
    return;
  }
  // FatFs's lock table is shared with GEMDRIVE (FF_FS_LOCK in ffconf.h). A
  // full table means the ST is holding its share right now, so this is also
  // worth retrying rather than a disk fault.
  if (fr == FR_TOO_MANY_OPEN_FILES) {
    write_error(c, 503, "Service Unavailable", "too_many_open_files", message);
    return;
  }
  // The file is open, on the ST or by another request: nothing is wrong with
  // the card, and the same request may work once it is closed.
  if (fr == FR_LOCKED) {
    write_error(c, 409, "Conflict", "conflict", message);
    return;
  }
  write_error(c, 500, "Internal Server Error", "disk_error", message);
}

// An upload's f_write came up short. FatFs reports a full card as FR_OK with
// fewer bytes written than asked.
static void write_upload_error(http_conn_t *c, FRESULT fr) {
  char message[80];
  snprintf(message, sizeof(message), "%s; partial upload %s",
           (fr == FR_OK) ? "The SD card is full" : "f_write failed",
           upload_discard(c) ? "removed" : "left on the card");
  write_fs_error(c, fr, message);
}

static void write_405(http_conn_t *c, const char *allow) {
  char body[160];
  int bn = snprintf(body, sizeof(body),
                    "{\"ok\":false,\"code\":\"method_not_allowed\","
                    "\"message\":\"Method not allowed; see Allow header\"}\n");
  if (bn < 0) bn = 0;
  char extra[64];
  int en = snprintf(extra, sizeof(extra), "Allow: %s\r\n", allow);
  if (en < 0 || (size_t)en >= sizeof(extra)) {
    conn_close(c);
    return;
  }
  write_response_ex(c, 405, "Method Not Allowed", "application/json", extra,
                    body, (size_t)bn);
}
