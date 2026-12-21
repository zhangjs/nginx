
/*
 * Copyright (C) Maxim Dounin
 * Copyright (C) Nginx, Inc.
 */


#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>
#include <ngx_http_proxy_module.h>


#define NGX_HTTP_PROXY_V2_MAX_CONTROL_BUFS  1000
#define NGX_HTTP_PROXY_V2_READ_BUDGET       262144
#define NGX_HTTP_PROXY_V2_READ_STEPS        64
#define NGX_HTTP_PROXY_V2_MAX_EARLY_HINTS   16
#define NGX_HTTP_PROXY_V2_WRITE_BATCH       262144

#define NGX_HTTP_PROXY_V2_INIT_WINDOW        131072
#define NGX_HTTP_PROXY_V2_MAX_STREAM_WINDOW  4194304
#define NGX_HTTP_PROXY_V2_CONN_WINDOW        16777216

#define NGX_HTTP_PROXY_V2_CONTROL_BUDGET    16384
#define NGX_HTTP_PROXY_V2_MAX_STREAM_ID     0x7fffffff

#define NGX_HTTP_PROXY_V2_NO_ERROR          0x0
#define NGX_HTTP_PROXY_V2_PROTOCOL_ERROR    0x1
#define NGX_HTTP_PROXY_V2_INTERNAL_ERROR    0x2
#define NGX_HTTP_PROXY_V2_FLOW_CTRL_ERROR   0x3
#define NGX_HTTP_PROXY_V2_STREAM_CLOSED     0x5
#define NGX_HTTP_PROXY_V2_REFUSED_STREAM    0x7
#define NGX_HTTP_PROXY_V2_CANCEL            0x8

/* an error confined to a stream (RFC 9113, Section 5.4.2) */
#define NGX_HTTP_PROXY_V2_STREAM_ERROR      -10


#define NGX_HTTP_PROXY_V2_CONNECTION_START(stream_window, conn_delta)         \
    NGX_HTTP_V2_PREFACE                                                       \
    "\x00\x00\x12\x04\x00\x00\x00\x00\x00"     /* settings frame */           \
    "\x00\x01\x00\x00\x00\x00"                 /* header table size */        \
    "\x00\x02\x00\x00\x00\x00"                 /* disable push */             \
    "\x00\x04" stream_window                   /* initial window size */      \
    "\x00\x00\x04\x08\x00\x00\x00\x00\x00"     /* window update frame */      \
    conn_delta


static const u_char  ngx_http_proxy_v2_preface[] =
    NGX_HTTP_PROXY_V2_CONNECTION_START("\x00\x40\x00\x00", "\x7f\xff\x00\x00");

static const u_char  ngx_http_proxy_v2_shared_preface[] =
    NGX_HTTP_PROXY_V2_CONNECTION_START("\x00\x02\x00\x00", "\x00\xff\x00\x01");


/*
 * The outcome of a stream that failed, set once, when the failure happens:
 *
 *   refused       not processed by the upstream, retried, not a peer
 *                 failure: REFUSED_STREAM, GOAWAY with NO_ERROR, no more
 *                 stream identifiers;
 *   reset         reset by the upstream: a failure of the request;
 *   stream        reset on a stream error: an invalid response;
 *
 * and failures caused by the session, reported to the balancer once
 * per session:
 *
 *   unprocessed   not processed: GOAWAY with an error, or the session
 *                 failed before the stream was opened; retried;
 *   frame         a frame of the stream failed the session;
 *   eof           the session ended before the stream;
 *   protocol      the session failed on an invalid frame, not of the
 *                 stream;
 *   transport     the transport failed.
 *
 * A complete response is delivered even if the session fails later.
 */

#define NGX_HTTP_PROXY_V2_FAILURE_RETRYABLE  0x10
#define NGX_HTTP_PROXY_V2_FAILURE_SESSION    0x20
#define NGX_HTTP_PROXY_V2_FAILURE_INVALID    0x40

typedef enum {
    NGX_HTTP_PROXY_V2_FAILURE_NONE = 0,
    NGX_HTTP_PROXY_V2_FAILURE_REFUSED = 1 | NGX_HTTP_PROXY_V2_FAILURE_RETRYABLE,
    NGX_HTTP_PROXY_V2_FAILURE_RESET = 2 | NGX_HTTP_PROXY_V2_FAILURE_INVALID,
    NGX_HTTP_PROXY_V2_FAILURE_STREAM = 3 | NGX_HTTP_PROXY_V2_FAILURE_INVALID,
    NGX_HTTP_PROXY_V2_FAILURE_UNPROCESSED =
        4 | NGX_HTTP_PROXY_V2_FAILURE_RETRYABLE
          | NGX_HTTP_PROXY_V2_FAILURE_SESSION,
    NGX_HTTP_PROXY_V2_FAILURE_FRAME =
        5 | NGX_HTTP_PROXY_V2_FAILURE_SESSION
          | NGX_HTTP_PROXY_V2_FAILURE_INVALID,
    NGX_HTTP_PROXY_V2_FAILURE_EOF = 6 | NGX_HTTP_PROXY_V2_FAILURE_SESSION,
    NGX_HTTP_PROXY_V2_FAILURE_PROTOCOL =
        7 | NGX_HTTP_PROXY_V2_FAILURE_SESSION
          | NGX_HTTP_PROXY_V2_FAILURE_INVALID,
    NGX_HTTP_PROXY_V2_FAILURE_TRANSPORT = 8 | NGX_HTTP_PROXY_V2_FAILURE_SESSION
} ngx_http_proxy_v2_failure_e;


typedef struct ngx_http_proxy_v2_stream_s  ngx_http_proxy_v2_stream_t;
typedef struct ngx_http_proxy_v2_ctx_s     ngx_http_proxy_v2_ctx_t;


/*
 * Only the session writes to the transport.  The wire is the queue of
 * frames composed for writing, in order; an entry refers to a stream
 * buffer, recycled to the stream once written, or to a session buffer.
 */

typedef struct ngx_http_proxy_v2_out_s  ngx_http_proxy_v2_out_t;

struct ngx_http_proxy_v2_out_s {
    ngx_chain_t                    chain;
    ngx_http_proxy_v2_out_t       *next;
    ngx_http_proxy_v2_stream_t    *stream;
    ngx_chain_t                   *link;
    off_t                          size;

    unsigned                       start:1;   /* the first one of a frame */
    unsigned                       headers:1; /* a header block */
    unsigned                       data:1;    /* DATA payload */
};


typedef struct ngx_http_proxy_v2_header_block_s
    ngx_http_proxy_v2_header_block_t;

struct ngx_http_proxy_v2_header_block_s {
    ngx_http_proxy_v2_header_block_t  *next;
    ngx_list_t                         fields;
    ngx_uint_t                         status;
    size_t                             length;
};


typedef struct {
    ngx_connection_t                     *connection;

    /* attached streams, in order, and the index of committed ones */
    ngx_queue_t                           attached;
    ngx_uint_t                            nattached;
    ngx_uint_t                            seq;
    ngx_rbtree_t                          streams;
    ngx_rbtree_node_t                     sentinel;

    ngx_buf_t                             buffer;
    off_t                                 received;

    /* NGX_DONE is EOF; NGX_HTTP_UPSTREAM_INVALID_HEADER is a parse error */
    ngx_int_t                             read_status;

    ngx_chain_t                          *wire;
    ngx_chain_t                         **wire_last;
    ngx_http_proxy_v2_out_t              *wire_free;
    off_t                                 wire_size;
    off_t                                 send_limit;
    ngx_uint_t                            cursor;
    ngx_buf_t                             preface;
    size_t                                send_lowat;

#if (NGX_HTTP_SSL)
    ngx_connection_handler_pt             original_save_session;
#endif

#if (NGX_HTTP_UPSTREAM_KEEPALIVE)
    ngx_http_upstream_keepalive_shared_t  keepalive;
#endif

    /* shared sessions outlive individual requests */
    ngx_log_t                             log;
    ngx_str_t                             name;
    ngx_uint_t                            max_streams;
    ngx_uint_t                            peer_max_streams;

    size_t                                unacked;
    size_t                                data_limit;

    /* the rest of a frame of a released stream */
    ngx_buf_t                             tail;

    /* armed only while draining output after the last stream */
    ngx_event_t                           deadline;
    ngx_msec_t                            deadline_timeout;

    ngx_chain_t                          *out;
    ngx_chain_t                         **last_out;
    ngx_chain_t                          *free;
    ngx_uint_t                            allocated;

    size_t                                init_window;
    size_t                                send_window;
    size_t                                recv_window;
    ngx_uint_t                            last_stream_id;

    size_t                                rest;
    ngx_uint_t                            stream_id;
    ngx_uint_t                            continuation_sid;
    u_char                                type;
    u_char                                flags;
    u_char                                padding;
    u_char                                header_prefix;

    ngx_uint_t                            goaway_last_stream_id;

    unsigned                              in_frame:1;
    unsigned                              goaway:1;
    unsigned                              read_gated:1;
    unsigned                              shared:1;
    unsigned                              refused:1;
    unsigned                              congested:1;
    unsigned                              preface_queued:1;

    /* a shared stream timed out: no new streams until activity resumes */
    unsigned                              suspect_read:1;
    unsigned                              suspect_write:1;

    /* a failure of the session was reported for a stream */
    unsigned                              failure_reported:1;
} ngx_http_proxy_v2_session_t;


struct ngx_http_proxy_v2_stream_s {
    ngx_connection_t                    connection;
    ngx_event_t                         read;
    ngx_event_t                         write;

    ngx_http_proxy_v2_ctx_t            *ctx;

    ngx_queue_t                         queue;
    ngx_uint_t                          seq;
    ngx_rbtree_node_t                   node;

    ngx_uint_t                          fragment_state;

    ngx_chain_t                        *in;
    ngx_chain_t                        *free;
    ngx_uint_t                          queued;

    ngx_http_proxy_v2_session_t        *session;

    ngx_http_proxy_v2_header_block_t   *header_block;
    ngx_http_proxy_v2_header_block_t   *headers;
    ngx_http_proxy_v2_header_block_t  **last_headers;
    ngx_http_proxy_v2_header_block_t   *trailers;
    ngx_uint_t                          early_hints;

    off_t                               received;

    ngx_uint_t                          id;
    ngx_uint_t                          rst_received_error;
    ngx_uint_t                          rst_sent_error;
    ngx_http_proxy_v2_failure_e         failure;

    ssize_t                             send_window;
    size_t                              recv_window;
    size_t                              window_target;
    size_t                              unacked;

    ngx_chain_t                        *data;
    ngx_chain_t                        *tail;
    ngx_chain_t                        *spare;
    ngx_chain_t                        *free_data;
    ngx_uint_t                          nspare;
    size_t                              data_size;
    off_t                               data_parsed;

    ngx_uint_t                          index;
    ngx_str_t                           name;
    ngx_str_t                           value;

    u_char                             *field_end;
    size_t                              header_buffer_size;

#if (NGX_HTTP_CACHE)
    u_char                             *raw;
    size_t                              raw_len;
#endif

    size_t                              header_limit;
    size_t                              field_length;
    size_t                              field_rest;
    u_char                              field_state;
    u_char                              size_updates;

    unsigned                            literal:1;
    unsigned                            field_huffman:1;
    unsigned                            field_seen:1;

    unsigned                            header_sent:1;
    unsigned                            output_closed:1;
    unsigned                            output_blocked:1;
    unsigned                            output_discarded:1;
    unsigned                            end_stream:1;
    unsigned                            done:1;
    unsigned                            headers_parsed:1;
    unsigned                            rst_received:1;
    unsigned                            rst_sent:1;
};


struct ngx_http_proxy_v2_ctx_s {
    ngx_http_proxy_ctx_t           ctx;
    off_t                          length;

    ngx_http_proxy_v2_stream_t    *stream;

    unsigned                       body_started:1;
};


static ngx_int_t ngx_http_proxy_v2_create_request(ngx_http_request_t *r);
static ngx_int_t ngx_http_proxy_v2_reinit_request(ngx_http_request_t *r);
static ngx_int_t ngx_http_proxy_v2_init_connection(ngx_http_request_t *r,
    ngx_http_upstream_t *u);
static void ngx_http_proxy_v2_free_connection(ngx_http_request_t *r,
    ngx_http_upstream_t *u, ngx_int_t rc);
static ngx_int_t ngx_http_proxy_v2_init_session(
    ngx_http_proxy_v2_session_t *sess, off_t limit, size_t lowat,
    ngx_msec_t timeout);
static void ngx_http_proxy_v2_release_session(
    ngx_http_proxy_v2_session_t *sess, ngx_http_request_t *r);
static void ngx_http_proxy_v2_init_stream(ngx_http_proxy_v2_stream_t *stream,
    ngx_http_request_t *r);
static void ngx_http_proxy_v2_session_handler(ngx_event_t *ev);
static void ngx_http_proxy_v2_session_read(ngx_http_proxy_v2_session_t *sess);
static void ngx_http_proxy_v2_session_notify_read(
    ngx_http_proxy_v2_session_t *sess);
static ngx_int_t ngx_http_proxy_v2_session_handle_events(
    ngx_http_proxy_v2_session_t *sess);
static void ngx_http_proxy_v2_update_read_event(
    ngx_http_proxy_v2_stream_t *stream);
static void ngx_http_proxy_v2_notify_read(ngx_http_proxy_v2_stream_t *stream);
static ssize_t ngx_http_proxy_v2_send(ngx_connection_t *c, u_char *buf,
    size_t size);
static ngx_chain_t *ngx_http_proxy_v2_send_chain(ngx_connection_t *c,
    ngx_chain_t *in, off_t limit);
static void ngx_http_proxy_v2_update_write_event(
    ngx_http_proxy_v2_stream_t *stream);
static ssize_t ngx_http_proxy_v2_recv(ngx_connection_t *c, u_char *buf,
    size_t size);
static ssize_t ngx_http_proxy_v2_recv_chain(ngx_connection_t *c,
    ngx_chain_t *in, off_t limit);
static void ngx_http_proxy_v2_clear_event(ngx_event_t *ev);
#if (NGX_HTTP_SSL)
static void ngx_http_proxy_v2_ssl_save_session(ngx_connection_t *c);
#endif
static ngx_int_t ngx_http_proxy_v2_body_output_filter(void *data,
    ngx_chain_t *in);
static ngx_int_t ngx_http_proxy_v2_session_write(
    ngx_http_proxy_v2_session_t *sess);
static ngx_int_t ngx_http_proxy_v2_compose(ngx_http_proxy_v2_session_t *sess);
static ngx_int_t ngx_http_proxy_v2_compose_stream(
    ngx_http_proxy_v2_session_t *sess, ngx_http_proxy_v2_stream_t *stream);
static ngx_int_t ngx_http_proxy_v2_compose_data(
    ngx_http_proxy_v2_session_t *sess, ngx_http_proxy_v2_stream_t *stream);
static void ngx_http_proxy_v2_limit_streams(ngx_http_proxy_v2_session_t *sess);
static ngx_chain_t *ngx_http_proxy_v2_get_slice(
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *buf);
static ngx_http_proxy_v2_out_t *ngx_http_proxy_v2_wire_add(
    ngx_http_proxy_v2_session_t *sess, ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *b, ngx_chain_t *link);
static ngx_int_t ngx_http_proxy_v2_wire_detach(
    ngx_http_proxy_v2_session_t *sess, ngx_http_proxy_v2_stream_t *stream);
static void ngx_http_proxy_v2_wire_complete(ngx_http_proxy_v2_session_t *sess,
    ngx_chain_t *chain);
static void ngx_http_proxy_v2_wire_drop(ngx_http_proxy_v2_session_t *sess);
static ngx_inline ngx_uint_t ngx_http_proxy_v2_output_pending(
    ngx_http_proxy_v2_session_t *sess);
static ngx_inline ngx_uint_t ngx_http_proxy_v2_input_pending(
    ngx_http_proxy_v2_session_t *sess);
static ngx_uint_t ngx_http_proxy_v2_need_read(
    ngx_http_proxy_v2_session_t *sess);
static ngx_inline ngx_uint_t ngx_http_proxy_v2_waiting_for_output(
    ngx_http_proxy_v2_stream_t *stream);
static ngx_int_t ngx_http_proxy_v2_finish_body(ngx_http_request_t *r,
    ngx_http_proxy_v2_ctx_t *ctx);
static ngx_int_t ngx_http_proxy_v2_process_header(ngx_http_request_t *r);
#if (NGX_HTTP_CACHE)
static ngx_int_t ngx_http_proxy_v2_process_cached_header(ngx_http_request_t *r);
static ngx_int_t ngx_http_proxy_v2_record_header(
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b, ngx_uint_t new_frame);
#endif
static ngx_int_t ngx_http_proxy_v2_parse_headers(
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b, ngx_uint_t new_frame);
static ngx_int_t ngx_http_proxy_v2_check_forbidden_header(ngx_str_t *name);
static ngx_int_t ngx_http_proxy_v2_process_headers(ngx_http_request_t *r,
    ngx_http_proxy_v2_stream_t *stream);
static ngx_int_t ngx_http_proxy_v2_apply_headers(ngx_http_request_t *r,
    ngx_http_proxy_v2_header_block_t *block, ngx_list_t *fields,
    ngx_http_upstream_main_conf_t *umcf);
static ngx_int_t ngx_http_proxy_v2_filter_init(void *data);
static ngx_int_t ngx_http_proxy_v2_body_filter(ngx_event_pipe_t *p,
    ngx_buf_t *b);
static ngx_int_t ngx_http_proxy_v2_process_body(ngx_http_request_t *r,
    ngx_http_proxy_v2_ctx_t *ctx);
static void ngx_http_proxy_v2_log_failure(ngx_http_request_t *r,
    ngx_http_proxy_v2_stream_t *stream);
static void ngx_http_proxy_v2_free_data(void *data);
static ngx_inline void ngx_http_proxy_v2_release_data_buf(ngx_pool_t *pool,
    ngx_buf_t *b);
static void ngx_http_proxy_v2_free_data_chain(ngx_pool_t *pool,
    ngx_chain_t *cl);
static ngx_inline ngx_uint_t ngx_http_proxy_v2_spare_limit(
    ngx_http_proxy_v2_stream_t *stream);
static void ngx_http_proxy_v2_trim_spare(ngx_http_proxy_v2_stream_t *stream);
static ngx_chain_t *ngx_http_proxy_v2_get_data_buf(
    ngx_http_proxy_v2_stream_t *stream);
static ngx_inline ngx_int_t ngx_http_proxy_v2_read_result(
    ngx_http_proxy_v2_session_t *sess, ssize_t n);
static ngx_int_t ngx_http_proxy_v2_read_data(
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b, size_t size);
static ngx_int_t ngx_http_proxy_v2_parse_data(
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b);
static ngx_inline size_t ngx_http_proxy_v2_held(
    ngx_http_proxy_v2_session_t *sess);
static ngx_int_t ngx_http_proxy_v2_refill_window(
    ngx_http_proxy_v2_session_t *sess);
static ngx_int_t ngx_http_proxy_v2_replenish_window(
    ngx_http_proxy_v2_stream_t *stream);
static ngx_inline void ngx_http_proxy_v2_notify_frame(
    ngx_http_proxy_v2_stream_t *stream);
static ngx_int_t ngx_http_proxy_v2_session_process_frame(
    ngx_http_proxy_v2_session_t *sess, ngx_buf_t *b);
static ngx_int_t ngx_http_proxy_v2_process_connection_frame(
    ngx_http_proxy_v2_session_t *sess, ngx_buf_t *b);
static ngx_int_t ngx_http_proxy_v2_process_settings(
    ngx_http_proxy_v2_session_t *sess, ngx_buf_t *b);
static ngx_int_t ngx_http_proxy_v2_stream_process_frame(
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b, ngx_uint_t new_frame);
static ngx_int_t ngx_http_proxy_v2_stream_process_window_update(
    ngx_http_proxy_v2_session_t *sess, ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *b);
static ngx_int_t ngx_http_proxy_v2_skip_closed_frame(
    ngx_http_proxy_v2_session_t *sess, ngx_buf_t *b, ngx_uint_t new_frame);
static ngx_int_t ngx_http_proxy_v2_stream_error(
    ngx_http_proxy_v2_stream_t *stream, ngx_uint_t code);
static void ngx_http_proxy_v2_fail_stream(ngx_http_proxy_v2_stream_t *stream,
    ngx_http_proxy_v2_failure_e failure);
static ngx_inline ngx_uint_t ngx_http_proxy_v2_stream_closed(
    ngx_http_proxy_v2_stream_t *stream);
static ngx_inline ngx_uint_t ngx_http_proxy_v2_session_error(
    ngx_http_proxy_v2_session_t *sess);
static void ngx_http_proxy_v2_fail_session(ngx_http_proxy_v2_session_t *sess,
    ngx_int_t status);
static ngx_int_t ngx_http_proxy_v2_reset_stream(
    ngx_http_proxy_v2_session_t *sess, ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *b, ngx_uint_t new_frame);
static ngx_int_t ngx_http_proxy_v2_skip_frame(ngx_http_proxy_v2_session_t *sess,
    ngx_buf_t *b);

static ngx_int_t ngx_http_proxy_v2_parse_frame(
    ngx_http_proxy_v2_session_t *sess, ngx_buf_t *b);
static ngx_int_t ngx_http_proxy_v2_validate_frame(
    ngx_http_proxy_v2_session_t *sess);
static ngx_int_t ngx_http_proxy_v2_parse_header(
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b);
static ngx_int_t ngx_http_proxy_v2_parse_fragment(
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b);
static ngx_int_t ngx_http_proxy_v2_validate_header_name(ngx_str_t *s);
static ngx_int_t ngx_http_proxy_v2_validate_header_value(ngx_str_t *s);
static ngx_inline u_char *ngx_http_proxy_v2_control_payload(
    ngx_http_proxy_v2_session_t *sess, ngx_buf_t *b);
static ngx_int_t ngx_http_proxy_v2_parse_window_update(
    ngx_http_proxy_v2_session_t *sess, ngx_buf_t *b, size_t *window);

static ngx_inline u_char *ngx_http_proxy_v2_write_header(u_char *p, size_t len,
    u_char type, u_char flags, ngx_uint_t id);
static ngx_buf_t *ngx_http_proxy_v2_queue_control_frame(
    ngx_http_proxy_v2_session_t *sess, size_t len, u_char type, u_char flags,
    ngx_uint_t id);
static ngx_int_t ngx_http_proxy_v2_send_control_uint32(
    ngx_http_proxy_v2_session_t *sess, u_char type, ngx_uint_t id,
    ngx_uint_t value);

static ngx_chain_t *ngx_http_proxy_v2_get_buf(
    ngx_http_proxy_v2_stream_t *stream);
static ngx_chain_t *ngx_http_proxy_v2_get_control_buf(
    ngx_http_proxy_v2_session_t *sess);
static ngx_inline ngx_http_proxy_v2_stream_t *ngx_http_proxy_v2_get_stream(
    ngx_connection_t *c);
static ngx_http_proxy_v2_ctx_t *
    ngx_http_proxy_v2_get_ctx(ngx_http_request_t *r);
static ngx_http_proxy_v2_session_t *ngx_http_proxy_v2_get_session(
    ngx_http_request_t *r, ngx_http_upstream_t *u);
static ngx_uint_t ngx_http_proxy_v2_session_spare(
    ngx_http_proxy_v2_session_t *sess);
static ngx_uint_t ngx_http_proxy_v2_session_reusable(
    ngx_http_proxy_v2_session_t *sess);
static void ngx_http_proxy_v2_session_update(ngx_http_proxy_v2_session_t *sess);
static void ngx_http_proxy_v2_session_unlist(ngx_http_proxy_v2_session_t *sess);
static void ngx_http_proxy_v2_session_bind(ngx_http_proxy_v2_session_t *sess);
#if (NGX_HTTP_UPSTREAM_KEEPALIVE)
static u_char *ngx_http_proxy_v2_log_error(ngx_log_t *log, u_char *buf,
    size_t len);
#endif
static ngx_int_t ngx_http_proxy_v2_wire_tail(ngx_http_proxy_v2_session_t *sess,
    ngx_http_proxy_v2_stream_t *stream);
static ngx_int_t ngx_http_proxy_v2_cancel_stream(
    ngx_http_proxy_v2_stream_t *stream);
static void ngx_http_proxy_v2_session_deadline(ngx_event_t *ev);
static void ngx_http_proxy_v2_session_finish(ngx_http_proxy_v2_session_t *sess);
static void ngx_http_proxy_v2_session_close(ngx_http_proxy_v2_session_t *sess);
static void ngx_http_proxy_v2_close_transport(ngx_connection_t *c);
static ngx_http_proxy_v2_session_t *ngx_http_proxy_v2_find_session(
    ngx_connection_t *c);
static ngx_http_proxy_v2_stream_t *ngx_http_proxy_v2_find_stream(
    ngx_http_proxy_v2_session_t *sess, ngx_uint_t id);
static ngx_inline ngx_http_proxy_v2_stream_t *ngx_http_proxy_v2_first_stream(
    ngx_http_proxy_v2_session_t *sess);
static ngx_inline ngx_http_proxy_v2_stream_t *ngx_http_proxy_v2_next_stream(
    ngx_http_proxy_v2_stream_t *stream);
static ngx_int_t ngx_http_proxy_v2_attach_stream(
    ngx_http_proxy_v2_session_t *sess, ngx_http_proxy_v2_stream_t *stream);
static void ngx_http_proxy_v2_detach_stream(ngx_http_proxy_v2_stream_t *stream);
static void ngx_http_proxy_v2_cleanup(void *data);

static void ngx_http_proxy_v2_abort_request(ngx_http_request_t *r);
static void ngx_http_proxy_v2_finalize_request(ngx_http_request_t *r,
    ngx_int_t rc);


static ngx_http_module_t  ngx_http_proxy_v2_module_ctx = {
    NULL,                                  /* preconfiguration */
    NULL,                                  /* postconfiguration */

    NULL,                                  /* create main configuration */
    NULL,                                  /* init main configuration */

    NULL,                                  /* create server configuration */
    NULL,                                  /* merge server configuration */

    NULL,                                  /* create location configuration */
    NULL                                   /* merge location configuration */
};


ngx_module_t  ngx_http_proxy_v2_module = {
    NGX_MODULE_V1,
    &ngx_http_proxy_v2_module_ctx,         /* module context */
    NULL,                                  /* module directives */
    NGX_HTTP_MODULE,                       /* module type */
    NULL,                                  /* init master */
    NULL,                                  /* init module */
    NULL,                                  /* init process */
    NULL,                                  /* init thread */
    NULL,                                  /* exit thread */
    NULL,                                  /* exit process */
    NULL,                                  /* exit master */
    NGX_MODULE_V1_PADDING
};


ngx_int_t
ngx_http_proxy_v2_handler(ngx_http_request_t *r)
{
    ngx_int_t                    rc;
    ngx_http_upstream_t         *u;
    ngx_http_proxy_v2_ctx_t     *ctx;
    ngx_http_proxy_loc_conf_t   *plcf;
#if (NGX_HTTP_CACHE)
    ngx_http_proxy_main_conf_t  *pmcf;
#endif

    if (ngx_http_upstream_create(r) != NGX_OK) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    ctx = ngx_pcalloc(r->pool, sizeof(ngx_http_proxy_v2_ctx_t));
    if (ctx == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    ngx_http_set_ctx(r, ctx, ngx_http_proxy_v2_module);

    ngx_http_set_ctx(r, &ctx->ctx, ngx_http_proxy_module);

    plcf = ngx_http_get_module_loc_conf(r, ngx_http_proxy_module);

    u = r->upstream;

    /* response headers are decoded by the session, not read by upstream */

    u->async_header = 1;

    if (plcf->proxy_lengths == NULL) {
        ctx->ctx.vars = plcf->vars;
        u->schema = plcf->vars.schema;
#if (NGX_HTTP_SSL)
        u->ssl = plcf->ssl;
#endif

    } else {
        if (ngx_http_proxy_eval(r, &ctx->ctx, plcf) != NGX_OK) {
            return NGX_HTTP_INTERNAL_SERVER_ERROR;
        }
    }

#if (NGX_HTTP_SSL)
    ngx_str_set(&u->ssl_alpn_protocol, NGX_HTTP_V2_ALPN_PROTO);
#endif

    u->output.tag = (ngx_buf_tag_t) &ngx_http_proxy_v2_module;

    u->conf = &plcf->upstream;

#if (NGX_HTTP_CACHE)
    pmcf = ngx_http_get_module_main_conf(r, ngx_http_proxy_module);

    u->caches = &pmcf->caches;
    u->create_key = ngx_http_proxy_create_key;
#endif

    u->create_request = ngx_http_proxy_v2_create_request;
    u->reinit_request = ngx_http_proxy_v2_reinit_request;
    u->init_connection = ngx_http_proxy_v2_init_connection;
    u->free_connection = ngx_http_proxy_v2_free_connection;
    u->process_header = ngx_http_proxy_v2_process_header;
    u->abort_request = ngx_http_proxy_v2_abort_request;
    u->finalize_request = ngx_http_proxy_v2_finalize_request;

    if (plcf->redirects) {
        u->rewrite_redirect = ngx_http_proxy_rewrite_redirect;
    }

    if (plcf->cookie_domains || plcf->cookie_paths || plcf->cookie_flags) {
        u->rewrite_cookie = ngx_http_proxy_rewrite_cookie;
    }

    u->buffering = 1;
    u->multiplex = plcf->http2_multiplex;

    u->pipe = ngx_pcalloc(r->pool, sizeof(ngx_event_pipe_t));
    if (u->pipe == NULL) {
        return NGX_HTTP_INTERNAL_SERVER_ERROR;
    }

    u->input_filter_init = ngx_http_proxy_v2_filter_init;

    u->accel = 1;

    if (!plcf->upstream.request_buffering
        && plcf->body_values == NULL && plcf->upstream.pass_request_body)
    {
        r->request_body_no_buffering = 1;
    }

    rc = ngx_http_read_client_request_body(r, ngx_http_upstream_init);

    if (rc >= NGX_HTTP_SPECIAL_RESPONSE) {
        return rc;
    }

    return NGX_DONE;
}


static ngx_int_t
ngx_http_proxy_v2_create_request(ngx_http_request_t *r)
{
    u_char                       *p, *tmp, *key_tmp, *val_tmp, *headers_frame,
                                 *headers_end, flags;
    size_t                        len, headers_len, tmp_len,
                                  key_len, val_len, uri_len,
                                  loc_len, body_len, size;
    uintptr_t                     escape;
    ngx_buf_t                    *b;
    ngx_str_t                     method, host;
    ngx_uint_t                    i, unparsed_uri;
    ngx_chain_t                  *cl, *body;
    ngx_list_part_t              *part;
    ngx_table_elt_t              *header;
    ngx_http_upstream_t          *u;
    ngx_http_proxy_v2_ctx_t      *ctx;
    ngx_http_script_code_pt       code;
    ngx_http_script_engine_t      e, le;
    ngx_http_proxy_headers_t     *headers;
    ngx_http_proxy_loc_conf_t    *plcf;
    ngx_http_script_len_code_pt   lcode;

    u = r->upstream;

    plcf = ngx_http_get_module_loc_conf(r, ngx_http_proxy_module);

#if (NGX_HTTP_CACHE)
    headers = u->cacheable ? &plcf->headers_cache : &plcf->headers;
#else
    headers = &plcf->headers;
#endif

    if (u->method.len) {
        /* HEAD was changed to GET to cache response */
        method = u->method;

    } else if (plcf->method) {
        if (ngx_http_complex_value(r, plcf->method, &method) != NGX_OK) {
            return NGX_ERROR;
        }

    } else {
        method = r->method_name;
    }

    ctx = ngx_http_get_module_ctx(r, ngx_http_proxy_v2_module);

    if (method.len == 4
        && ngx_strncasecmp(method.data, (u_char *) "HEAD", 4) == 0)
    {
        ctx->ctx.head = 1;
    }

    len = NGX_HTTP_V2_FRAME_HEADER_SIZE;                    /* headers frame */

    headers_len = 0;

    /* :method header */

    if ((method.len == 3 && ngx_strncmp(method.data, "GET", 3) == 0)
        || (method.len == 4 && ngx_strncmp(method.data, "POST", 4) == 0))
    {
        len += 1;
        tmp_len = 0;

    } else {
        if (method.len > NGX_HTTP_V2_MAX_FIELD) {
            ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                          "too long http2 method: \"%V\"", &method);
            return NGX_ERROR;
        }

        len += 1 + NGX_HTTP_V2_INT_OCTETS + method.len;
        tmp_len = method.len;
    }

    /* :scheme header */

    len += 1;

    /* :path header */

    escape = 0;
    loc_len = 0;
    unparsed_uri = 0;

    if (plcf->proxy_lengths && ctx->ctx.vars.uri.len) {
        uri_len = ctx->ctx.vars.uri.len;

    } else if (ctx->ctx.vars.uri.len == 0 && r->valid_unparsed_uri) {
        unparsed_uri = 1;
        uri_len = r->unparsed_uri.len;

    } else {
        loc_len = (r->valid_location && ctx->ctx.vars.uri.len)
                  ? ngx_min(plcf->location.len, r->uri.len) : 0;

        if (r->quoted_uri || r->internal) {
            escape = 2 * ngx_escape_uri(NULL, r->uri.data + loc_len,
                                        r->uri.len - loc_len, NGX_ESCAPE_URI);
        }

        uri_len = ctx->ctx.vars.uri.len + r->uri.len - loc_len + escape
                  + sizeof("?") - 1 + r->args.len;
    }

    if (uri_len == 0) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "zero length URI to proxy");
        return NGX_ERROR;
    }

    if (uri_len > NGX_HTTP_V2_MAX_FIELD) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "too long http2 URI");
        return NGX_ERROR;
    }

    len += 1 + NGX_HTTP_V2_INT_OCTETS + uri_len;

    if (tmp_len < uri_len) {
        tmp_len = uri_len;
    }

    /* :authority header */

    host.len = 0;
#if (NGX_SUPPRESS_WARN)
    host.data = NULL;
#endif

    if (plcf->host_value
        && ngx_http_complex_value(r, plcf->host_value, &host) != NGX_OK)
    {
        return NGX_ERROR;
    }

    if (host.len == 0) {
        host = ctx->ctx.vars.host_header;
    }

    if (host.len > NGX_HTTP_V2_MAX_FIELD) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "too long http2 host: \"%V\"", &host);
        return NGX_ERROR;
    }

    len += 1 + NGX_HTTP_V2_INT_OCTETS + host.len;

    if (tmp_len < host.len) {
        tmp_len = host.len;
    }

    /* other headers */

    ngx_memzero(&le, sizeof(ngx_http_script_engine_t));

    ngx_http_script_flush_no_cacheable_variables(r, plcf->body_flushes);
    ngx_http_script_flush_no_cacheable_variables(r, headers->flushes);

    body_len = 0;

    if (plcf->body_lengths) {
        le.ip = plcf->body_lengths->elts;
        le.request = r;
        le.flushed = 1;

        while (*(uintptr_t *) le.ip) {
            lcode = *(ngx_http_script_len_code_pt *) le.ip;
            body_len += lcode(&le);
        }

        ctx->ctx.internal_body_length = body_len;

    } else if (r->headers_in.chunked && r->reading_body) {
        ctx->ctx.internal_body_length = -1;

    } else if (r->discard_body) {
        ctx->ctx.internal_body_length = 0;

    } else {
        ctx->ctx.internal_body_length = r->headers_in.content_length_n;
    }

    le.ip = headers->lengths->elts;
    le.request = r;
    le.flushed = 1;

    while (*(uintptr_t *) le.ip) {

        lcode = *(ngx_http_script_len_code_pt *) le.ip;
        key_len = lcode(&le);

        for (val_len = 0; *(uintptr_t *) le.ip; val_len += lcode(&le)) {
            lcode = *(ngx_http_script_len_code_pt *) le.ip;
        }
        le.ip += sizeof(uintptr_t);

        if (val_len == 0) {
            continue;
        }

        if (key_len > NGX_HTTP_V2_MAX_FIELD) {
            ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                          "too long http2 header name");
            return NGX_ERROR;
        }

        if (val_len > NGX_HTTP_V2_MAX_FIELD) {
            ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                          "too long http2 header value");
            return NGX_ERROR;
        }

        headers_len += 1 + NGX_HTTP_V2_INT_OCTETS + key_len
                         + NGX_HTTP_V2_INT_OCTETS + val_len;

        if (tmp_len < key_len) {
            tmp_len = key_len;
        }

        if (tmp_len < val_len) {
            tmp_len = val_len;
        }
    }

    len += headers_len;

    if (plcf->upstream.pass_request_headers) {
        part = &r->headers_in.headers.part;
        header = part->elts;

        for (i = 0; /* void */; i++) {

            if (i >= part->nelts) {
                if (part->next == NULL) {
                    break;
                }

                part = part->next;
                header = part->elts;
                i = 0;
            }

            if (ngx_hash_find(&headers->hash, header[i].hash,
                              header[i].lowcase_key, header[i].key.len))
            {
                continue;
            }

            if (header[i].key.len > NGX_HTTP_V2_MAX_FIELD) {
                ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                              "too long http2 header name: \"%V\"",
                              &header[i].key);
                return NGX_ERROR;
            }

            if (header[i].value.len > NGX_HTTP_V2_MAX_FIELD) {
                ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                              "too long http2 header value: \"%V: %V\"",
                              &header[i].key, &header[i].value);
                return NGX_ERROR;
            }

            len += 1 + NGX_HTTP_V2_INT_OCTETS + header[i].key.len
                     + NGX_HTTP_V2_INT_OCTETS + header[i].value.len;

            if (tmp_len < header[i].key.len) {
                tmp_len = header[i].key.len;
            }

            if (tmp_len < header[i].value.len) {
                tmp_len = header[i].value.len;
            }
        }
    }

    /* continuation frames */

    len += NGX_HTTP_V2_FRAME_HEADER_SIZE
           * (len / NGX_HTTP_V2_DEFAULT_FRAME_SIZE);

    b = ngx_create_temp_buf(r->pool, len);
    if (b == NULL) {
        return NGX_ERROR;
    }

    cl = ngx_alloc_chain_link(r->pool);
    if (cl == NULL) {
        return NGX_ERROR;
    }

    cl->buf = b;
    cl->next = NULL;

    tmp = ngx_palloc(r->pool, tmp_len * 3);
    if (tmp == NULL) {
        return NGX_ERROR;
    }

    key_tmp = tmp + tmp_len;
    val_tmp = tmp + 2 * tmp_len;

    /* headers frame */

    headers_frame = b->last;
    b->last += NGX_HTTP_V2_FRAME_HEADER_SIZE;

    if (method.len == 3 && ngx_strncmp(method.data, "GET", 3) == 0) {
        *b->last++ = ngx_http_v2_indexed(NGX_HTTP_V2_METHOD_GET_INDEX);

        ngx_log_debug0(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "http proxy header: \":method: GET\"");

    } else if (method.len == 4 && ngx_strncmp(method.data, "POST", 4) == 0) {
        *b->last++ = ngx_http_v2_indexed(NGX_HTTP_V2_METHOD_POST_INDEX);

        ngx_log_debug0(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "http proxy header: \":method: POST\"");

    } else {
        *b->last++ = ngx_http_v2_inc_indexed(NGX_HTTP_V2_METHOD_INDEX);
        b->last = ngx_http_v2_write_value(b->last, method.data,
                                          method.len, tmp);

        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "http proxy header: \":method: %V\"", &method);
    }

#if (NGX_HTTP_SSL)
    if (u->ssl) {
        *b->last++ = ngx_http_v2_indexed(NGX_HTTP_V2_SCHEME_HTTPS_INDEX);

        ngx_log_debug0(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "http proxy header: \":scheme: https\"");
    } else
#endif
    {
        *b->last++ = ngx_http_v2_indexed(NGX_HTTP_V2_SCHEME_HTTP_INDEX);

        ngx_log_debug0(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "http proxy header: \":scheme: http\"");
    }

    if (plcf->proxy_lengths && ctx->ctx.vars.uri.len) {

        *b->last++ = ngx_http_v2_inc_indexed(NGX_HTTP_V2_PATH_INDEX);
        b->last = ngx_http_v2_write_value(b->last, ctx->ctx.vars.uri.data,
                                          ctx->ctx.vars.uri.len, tmp);

        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "http proxy header: \":path: %V\"", &ctx->ctx.vars.uri);

    } else if (unparsed_uri) {

        if (r->unparsed_uri.len == 1 && r->unparsed_uri.data[0] == '/') {
            *b->last++ = ngx_http_v2_indexed(NGX_HTTP_V2_PATH_ROOT_INDEX);

        } else {
            *b->last++ = ngx_http_v2_inc_indexed(NGX_HTTP_V2_PATH_INDEX);
            b->last = ngx_http_v2_write_value(b->last, r->unparsed_uri.data,
                                              r->unparsed_uri.len, tmp);
        }

        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "http proxy header: \":path: %V\"", &r->unparsed_uri);

    } else {
        p = val_tmp;

        if (r->valid_location) {
            p = ngx_copy(p, ctx->ctx.vars.uri.data, ctx->ctx.vars.uri.len);
        }

        if (escape) {
            ngx_escape_uri(p, r->uri.data + loc_len,
                           r->uri.len - loc_len, NGX_ESCAPE_URI);
            p += r->uri.len - loc_len + escape;

        } else {
            p = ngx_copy(p, r->uri.data + loc_len, r->uri.len - loc_len);
        }

        if (r->args.len > 0) {
            *p++ = '?';
            p = ngx_copy(p, r->args.data, r->args.len);
        }

        *b->last++ = ngx_http_v2_inc_indexed(NGX_HTTP_V2_PATH_INDEX);
        b->last = ngx_http_v2_write_value(b->last, val_tmp, p - val_tmp, tmp);

        ngx_log_debug2(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                       "http proxy header: \":path: %*s\"", p - val_tmp,
                       val_tmp);
    }

    *b->last++ = ngx_http_v2_inc_indexed(NGX_HTTP_V2_AUTHORITY_INDEX);
    b->last = ngx_http_v2_write_value(b->last, host.data, host.len, tmp);

    ngx_log_debug1(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                   "http proxy header: \":authority: %V\"", &host);

    ngx_memzero(&e, sizeof(ngx_http_script_engine_t));

    e.ip = headers->values->elts;
    e.request = r;
    e.flushed = 1;

    le.ip = headers->lengths->elts;

    headers_end = b->last + headers_len;

    while (*(uintptr_t *) le.ip) {

        lcode = *(ngx_http_script_len_code_pt *) le.ip;
        key_len = lcode(&le);

        for (val_len = 0; *(uintptr_t *) le.ip; val_len += lcode(&le)) {
            lcode = *(ngx_http_script_len_code_pt *) le.ip;
        }
        le.ip += sizeof(uintptr_t);

        if (val_len == 0) {
            e.skip = 1;

            while (*(uintptr_t *) e.ip) {
                code = *(ngx_http_script_code_pt *) e.ip;
                code((ngx_http_script_engine_t *) &e);
            }
            e.ip += sizeof(uintptr_t);

            e.skip = 0;

            continue;
        }

        if (headers_end - b->last < 1) {
            ngx_log_error(NGX_LOG_ALERT, r->connection->log, 0,
                          "no buffer space in HTTP/2 create request");
            return NGX_ERROR;
        }

        *b->last++ = 0;

        e.pos = key_tmp;
        e.end = key_tmp + tmp_len;

        code = *(ngx_http_script_code_pt *) e.ip;
        code((ngx_http_script_engine_t *) &e);

        if (e.status) {
            return NGX_ERROR;
        }

        key_len = e.pos - key_tmp;

        if (headers_end - b->last
            < (ssize_t) (NGX_HTTP_V2_INT_OCTETS + key_len))
        {
            ngx_log_error(NGX_LOG_ALERT, r->connection->log, 0,
                          "no buffer space in HTTP/2 create request");
            return NGX_ERROR;
        }

        b->last = ngx_http_v2_write_name(b->last, key_tmp, key_len, tmp);

        e.pos = val_tmp;
        e.end = val_tmp + tmp_len;

        while (*(uintptr_t *) e.ip) {
            code = *(ngx_http_script_code_pt *) e.ip;
            code((ngx_http_script_engine_t *) &e);
        }
        e.ip += sizeof(uintptr_t);

        if (e.status) {
            return NGX_ERROR;
        }

        val_len = e.pos - val_tmp;

        if (headers_end - b->last
            < (ssize_t) (NGX_HTTP_V2_INT_OCTETS + val_len))
        {
            ngx_log_error(NGX_LOG_ALERT, r->connection->log, 0,
                          "no buffer space in HTTP/2 create request");
            return NGX_ERROR;
        }

        b->last = ngx_http_v2_write_value(b->last, val_tmp, val_len, tmp);

#if (NGX_DEBUG)
        if (r->connection->log->log_level & NGX_LOG_DEBUG_HTTP) {
            ngx_strlow(key_tmp, key_tmp, key_len);

            ngx_log_debug4(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                           "http proxy header: \"%*s: %*s\"",
                           key_len, key_tmp, val_len, val_tmp);
        }
#endif
    }

    if (plcf->upstream.pass_request_headers) {
        part = &r->headers_in.headers.part;
        header = part->elts;

        for (i = 0; /* void */; i++) {

            if (i >= part->nelts) {
                if (part->next == NULL) {
                    break;
                }

                part = part->next;
                header = part->elts;
                i = 0;
            }

            if (ngx_hash_find(&headers->hash, header[i].hash,
                              header[i].lowcase_key, header[i].key.len))
            {
                continue;
            }

            *b->last++ = 0;

            b->last = ngx_http_v2_write_name(b->last, header[i].key.data,
                                             header[i].key.len, tmp);

            b->last = ngx_http_v2_write_value(b->last, header[i].value.data,
                                              header[i].value.len, tmp);

#if (NGX_DEBUG)
            if (r->connection->log->log_level & NGX_LOG_DEBUG_HTTP) {
                ngx_strlow(tmp, header[i].key.data, header[i].key.len);

                ngx_log_debug3(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                               "http proxy header: \"%*s: %V\"",
                               header[i].key.len, tmp, &header[i].value);
            }
#endif
        }
    }

    /* Insert CONTINUATION headers backwards so each fragment moves once. */

    len = b->last - headers_frame - NGX_HTTP_V2_FRAME_HEADER_SIZE;
    size = NGX_HTTP_V2_DEFAULT_FRAME_SIZE;

    flags = NGX_HTTP_V2_END_HEADERS_FLAG;

    for (i = (len - 1) / size; i; i--) {
        p = headers_frame + i * (size + NGX_HTTP_V2_FRAME_HEADER_SIZE);

        ngx_memmove(p + NGX_HTTP_V2_FRAME_HEADER_SIZE,
                    headers_frame + NGX_HTTP_V2_FRAME_HEADER_SIZE + i * size,
                    len - i * size);

        ngx_http_proxy_v2_write_header(p, len - i * size,
                                       NGX_HTTP_V2_CONTINUATION_FRAME,
                                       flags, 1);

        b->last += NGX_HTTP_V2_FRAME_HEADER_SIZE;
        len = i * size;
        flags = 0;
    }

    ngx_http_proxy_v2_write_header(headers_frame, len,
                                   NGX_HTTP_V2_HEADERS_FRAME, flags, 1);

    ngx_log_debug4(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                   "http proxy header: %*xs%s, len: %uz",
                   (size_t) ngx_min(b->last - b->pos, 256), b->pos,
                   b->last - b->pos > 256 ? "..." : "",
                   b->last - b->pos);

    if (r->request_body_no_buffering) {

        u->request_bufs = cl;

    } else if (plcf->body_values == NULL && plcf->upstream.pass_request_body) {

        body = u->request_bufs;
        u->request_bufs = cl;

        if (body == NULL) {
            headers_frame[4] |= NGX_HTTP_V2_END_STREAM_FLAG;
        }

        while (body) {
            b = ngx_alloc_buf(r->pool);
            if (b == NULL) {
                return NGX_ERROR;
            }

            ngx_memcpy(b, body->buf, sizeof(ngx_buf_t));

            cl->next = ngx_alloc_chain_link(r->pool);
            if (cl->next == NULL) {
                return NGX_ERROR;
            }

            cl = cl->next;
            cl->buf = b;

            body = body->next;
        }

        b->last_buf = 1;

    } else if (body_len) {

        u->request_bufs = cl;

        b = ngx_create_temp_buf(r->pool, body_len);
        if (b == NULL) {
            return NGX_ERROR;
        }

        cl->next = ngx_alloc_chain_link(r->pool);
        if (cl->next == NULL) {
            return NGX_ERROR;
        }

        cl = cl->next;
        cl->buf = b;

        e.ip = plcf->body_values->elts;
        e.pos = b->last;
        e.end = b->last + body_len;
        e.request = r;
        e.flushed = 1;
        e.skip = 0;

        while (*(uintptr_t *) e.ip) {
            code = *(ngx_http_script_code_pt *) e.ip;
            code((ngx_http_script_engine_t *) &e);
        }

        if (e.status) {
            return NGX_ERROR;
        }

        b->last = e.pos;
        b->last_buf = 1;

    } else {
        u->request_bufs = cl;

        headers_frame[4] |= NGX_HTTP_V2_END_STREAM_FLAG;

        b->last_buf = 1;
    }

    u->output.output_filter = ngx_http_proxy_v2_body_output_filter;
    u->output.filter_ctx = r;

    b->flush = 1;
    cl->next = NULL;

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_reinit_request(ngx_http_request_t *r)
{
    ngx_http_proxy_v2_ctx_t  *ctx;

    ctx = ngx_http_get_module_ctx(r, ngx_http_proxy_v2_module);

    if (ctx == NULL) {
        return NGX_OK;
    }

    ctx->stream = NULL;
    ctx->body_started = 0;

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_body_output_filter(void *data, ngx_chain_t *in)
{
    ngx_http_request_t  *r = data;

    ngx_int_t                     rc, ret;
    ngx_http_upstream_t          *u;
    ngx_http_proxy_v2_ctx_t      *ctx;
    ngx_http_proxy_v2_stream_t   *stream;
    ngx_http_proxy_v2_session_t  *sess;

    ngx_log_debug0(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                   "http proxy output filter");

    ctx = ngx_http_proxy_v2_get_ctx(r);

    if (ctx == NULL) {
        return NGX_ERROR;
    }

    stream = ctx->stream;
    sess = stream->session;

    /* input after the output was discarded (see finish_body) is dropped */

    if (in && !stream->output_discarded) {
        if (ngx_chain_add_copy(r->pool, &stream->in, in) != NGX_OK) {
            return NGX_ERROR;
        }
    }

    if (stream->failure != NGX_HTTP_PROXY_V2_FAILURE_NONE) {
        /* let the read path consume preceding input and report the error */

        stream->output_blocked = 1;
        ngx_http_proxy_v2_notify_read(stream);
        return NGX_AGAIN;
    }

    if (sess->connection->error) {
        return NGX_ERROR;
    }

    /*
     * A shared session defers writes to the posted queue so requests
     * arriving in the same event loop turn coalesce into one writev().
     */

    if (sess->shared && r->upstream->conf->send_timeout) {
        if (in && stream->in) {
            if (sess->connection->write->ready) {
                ngx_post_event(sess->connection->write, &ngx_posted_events);

            } else if (ngx_http_proxy_v2_compose(sess) != NGX_OK) {
                return NGX_ERROR;
            }
        }

    } else if (ngx_http_proxy_v2_session_write(sess) == NGX_ERROR) {
        ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);
        (void) ngx_http_proxy_v2_session_handle_events(sess);
        return NGX_ERROR;
    }

    if (ngx_http_proxy_v2_session_handle_events(sess) != NGX_OK) {
        ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);
        return NGX_ERROR;
    }

    /* the output is consumed once written to the transport */

    rc = (stream->in || stream->queued) ? NGX_AGAIN : NGX_OK;

    stream->output_blocked = (rc == NGX_AGAIN);
    ngx_http_proxy_v2_update_write_event(stream);

    if (stream->done) {

        u = r->upstream;

        ret = ngx_http_proxy_v2_finish_body(r, ctx);

        if (ret == NGX_ERROR) {
            return NGX_ERROR;
        }

        if (ret == NGX_DONE) {
            ngx_post_event(u->peer.connection->read, &ngx_posted_events);
        }
    }

    return rc;
}


static ngx_int_t
ngx_http_proxy_v2_session_write(ngx_http_proxy_v2_session_t *sess)
{
    off_t              sent;
    ngx_chain_t       *chain;
    ngx_connection_t  *c;

    c = sess->connection;

    if (c->error) {
        return NGX_ERROR;
    }

#if (NGX_HTTP_SSL)
    if (c->ssl && c->ssl->saved_write_handler) {
        /* SSL_read() owns write readiness until its WANT_WRITE is resolved */
        return NGX_AGAIN;
    }
#endif

    sent = c->sent;

    for ( ;; ) {

        if (ngx_http_proxy_v2_compose(sess) != NGX_OK) {
            return NGX_ERROR;
        }

        if (sess->wire == NULL && !c->buffered) {
            return NGX_OK;
        }

        chain = c->send_chain(c, sess->wire, sess->send_limit);

        if (!sess->shared && sess->nattached) {
            ngx_http_proxy_v2_first_stream(sess)->connection.sent = c->sent;
        }

        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, c->log, 0,
                       "http proxy session write: %p", chain);

        if (chain == NGX_CHAIN_ERROR) {
            ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);
            return NGX_ERROR;
        }

        ngx_http_proxy_v2_wire_complete(sess, chain);

        if (c->sent != sent) {
            sess->suspect_write = 0;
        }

        if (chain || c->buffered) {

            if (chain && c->write->ready) {
                /* the send limit was reached */
                ngx_post_event(c->write, &ngx_posted_next_events);
            }

            return NGX_AGAIN;
        }

        if (sess->send_limit && c->sent - sent >= sess->send_limit) {
            ngx_post_event(c->write, &ngx_posted_next_events);
            return NGX_AGAIN;
        }
    }
}


static ngx_int_t
ngx_http_proxy_v2_compose(ngx_http_proxy_v2_session_t *sess)
{
    size_t                       budget;
    ngx_int_t                    rc;
    ngx_uint_t                   n;
    ngx_chain_t                 *cl;
    ngx_http_proxy_v2_stream_t  *stream, *next;

    /*
     * Frames are composed in rounds: queued control frames first, within
     * a budget, then one unit from each stream with output: its header
     * block, or a single DATA frame.  A round interrupted by a full batch
     * is continued from the same stream.
     */

    while (sess->wire_size < NGX_HTTP_PROXY_V2_WRITE_BATCH) {

        n = 0;
        budget = NGX_HTTP_PROXY_V2_CONTROL_BUDGET;

        while (sess->out && budget) {
            cl = sess->out;
            sess->out = cl->next;

            budget -= ngx_min(budget, (size_t) ngx_buf_size(cl->buf));

            if (ngx_http_proxy_v2_wire_add(sess, NULL, cl->buf, cl) == NULL) {
                return NGX_ERROR;
            }

            n++;
        }

        if (sess->out == NULL) {
            sess->last_out = &sess->out;
        }

        stream = ngx_http_proxy_v2_first_stream(sess);

        while (stream && stream->seq < sess->cursor) {
            stream = ngx_http_proxy_v2_next_stream(stream);
        }

        for ( /* void */ ; stream; stream = next) {
            next = ngx_http_proxy_v2_next_stream(stream);

            rc = ngx_http_proxy_v2_compose_stream(sess, stream);

            if (rc == NGX_ERROR) {
                return NGX_ERROR;
            }

            if (rc == NGX_OK) {
                n++;
            }

            if (sess->wire_size >= NGX_HTTP_PROXY_V2_WRITE_BATCH) {
                sess->cursor = next ? next->seq : 0;
                return NGX_OK;
            }
        }

        sess->cursor = 0;

        if (n == 0) {
            return NGX_OK;
        }
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_compose_stream(ngx_http_proxy_v2_session_t *sess,
    ngx_http_proxy_v2_stream_t *stream)
{
    u_char                   *p;
    size_t                    len;
    ngx_buf_t                *b;
    ngx_chain_t              *cl, *ln;
    ngx_http_proxy_v2_out_t  *out;

    if (stream->in == NULL || ngx_http_proxy_v2_stream_closed(stream)
        || stream->failure != NGX_HTTP_PROXY_V2_FAILURE_NONE)
    {
        return NGX_DECLINED;
    }

    if (stream->header_sent) {
        return ngx_http_proxy_v2_compose_data(sess, stream);
    }

    if (sess->goaway) {
        return NGX_DECLINED;
    }

    /*
     * The stream identifier is allocated when the header block is
     * composed, so that identifiers increase in the order streams are
     * opened on the wire (RFC 9113, Section 5.1.1).
     */

    if (sess->last_stream_id > NGX_HTTP_PROXY_V2_MAX_STREAM_ID - 2) {
        ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                      "no more http2 stream identifiers");

        ngx_http_proxy_v2_fail_stream(stream,
                                      NGX_HTTP_PROXY_V2_FAILURE_REFUSED);
        ngx_http_proxy_v2_notify_read(stream);
        return NGX_DECLINED;
    }

    stream->id = sess->last_stream_id ? sess->last_stream_id + 2 : 1;
    sess->last_stream_id = stream->id;

    stream->node.key = stream->id;
    ngx_rbtree_insert(&sess->streams, &stream->node);

    if (ngx_http_proxy_v2_refill_window(sess) != NGX_OK) {
        return NGX_ERROR;
    }

    ln = stream->in;
    b = ln->buf;

    ngx_log_debug1(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                   "http proxy output header, stream %ui", stream->id);

    /* bind request frames to the stream identifier on every attempt */

    for (p = b->pos; p < b->last; /* void */ ) {
        len = ngx_http_v2_parse_length(ngx_http_v2_parse_uint32(p));
        p = ngx_http_v2_write_sid(p + 5, stream->id) + len;
    }

    if (b->last_buf) {
        stream->output_closed = 1;
    }

    cl = ngx_http_proxy_v2_get_slice(stream, b);
    if (cl == NULL) {
        return NGX_ERROR;
    }

    cl->buf->last_shadow = 1;

    stream->header_sent = 1;
    stream->in = ln->next;
    ngx_free_chain(stream->connection.pool, ln);

    out = ngx_http_proxy_v2_wire_add(sess, stream, cl->buf, cl);
    if (out == NULL) {
        return NGX_ERROR;
    }

    out->headers = 1;

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_compose_data(ngx_http_proxy_v2_session_t *sess,
    ngx_http_proxy_v2_stream_t *stream)
{
    off_t                     size;
    size_t                    limit;
    ngx_buf_t                *b, *buf;
    ngx_uint_t                last;
    ngx_chain_t              *cl, *hl, *ln;
    ngx_http_proxy_v2_out_t  *out;

    /* empty buffers, such as the last one of an empty body */

    last = 0;

    while (stream->in && ngx_buf_size(stream->in->buf) == 0) {
        ln = stream->in;
        last = ln->buf->last_buf;
        stream->in = ln->next;
        ngx_free_chain(stream->connection.pool, ln);

        if (last) {
            break;
        }
    }

    cl = NULL;
    size = 0;

    if (stream->in && !last) {

        limit = ngx_max(stream->send_window, 0);
        limit = ngx_min(limit, sess->send_window);
        limit = ngx_min(limit, NGX_HTTP_V2_DEFAULT_FRAME_SIZE);

        if (limit == 0) {
            return NGX_DECLINED;
        }

        buf = stream->in->buf;

        cl = ngx_http_proxy_v2_get_slice(stream, buf);
        if (cl == NULL) {
            return NGX_ERROR;
        }

        b = cl->buf;
        size = ngx_min(ngx_buf_size(buf), (off_t) limit);

        if (size == ngx_buf_size(buf)) {

            /* the original buffer is marked as sent with the slice */

            b->last_shadow = 1;
            last = buf->last_buf;

            ln = stream->in;
            stream->in = ln->next;
            ngx_free_chain(stream->connection.pool, ln);

            while (!last && stream->in
                   && ngx_buf_size(stream->in->buf) == 0)
            {
                ln = stream->in;
                last = ln->buf->last_buf;
                stream->in = ln->next;
                ngx_free_chain(stream->connection.pool, ln);
            }

        } else if (buf->in_file) {
            b->file_last = b->file_pos + size;
            buf->file_pos = b->file_last;

        } else {
            b->last = b->pos + (size_t) size;
            buf->pos = b->last;
        }

        stream->send_window -= size;
        sess->send_window -= size;

    } else if (!last) {
        return NGX_DECLINED;
    }

    hl = ngx_http_proxy_v2_get_buf(stream);
    if (hl == NULL) {
        return NGX_ERROR;
    }

    hl->buf->last = ngx_http_proxy_v2_write_header(hl->buf->last,
                                   (size_t) size, NGX_HTTP_V2_DATA_FRAME,
                                   last ? NGX_HTTP_V2_END_STREAM_FLAG : 0,
                                   stream->id);

    if (last) {
        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy output last, stream %ui", stream->id);

        stream->output_closed = 1;
        stream->in = NULL;
    }

    if (ngx_http_proxy_v2_wire_add(sess, stream, hl->buf, hl) == NULL) {
        return NGX_ERROR;
    }

    if (cl) {
        out = ngx_http_proxy_v2_wire_add(sess, stream, cl->buf, cl);
        if (out == NULL) {
            return NGX_ERROR;
        }

        /* the payload follows the frame header */

        out->start = 0;
        out->data = 1;
    }

    return NGX_OK;
}


static ngx_chain_t *
ngx_http_proxy_v2_get_slice(ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *buf)
{
    u_char       *start;
    ngx_buf_t    *b;
    ngx_chain_t  *cl;

    cl = ngx_chain_get_free_buf(stream->connection.pool, &stream->free);
    if (cl == NULL) {
        return NULL;
    }

    b = cl->buf;
    start = b->start;

    ngx_memcpy(b, buf, sizeof(ngx_buf_t));

    /*
     * restore b->start to preserve memory allocated in the buffer,
     * to reuse it later for DATA frame headers
     */

    b->start = start;

    b->tag = (ngx_buf_tag_t) &ngx_http_proxy_v2_body_output_filter;
    b->shadow = buf;
    b->last_shadow = 0;
    b->last_buf = 0;
    b->last_in_chain = 0;
    b->flush = 1;

    return cl;
}


static ngx_http_proxy_v2_out_t *
ngx_http_proxy_v2_wire_add(ngx_http_proxy_v2_session_t *sess,
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b, ngx_chain_t *link)
{
    ngx_http_proxy_v2_out_t  *out;

    out = sess->wire_free;

    if (out) {
        sess->wire_free = out->next;

    } else {
        out = ngx_palloc(sess->connection->pool,
                         sizeof(ngx_http_proxy_v2_out_t));
        if (out == NULL) {
            return NULL;
        }
    }

    out->chain.buf = b;
    out->chain.next = NULL;
    out->stream = stream;
    out->link = link;
    out->size = ngx_buf_size(b);
    out->start = 1;
    out->headers = 0;
    out->data = 0;

    *sess->wire_last = &out->chain;
    sess->wire_last = &out->chain.next;
    sess->wire_size += out->size;

    if (stream) {
        stream->queued++;
    }

    return out;
}


static void
ngx_http_proxy_v2_wire_complete(ngx_http_proxy_v2_session_t *sess,
    ngx_chain_t *chain)
{
    ngx_buf_t                   *b;
    ngx_chain_t                 *cl;
    ngx_http_proxy_v2_out_t     *out;
    ngx_http_proxy_v2_stream_t  *stream;

    /* the entries before the returned chain are written */

    while (sess->wire && sess->wire != chain) {
        out = (ngx_http_proxy_v2_out_t *) sess->wire;
        sess->wire = out->chain.next;
        sess->wire_size -= out->size;

        cl = out->link;
        stream = out->stream;

        if (stream) {
            b = cl->buf;

            if (b->shadow && b->last_shadow) {

                /* mark the original buffer as sent */

                b->shadow->pos = b->shadow->last;
                b->shadow->file_pos = b->shadow->file_last;
            }

            b->shadow = NULL;

            cl->next = stream->free;
            stream->free = cl;

            if (sess->shared) {
                stream->connection.sent += out->size;
            }

            if (--stream->queued == 0) {
                if (stream->output_blocked) {
                    ngx_post_event(&stream->write, &ngx_posted_events);
                }

                if (stream->done) {
                    ngx_http_proxy_v2_notify_read(stream);
                }
            }

        } else if (cl) {
            cl->next = sess->free;
            sess->free = cl;
        }

        out->next = sess->wire_free;
        sess->wire_free = out;
    }

    if (sess->wire == NULL) {
        sess->wire_last = &sess->wire;
    }
}


static ngx_int_t
ngx_http_proxy_v2_wire_detach(ngx_http_proxy_v2_session_t *sess,
    ngx_http_proxy_v2_stream_t *stream)
{
    ngx_int_t                 rc;
    ngx_chain_t             **ll;
    ngx_http_proxy_v2_out_t  *out;

    /*
     * The output of a stream released before it is written is removed
     * from the wire, unless a frame of it is partially written already:
     * NGX_BUSY.  NGX_DONE means its header block was not written either.
     */

    if (stream->queued == 0) {
        return NGX_OK;
    }

    out = (ngx_http_proxy_v2_out_t *) sess->wire;

    if (out->stream == stream
        && (!out->start || ngx_buf_size(out->chain.buf) != out->size))
    {
        return NGX_BUSY;
    }

    rc = NGX_AGAIN;
    ll = &sess->wire;

    while (*ll) {
        out = (ngx_http_proxy_v2_out_t *) *ll;

        if (out->stream != stream) {
            ll = &out->chain.next;
            continue;
        }

        *ll = out->chain.next;
        sess->wire_size -= out->size;

        if (out->data) {
            /* the connection window is not used */
            sess->send_window += out->size;
        }

        if (out->headers) {
            rc = NGX_DONE;
        }

        out->next = sess->wire_free;
        sess->wire_free = out;
    }

    sess->wire_last = ll;
    stream->queued = 0;

    return rc;
}


static ngx_int_t
ngx_http_proxy_v2_wire_tail(ngx_http_proxy_v2_session_t *sess,
    ngx_http_proxy_v2_stream_t *stream)
{
    off_t                     size;
    u_char                   *p;
    ssize_t                   n;
    ngx_buf_t                *b;
    ngx_chain_t              *end;
    ngx_http_proxy_v2_out_t  *out;

    /* the frame is the first one on the wire, at most a header block */

    size = 0;

    for (end = sess->wire; end; end = end->next) {
        out = (ngx_http_proxy_v2_out_t *) end;

        if (out->stream != stream || (end != sess->wire && out->start)) {
            break;
        }

        size += ngx_buf_size(end->buf);
    }

    b = &sess->tail;

    if ((off_t) (b->end - b->start) < size) {
        p = ngx_palloc(sess->connection->pool, size);
        if (p == NULL) {
            return NGX_ERROR;
        }

        if (b->start) {
            ngx_pfree(sess->connection->pool, b->start);
        }

        b->start = p;
        b->end = p + size;
    }

    p = b->start;

    /* stop at the frame boundary as buffers are unlinked from head */

    while (sess->wire != end) {
        out = (ngx_http_proxy_v2_out_t *) sess->wire;

        if (!out->chain.buf->in_file) {
            p = ngx_cpymem(p, out->chain.buf->pos,
                           out->chain.buf->last - out->chain.buf->pos);

        } else {
            size = ngx_buf_size(out->chain.buf);

            n = ngx_read_file(out->chain.buf->file, p, (size_t) size,
                              out->chain.buf->file_pos);

            if (n != (ssize_t) size) {
                return NGX_ERROR;
            }

            p += n;
        }

        sess->wire = out->chain.next;
        sess->wire_size -= out->size;
        stream->queued--;

        out->next = sess->wire_free;
        sess->wire_free = out;
    }

    ngx_log_debug2(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                   "http proxy stream %ui tail: %uz",
                   stream->id, (size_t) (p - b->start));

    b->pos = b->start;
    b->last = p;
    b->memory = 1;
    b->flush = 1;

    out = sess->wire_free;
    sess->wire_free = out->next;

    out->chain.buf = b;
    out->chain.next = sess->wire;
    out->stream = NULL;
    out->link = NULL;
    out->size = b->last - b->pos;
    out->start = 0;
    out->headers = 0;
    out->data = 0;

    if (sess->wire == NULL) {
        sess->wire_last = &out->chain.next;
    }

    sess->wire = &out->chain;
    sess->wire_size += out->size;

    return NGX_OK;
}


static void
ngx_http_proxy_v2_wire_drop(ngx_http_proxy_v2_session_t *sess)
{
    ngx_chain_t              *cl;
    ngx_http_proxy_v2_out_t  *out;

    /* unwritten entries are dropped, request buffers are not touched */

    while (sess->wire) {
        out = (ngx_http_proxy_v2_out_t *) sess->wire;
        sess->wire = out->chain.next;

        cl = out->link;

        if (out->stream) {
            out->stream->queued--;

        } else if (cl) {
            cl->next = sess->free;
            sess->free = cl;
        }

        out->next = sess->wire_free;
        sess->wire_free = out;
    }

    sess->wire_last = &sess->wire;
    sess->wire_size = 0;
    sess->cursor = 0;
}


static ngx_inline ngx_uint_t
ngx_http_proxy_v2_output_pending(ngx_http_proxy_v2_session_t *sess)
{
    return sess->out != NULL || sess->wire != NULL
           || sess->connection->buffered;
}


static ngx_inline ngx_uint_t
ngx_http_proxy_v2_input_pending(ngx_http_proxy_v2_session_t *sess)
{
    return sess->buffer.pos != sess->buffer.last
           || sess->in_frame || sess->continuation_sid;
}


static ngx_uint_t
ngx_http_proxy_v2_need_read(ngx_http_proxy_v2_session_t *sess)
{
    ngx_http_proxy_v2_stream_t  *stream;

    if (ngx_http_proxy_v2_input_pending(sess) || sess->deadline.timer_set) {
        return 1;
    }

    for (stream = ngx_http_proxy_v2_first_stream(sess);
         stream;
         stream = ngx_http_proxy_v2_next_stream(stream))
    {
        if (!stream->done
            && stream->failure == NGX_HTTP_PROXY_V2_FAILURE_NONE)
        {
            return 1;
        }
    }

    return 0;
}


static ngx_inline ngx_uint_t
ngx_http_proxy_v2_waiting_for_output(ngx_http_proxy_v2_stream_t *stream)
{
    return stream->queued
           || (!stream->session->shared
               && ngx_http_proxy_v2_output_pending(stream->session));
}


static ngx_int_t
ngx_http_proxy_v2_finish_body(ngx_http_request_t *r,
    ngx_http_proxy_v2_ctx_t *ctx)
{
    ngx_int_t                     rc;
    ngx_http_proxy_v2_stream_t   *stream;
    ngx_http_proxy_v2_session_t  *sess;

    /* body length and retry decisions must be settled before completion */

    if (!ctx->body_started) {
        return NGX_AGAIN;
    }

    rc = ngx_http_proxy_v2_process_body(r, ctx);

    if (rc != NGX_DONE) {
        return rc;
    }

    stream = ctx->stream;
    sess = stream->session;

    /* only an exclusive stream waits for connection-level control frames */

    if (stream->header_block != NULL || stream->headers != NULL
        || ngx_http_proxy_v2_waiting_for_output(stream)
        || (!sess->shared && sess->read_status == NGX_OK
            && ngx_http_proxy_v2_input_pending(sess)))
    {
        return NGX_AGAIN;
    }

    if (!r->reading_body
        && !((stream->output_closed || stream->output_discarded)
             && !stream->output_blocked && stream->in == NULL))
    {
        /*
         * The response is complete while the request body is still being
         * sent: stop sending it instead of waiting for the upstream to
         * accept it.  Unless reset with NO_ERROR, the stream is cancelled
         * when released.
         */

        stream->in = NULL;
        stream->output_discarded = 1;
        stream->output_blocked = 0;
    }

    r->upstream->pipe->length = 0;

    return NGX_DONE;
}


static ngx_int_t
ngx_http_proxy_v2_process_header(ngx_http_request_t *r)
{
    ngx_int_t                    rc;
    ngx_http_proxy_v2_ctx_t     *ctx;
    ngx_http_proxy_v2_stream_t  *stream;

#if (NGX_HTTP_CACHE)
    if (r->cached) {
        return ngx_http_proxy_v2_process_cached_header(r);
    }
#endif

    ctx = ngx_http_proxy_v2_get_ctx(r);

    if (ctx == NULL) {

        if (!r->upstream->request_sent) {

            /*
             * The upstream can send its connection preface as soon as
             * the connection is established, before the request is sent
             * and the stream is set up: the input is processed later.
             */

            return NGX_AGAIN;
        }

        return NGX_ERROR;
    }

    stream = ctx->stream;

    /* queued headers precede a subsequently received reset or error */

    if (stream->headers) {
        rc = ngx_http_proxy_v2_process_headers(r, stream);
        ngx_http_proxy_v2_update_read_event(stream);
        return rc;
    }

    if (stream->failure & NGX_HTTP_PROXY_V2_FAILURE_INVALID) {
        ngx_http_proxy_v2_log_failure(r, stream);
        return NGX_HTTP_UPSTREAM_INVALID_HEADER;
    }

    /* transport errors and EOF are published on the logical read event */

    ngx_http_proxy_v2_update_read_event(stream);

    return NGX_AGAIN;
}


#if (NGX_HTTP_CACHE)

static ngx_int_t
ngx_http_proxy_v2_process_cached_header(ngx_http_request_t *r)
{
    ngx_buf_t                   *b;
    ngx_int_t                    rc;
    ngx_uint_t                   new_frame;
    ngx_http_proxy_v2_stream_t   stream;
    ngx_http_proxy_v2_session_t  sess;

    /*
     * The cache file stores the raw response header frames; they are
     * replayed through a stack-local session without a connection.
     */

    b = &r->upstream->buffer;

    ngx_memzero(&sess, sizeof(ngx_http_proxy_v2_session_t));
    ngx_memzero(&stream, sizeof(ngx_http_proxy_v2_stream_t));

    sess.connection = r->connection;
    stream.session = &sess;
    stream.last_headers = &stream.headers;
    stream.connection.data = r;
    stream.connection.pool = r->pool;
    stream.connection.log = r->connection->log;
    stream.header_buffer_size = r->upstream->conf->buffer_size;

    for ( ;; ) {

        if (stream.headers != NULL) {

            if (stream.headers->status == NGX_HTTP_EARLY_HINTS) {

                /* early hints are not replayed from cache */

                stream.headers = stream.headers->next;

                if (stream.headers == NULL) {
                    stream.last_headers = &stream.headers;
                }

                continue;
            }

            return ngx_http_proxy_v2_process_headers(r, &stream);
        }

        if (b->pos == b->last) {
            return NGX_HTTP_UPSTREAM_INVALID_HEADER;
        }

        new_frame = !sess.in_frame;

        if (new_frame) {
            if (ngx_http_proxy_v2_parse_frame(&sess, b) != NGX_OK
                || ngx_http_proxy_v2_validate_frame(&sess) != NGX_OK
                || (sess.type != NGX_HTTP_V2_HEADERS_FRAME
                    && sess.type != NGX_HTTP_V2_CONTINUATION_FRAME))
            {
                return NGX_HTTP_UPSTREAM_INVALID_HEADER;
            }
        }

        rc = ngx_http_proxy_v2_parse_headers(&stream, b, new_frame);

        if (rc != NGX_OK && (rc != NGX_AGAIN || b->pos != b->last)) {
            return NGX_HTTP_UPSTREAM_INVALID_HEADER;
        }
    }
}


static ngx_int_t
ngx_http_proxy_v2_record_header(ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *b, ngx_uint_t new_frame)
{
    u_char                       *p;
    size_t                        size;
    ngx_http_proxy_v2_session_t  *sess;

    /*
     * Raw final response header frames are kept for cached responses so
     * that they can be copied to u->buffer and stored in the cache file.
     */

    sess = stream->session;

    if (stream->raw == NULL) {
        stream->raw = ngx_pnalloc(stream->connection.pool,
                                  stream->header_buffer_size);
        if (stream->raw == NULL) {
            return NGX_ERROR;
        }
    }

    p = stream->raw + stream->raw_len;

    if (new_frame) {
        p = ngx_http_proxy_v2_write_header(p, sess->rest, sess->type,
                                           sess->flags, sess->stream_id);
    }

    size = ngx_min((size_t) (b->last - b->pos), sess->rest);
    ngx_memcpy(p, b->pos, size);

    stream->raw_len = p + size - stream->raw;

    return NGX_OK;
}

#endif


static ngx_int_t
ngx_http_proxy_v2_parse_headers(ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *b, ngx_uint_t new_frame)
{
    size_t                             size;
    ngx_int_t                          rc, status;
    ngx_table_elt_t                   *h;
    ngx_connection_t                  *c;
    ngx_http_proxy_v2_session_t       *sess;
    ngx_http_proxy_v2_header_block_t  *block;

    c = &stream->connection;
    sess = stream->session;
    block = stream->header_block;

    if (block == NULL) {
        block = ngx_pcalloc(c->pool, sizeof(*block));
        if (block == NULL) {
            return NGX_ERROR;
        }

        if (ngx_list_init(&block->fields, c->pool, 4,
                          sizeof(ngx_table_elt_t)) != NGX_OK)
        {
            return NGX_ERROR;
        }

        stream->header_block = block;

        ngx_log_debug0(NGX_LOG_DEBUG_HTTP, c->log, 0,
                       "http proxy parse header: start");

        stream->fragment_state = 0;
        stream->field_seen = 0;
        stream->size_updates = 0;
        stream->header_limit = stream->header_buffer_size;
        stream->end_stream = (sess->flags & NGX_HTTP_V2_END_STREAM_FLAG) != 0;
    }

    if (new_frame) {
        /* bound the entire frame before recording any part of it for cache */

        size = NGX_HTTP_V2_FRAME_HEADER_SIZE + sess->rest;

        if (block->length > stream->header_buffer_size
            || size > stream->header_buffer_size - block->length)
        {
            ngx_log_error(NGX_LOG_ERR, c->log, 0,
                          "upstream sent too large http2 %s block",
                          stream->headers_parsed ? "trailer" : "header");
            return ngx_http_proxy_v2_stream_error(stream,
                                                  NGX_HTTP_PROXY_V2_CANCEL);
        }

        block->length += size;
    }

#if (NGX_HTTP_CACHE)
    if (!stream->headers_parsed
        && !((ngx_http_request_t *) c->data)->cached
        && ((ngx_http_request_t *) c->data)->cache != NULL)
    {
        if (ngx_http_proxy_v2_record_header(stream, b, new_frame) != NGX_OK) {
            return NGX_ERROR;
        }
    }
#endif

    for ( ;; ) {
        rc = ngx_http_proxy_v2_parse_header(stream, b);

        if (rc == NGX_AGAIN) {
            /* a complete frame can precede the rest of its header block */

            return sess->in_frame ? NGX_AGAIN : NGX_OK;
        }

        if (rc == NGX_ERROR || rc == NGX_HTTP_PROXY_V2_STREAM_ERROR) {
            return rc;
        }

        if (rc == NGX_HTTP_PARSE_HEADER_DONE) {
            if (stream->headers_parsed) {
                if (!stream->end_stream) {
                    ngx_log_error(NGX_LOG_ERR, c->log, 0,
                                  "upstream sent trailer without "
                                  "end stream flag");
                    return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
                }

                stream->trailers = block;

            } else {
                if (block->status == 0) {
                    ngx_log_error(NGX_LOG_ERR, c->log, 0,
                                  "upstream sent no :status header");
                    return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
                }

                if (block->status == NGX_HTTP_EARLY_HINTS) {
                    if (stream->end_stream) {
                        ngx_log_error(NGX_LOG_ERR, c->log, 0,
                                      "upstream prematurely closed stream");
                        return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
                    }

                    if (++stream->early_hints
                        > NGX_HTTP_PROXY_V2_MAX_EARLY_HINTS)
                    {
                        ngx_log_error(NGX_LOG_ERR, c->log, 0,
                                      "upstream sent too many early hints");
                        return ngx_http_proxy_v2_stream_error(stream,
                                                      NGX_HTTP_PROXY_V2_CANCEL);
                    }

#if (NGX_HTTP_CACHE)
                    /* early hints are not stored in cache files */
                    stream->raw_len = 0;
#endif
                }

                *stream->last_headers = block;
                stream->last_headers = &block->next;

                if (block->status != NGX_HTTP_EARLY_HINTS) {
                    stream->headers_parsed = 1;
                }
            }

            if (stream->end_stream) {
                stream->done = 1;
            }

            ngx_log_debug0(NGX_LOG_DEBUG_HTTP, c->log, 0,
                           "http proxy header block done");

            stream->header_block = NULL;

            return NGX_OK;
        }

        ngx_log_debug2(NGX_LOG_DEBUG_HTTP, c->log, 0,
                       "http proxy header: \"%V: %V\"",
                       &stream->name, &stream->value);

        if (stream->name.len && stream->name.data[0] == ':') {
            if (stream->headers_parsed
                || stream->name.len != sizeof(":status") - 1
                || ngx_strncmp(stream->name.data, ":status",
                               sizeof(":status") - 1) != 0)
            {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent invalid header \"%V: %V\"",
                              &stream->name, &stream->value);
                return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
            }

            if (block->status) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent duplicate :status header");
                return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
            }

            status = stream->value.len == 3
                     ? ngx_atoi(stream->value.data, 3) : NGX_ERROR;

            if (status == NGX_ERROR) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent invalid :status \"%V\"",
                              &stream->value);
                return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
            }

            if (status < NGX_HTTP_OK && status != NGX_HTTP_EARLY_HINTS) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent unexpected :status \"%V\"",
                              &stream->value);
                return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
            }

            block->status = status;
            continue;
        }

        if (!stream->headers_parsed && block->status == 0) {
            ngx_log_error(NGX_LOG_ERR, c->log, 0,
                          "upstream sent no :status header");
            return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
        }

        if (ngx_http_proxy_v2_check_forbidden_header(&stream->name) != NGX_OK) {
            ngx_log_error(NGX_LOG_ERR, c->log, 0,
                          "upstream sent forbidden http2 header \"%V: %V\"",
                          &stream->name, &stream->value);
            return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
        }

        h = ngx_list_push(&block->fields);
        if (h == NULL) {
            return NGX_ERROR;
        }

        ngx_memzero(h, sizeof(ngx_table_elt_t));
        h->key = stream->name;
        h->value = stream->value;
        h->lowcase_key = h->key.data;
        h->hash = ngx_hash_key(h->key.data, h->key.len);
    }
}


static ngx_int_t
ngx_http_proxy_v2_check_forbidden_header(ngx_str_t *name)
{
    switch (name->len) {

    case 7:
        if (ngx_memcmp(name->data, "upgrade", 7) == 0) {
            return NGX_ERROR;
        }
        break;

    case 10:
        if (ngx_memcmp(name->data, "connection", 10) == 0
            || ngx_memcmp(name->data, "keep-alive", 10) == 0)
        {
            return NGX_ERROR;
        }
        break;

    case 16:
        if (ngx_memcmp(name->data, "proxy-connection", 16) == 0) {
            return NGX_ERROR;
        }
        break;

    case 17:
        if (ngx_memcmp(name->data, "transfer-encoding", 17) == 0) {
            return NGX_ERROR;
        }
        break;
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_process_headers(ngx_http_request_t *r,
    ngx_http_proxy_v2_stream_t *stream)
{
    size_t                             n;
    ngx_int_t                          rc;
    ngx_http_upstream_t               *u;
    ngx_http_upstream_main_conf_t     *umcf;
    ngx_http_proxy_v2_header_block_t  *block;

    u = r->upstream;
    block = stream->headers;

    /* only complete header blocks reach the request layer */

    if (block->status == NGX_HTTP_EARLY_HINTS) {
        n = ngx_min(block->length, (size_t) (u->buffer.end - u->buffer.last));
        u->buffer.last += n;
        u->buffer.pos = u->buffer.last;
        umcf = NULL;

    } else {
#if (NGX_HTTP_CACHE)
        if (r->cache != NULL && !r->cached) {
            if ((size_t) (u->buffer.end - u->buffer.last) < stream->raw_len) {
                ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                              "upstream sent too big header");
                return NGX_HTTP_UPSTREAM_INVALID_HEADER;
            }

            if (stream->raw_len) {
                u->buffer.last = ngx_cpymem(u->buffer.last, stream->raw,
                                            stream->raw_len);
                u->buffer.pos = u->buffer.last;
            }
        }
#endif

        if (stream->session->refused) {
            stream->session->refused = 0;
            ngx_http_proxy_v2_session_update(stream->session);
        }

        umcf = ngx_http_get_module_main_conf(r, ngx_http_upstream_module);
    }

    u->headers_in.status_n = block->status;

    if (u->state != NULL && u->state->status == 0) {
        u->state->status = block->status;
    }

    rc = ngx_http_proxy_v2_apply_headers(r, block, &u->headers_in.headers,
                                         umcf);
    if (rc != NGX_OK) {
        return rc;
    }

    stream->headers = block->next;
    if (stream->headers == NULL) {
        stream->last_headers = &stream->headers;
    }

    return (block->status == NGX_HTTP_EARLY_HINTS)
           ? NGX_HTTP_UPSTREAM_EARLY_HINTS : NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_apply_headers(ngx_http_request_t *r,
    ngx_http_proxy_v2_header_block_t *block, ngx_list_t *fields,
    ngx_http_upstream_main_conf_t *umcf)
{
    ngx_int_t                    rc;
    ngx_uint_t                   i;
    ngx_list_part_t             *part;
    ngx_table_elt_t             *src, *dst;
    ngx_http_upstream_header_t  *hh;

    part = &block->fields.part;
    src = part->elts;

    for (i = 0; /* void */; i++) {
        if (i >= part->nelts) {
            if (part->next == NULL) {
                break;
            }

            part = part->next;
            src = part->elts;
            i = 0;
        }

        dst = ngx_list_push(fields);
        if (dst == NULL) {
            return NGX_ERROR;
        }

        /* decoded strings already belong to the request pool */

        *dst = src[i];

        if (umcf != NULL) {
            hh = ngx_hash_find(&umcf->headers_in_hash, dst->hash,
                               dst->lowcase_key, dst->key.len);

            if (hh != NULL) {
                rc = hh->handler(r, dst, hh->offset);
                if (rc != NGX_OK) {
                    return rc;
                }
            }
        }
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_filter_init(void *data)
{
    ngx_http_request_t  *r = data;

    ngx_int_t                 rc;
    ngx_http_upstream_t      *u;
    ngx_http_proxy_v2_ctx_t  *ctx;

    u = r->upstream;
    ctx = ngx_http_get_module_ctx(r, ngx_http_proxy_v2_module);

    if (ctx == NULL) {
        return NGX_ERROR;
    }

    if (u->headers_in.status_n == NGX_HTTP_NO_CONTENT
        || u->headers_in.status_n == NGX_HTTP_NOT_MODIFIED
        || ctx->ctx.head)
    {
        ctx->length = 0;

    } else {
        ctx->length = u->headers_in.content_length_n;
    }

    if (ctx->length != -1 && ctx->stream->data_parsed > ctx->length) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "upstream sent response body larger "
                      "than indicated content length");
        ngx_http_proxy_v2_fail_stream(ctx->stream,
                                      NGX_HTTP_PROXY_V2_FAILURE_STREAM);
        ctx->stream->rst_sent_error = NGX_HTTP_PROXY_V2_PROTOCOL_ERROR;
        return NGX_ERROR;
    }

    /* Flush a partial tail even when the stream is waiting for more DATA. */
    u->pipe->length = 1;
    ctx->body_started = 1;

    if (ctx->stream->read.timer_set) {
        ngx_del_timer(&ctx->stream->read);
    }

    /* Header storage is independent of the space reserved for DATA. */

    ngx_free_chain(u->pipe->pool, u->pipe->preread_bufs);
    u->pipe->preread_bufs = NULL;

    rc = ngx_http_proxy_v2_finish_body(r, ctx);

    if (rc == NGX_ERROR) {
        return NGX_ERROR;
    }

    if (rc == NGX_AGAIN && ctx->stream->done
        && ngx_http_proxy_v2_waiting_for_output(ctx->stream))
    {
        ngx_post_event(u->peer.connection->write, &ngx_posted_events);
    }

    ngx_http_proxy_v2_update_read_event(ctx->stream);

    if (rc == NGX_DONE) {
        /* Empty body already complete: skip pipe buffer allocation. */
        ctx->stream->read.ready = 0;
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_body_filter(ngx_event_pipe_t *p, ngx_buf_t *b)
{
    ngx_buf_t                *buf;
    ngx_chain_t              *cl;
    ngx_http_request_t       *r;
    ngx_http_proxy_v2_ctx_t  *ctx;

    if (b->pos == b->last) {
        return NGX_OK;
    }

    if (p->upstream_error) {
        return NGX_ERROR;
    }

    cl = ngx_chain_get_free_buf(p->pool, &p->free);
    if (cl == NULL) {
        return NGX_ERROR;
    }

    buf = cl->buf;
    *buf = *b;
    buf->shadow = b;
    buf->tag = p->tag;
    buf->last_shadow = 1;
    buf->recycled = 1;
    b->shadow = buf;

    if (p->in) {
        *p->last_in = cl;

    } else {
        p->in = cl;
    }

    p->last_in = &cl->next;

    r = p->input_ctx;
    ctx = ngx_http_get_module_ctx(r, ngx_http_proxy_v2_module);

    if (ctx == NULL) {
        return NGX_ERROR;
    }

    if (ctx->stream->data == NULL
        && ngx_http_proxy_v2_finish_body(r, ctx) == NGX_ERROR)
    {
        return NGX_ERROR;
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_process_body(ngx_http_request_t *r,
    ngx_http_proxy_v2_ctx_t *ctx)
{
    ngx_http_proxy_v2_stream_t  *stream;

    stream = ctx->stream;

    /* deliver queued DATA before trailers or a stream failure */

    if (stream->data) {
        return NGX_AGAIN;
    }

    /*
     * A complete response is delivered even if the session failed later,
     * unless the failure was caused by a frame of the stream.
     */

    if (stream->failure != NGX_HTTP_PROXY_V2_FAILURE_NONE) {
        ngx_http_proxy_v2_log_failure(r, stream);
        return NGX_ERROR;
    }

    if (stream->done && ctx->length > stream->data_parsed) {
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "upstream prematurely closed stream");
        ngx_http_proxy_v2_fail_stream(stream,
                                      NGX_HTTP_PROXY_V2_FAILURE_STREAM);
        stream->rst_sent_error = NGX_HTTP_PROXY_V2_PROTOCOL_ERROR;
        return NGX_ERROR;
    }

    if (stream->trailers != NULL) {
        if (ngx_http_proxy_v2_apply_headers(r, stream->trailers,
                                            &r->upstream->headers_in.trailers,
                                            NULL)
            != NGX_OK)
        {
            return NGX_ERROR;
        }

        stream->trailers = NULL;
    }

    /* receive completion still requires input and output to be drained */

    return stream->done ? NGX_DONE : NGX_AGAIN;
}


static void
ngx_http_proxy_v2_log_failure(ngx_http_request_t *r,
    ngx_http_proxy_v2_stream_t *stream)
{
    /* other failures are logged where they are detected */

    switch (stream->failure) {

    case NGX_HTTP_PROXY_V2_FAILURE_RESET:
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "upstream rejected request with error %ui",
                      stream->rst_received_error);
        break;

    case NGX_HTTP_PROXY_V2_FAILURE_EOF:
        ngx_log_error(NGX_LOG_ERR, r->connection->log, 0,
                      "upstream prematurely closed connection");
        break;

    default:
        break;
    }
}


static void
ngx_http_proxy_v2_free_data(void *data)
{
    ngx_buf_t  *b = data;

    if (b->start) {
        ngx_free(b->start);
        b->start = NULL;
    }
}


static ngx_inline void
ngx_http_proxy_v2_release_data_buf(ngx_pool_t *pool, ngx_buf_t *b)
{
    if (b->tag == &ngx_http_proxy_v2_module) {
        ngx_http_proxy_v2_free_data(b);

    } else if ((size_t) (b->end - b->start) > pool->max
               && ngx_pfree(pool, b->start) == NGX_OK)
    {
        b->start = NULL;
    }
}


static void
ngx_http_proxy_v2_free_data_chain(ngx_pool_t *pool, ngx_chain_t *cl)
{
    for ( /* void */ ; cl; cl = cl->next) {
        ngx_http_proxy_v2_release_data_buf(pool, cl->buf);
    }
}


static ngx_inline ngx_uint_t
ngx_http_proxy_v2_spare_limit(ngx_http_proxy_v2_stream_t *stream)
{
    size_t                        limit;
    ngx_http_request_t           *r;
    ngx_http_proxy_v2_session_t  *sess;

    r = stream->connection.data;
    sess = stream->session;

    limit = ngx_min(NGX_HTTP_PROXY_V2_READ_BUDGET, stream->window_target);
    if (sess->data_limit) {
        limit = ngx_min(limit, sess->data_limit);
    }

    limit /= r->upstream->conf->bufs.size;

    return ngx_max(limit, 1);
}


static void
ngx_http_proxy_v2_trim_spare(ngx_http_proxy_v2_stream_t *stream)
{
    ngx_uint_t    limit;
    ngx_pool_t   *pool;
    ngx_chain_t  *cl, **ll;

    limit = ngx_http_proxy_v2_spare_limit(stream);

    if (stream->nspare <= limit) {
        return;
    }

    pool = stream->connection.pool;

    for (ll = &stream->spare; *ll && stream->nspare > limit; /* void */ ) {
        cl = *ll;

        ngx_http_proxy_v2_release_data_buf(pool, cl->buf);

        if (cl->buf->start == NULL) {
            *ll = cl->next;
            cl->next = stream->free_data;
            stream->free_data = cl;
            stream->nspare--;

        } else {
            ll = &cl->next;
        }
    }
}


static ngx_chain_t *
ngx_http_proxy_v2_get_data_buf(ngx_http_proxy_v2_stream_t *stream)
{
    size_t               size;
    ngx_buf_t           *b;
    ngx_chain_t         *cl;
    ngx_http_request_t  *r;
    ngx_pool_cleanup_t  *cln;

    r = stream->connection.data;
    cl = ngx_chain_get_free_buf(r->pool, &stream->free_data);
    if (cl == NULL) {
        return NULL;
    }

    b = cl->buf;

    /* DATA can remain in the pipe after its stream has been detached. */

    if (b->tag == NULL) {
        cln = ngx_pool_cleanup_add(r->pool, 0);
        if (cln == NULL) {
            return NULL;
        }

        cln->handler = ngx_http_proxy_v2_free_data;
        cln->data = b;
        b->tag = (ngx_buf_tag_t) &ngx_http_proxy_v2_module;
        b->temporary = 1;
    }

    size = r->upstream->conf->bufs.size;
    b->start = ngx_alloc(size, r->connection->log);
    if (b->start == NULL) {
        return NULL;
    }

    b->pos = b->start;
    b->last = b->start;
    b->end = b->start + size;

    return cl;
}


static ngx_inline ngx_int_t
ngx_http_proxy_v2_read_result(ngx_http_proxy_v2_session_t *sess, ssize_t n)
{
#if (NGX_HTTP_SSL)
    ngx_connection_t  *c;
#endif

    if (n > 0) {
        sess->received += n;
        sess->suspect_read = 0;
        return NGX_OK;
    }

    if (n == NGX_ERROR) {
        ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);

    } else if (n == 0) {
        ngx_http_proxy_v2_fail_session(sess, NGX_DONE);

#if (NGX_HTTP_SSL)
        c = sess->connection;

        if (c->ssl != NULL && c->ssl->saved_write_handler != NULL) {
            /* a terminal SSL_read() no longer owns write readiness */

            c->write->handler = c->ssl->saved_write_handler;
            c->ssl->saved_write_handler = NULL;
            c->write->ready = 1;
            ngx_post_event(c->write, &ngx_posted_events);
        }
#endif
    }

    return NGX_DONE;
}


static ngx_int_t
ngx_http_proxy_v2_read_data(ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b,
    size_t size)
{
    u_char                       *end;
    size_t                        len, left;
    ssize_t                       n;
    ngx_uint_t                    partial;
    ngx_buf_t                    *buf;
    ngx_chain_t                   next, *cl, **head, **ll, **last, *saved;
    ngx_connection_t             *c;
    ngx_http_proxy_v2_session_t  *sess;

    sess = stream->session;
    c = sess->connection;

    if (!c->read->ready) {
        return NGX_DONE;
    }

#if (NGX_HTTP_SSL)
    if (c->ssl && c->ssl->saved_read_handler) {
        return NGX_DONE;
    }
#endif

    partial = 0;

    if (sess->data_limit) {
        if (stream->data_size >= sess->data_limit) {
            sess->read_gated = 1;
            return NGX_DONE;
        }

        if (size > sess->data_limit - stream->data_size) {
            size = sess->data_limit - stream->data_size;
            partial = 1;
        }
    }

    /* Only the tail can have space left from an earlier read. */

    last = stream->tail ? &stream->tail->next : &stream->data;
    head = last;

    if (stream->tail && stream->tail->buf->last != stream->tail->buf->end) {
        head = &stream->tail;
    }

    *last = stream->spare;
    left = size;

    for (ll = head; /* void */; ll = &cl->next) {
        cl = *ll;

        if (cl == NULL) {
            cl = ngx_http_proxy_v2_get_data_buf(stream);
            if (cl == NULL) {
                stream->spare = *last;
                *last = NULL;
                ngx_http_proxy_v2_trim_spare(stream);
                return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_INTERNAL_ERROR);
            }

            *ll = cl;
            stream->nspare++;
        }

        buf = cl->buf;
        len = buf->end - buf->last;

        if (left <= len) {
            break;
        }

        left -= len;
    }

    /* Read ahead only through padding and the next frame header. */

    saved = cl->next;
    end = buf->end;
    buf->end = buf->last + left;

    if (partial) {
        cl->next = NULL;
        n = c->recv_chain(c, *head, size);

    } else {
        b->pos = b->start;
        b->last = b->start;
        next.buf = b;
        next.next = NULL;
        cl->next = &next;
        n = c->recv_chain(c, *head,
                          size + sess->padding + NGX_HTTP_V2_FRAME_HEADER_SIZE);
    }

    buf->end = end;
    cl->next = saved;

    if (n <= 0) {
        /* Detach unused buffers before EOF or an error notifies streams. */
        stream->spare = *last;
        *last = NULL;
        ngx_http_proxy_v2_trim_spare(stream);
    }

    if (ngx_http_proxy_v2_read_result(sess, n) != NGX_OK) {
        return NGX_DONE;
    }

    if ((size_t) n > size) {
        b->last += n - size;
        n = size;
    }

    stream->data_size += n;
    stream->data_parsed += n;
    sess->rest -= n;

    left = n;

    for (cl = *head; /* void */; cl = cl->next) {
        if (cl != stream->tail) {
            stream->nspare--;
        }

        buf = cl->buf;
        len = ngx_min(left, (size_t) (buf->end - buf->last));
        buf->last += len;
        left -= len;

        if (left == 0) {
            stream->tail = cl;
            stream->spare = cl->next;
            cl->next = NULL;
            ngx_http_proxy_v2_trim_spare(stream);
            return NGX_OK;
        }
    }
}


static ngx_int_t
ngx_http_proxy_v2_parse_data(ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b)
{
    ngx_int_t                     rc;
    ngx_http_proxy_v2_session_t  *sess;

    sess = stream->session;

    if (sess->flags & NGX_HTTP_V2_PADDED_FLAG) {
        if (b->pos == b->last) {
            return NGX_AGAIN;
        }

        sess->flags &= ~NGX_HTTP_V2_PADDED_FLAG;
        sess->padding = *b->pos++;
        sess->rest--;

        if (sess->padding > sess->rest) {
            ngx_log_error(NGX_LOG_ERR, stream->connection.log, 0,
                          "upstream sent http2 frame with too long "
                          "padding: %d in frame %uz", sess->padding,
                          sess->rest);
            return NGX_ERROR;
        }

        stream->unacked += 1 + sess->padding;
        sess->unacked++;

        if (ngx_http_proxy_v2_replenish_window(stream) != NGX_OK) {
            return NGX_ERROR;
        }
    }

    if (sess->rest > sess->padding) {
        if (stream->ctx->length != -1
            && (off_t) (sess->rest - sess->padding)
               > stream->ctx->length - stream->data_parsed)
        {
            ngx_log_error(NGX_LOG_ERR, stream->connection.log, 0,
                          "upstream sent response body larger "
                          "than indicated content length");
            return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
        }

        rc = ngx_http_proxy_v2_read_data(stream, b, sess->rest - sess->padding);
        if (rc != NGX_OK) {
            return rc;
        }

        if (sess->rest > sess->padding) {
            return NGX_OK;
        }
    }

    rc = ngx_http_proxy_v2_skip_frame(sess, b);
    if (rc != NGX_OK) {
        return rc;
    }

    if (stream->end_stream) {
        stream->done = 1;
    }

    return NGX_OK;
}


static ngx_inline size_t
ngx_http_proxy_v2_held(ngx_http_proxy_v2_session_t *sess)
{
    return NGX_HTTP_PROXY_V2_CONN_WINDOW - sess->recv_window - sess->unacked;
}


static ngx_int_t
ngx_http_proxy_v2_replenish_window(ngx_http_proxy_v2_stream_t *stream)
{
    size_t                        n, grow;
    ngx_http_request_t           *r;
    ngx_http_upstream_t          *u;
    ngx_http_proxy_v2_session_t  *sess;

    sess = stream->session;

    if (sess->read_status != NGX_OK) {
        return NGX_OK;
    }

    /* consumed DATA is returned to the connection even if the stream is done */

    if (ngx_http_proxy_v2_refill_window(sess) != NGX_OK) {
        return NGX_ERROR;
    }

    if (stream->end_stream
        || stream->failure != NGX_HTTP_PROXY_V2_FAILURE_NONE)
    {
        return NGX_OK;
    }

    n = stream->unacked;

    if (n < stream->window_target / 2) {
        return NGX_OK;
    }

    stream->unacked = 0;

    if (sess->shared
        && stream->window_target < NGX_HTTP_PROXY_V2_MAX_STREAM_WINDOW
        && stream->data_parsed > (off_t) stream->window_target
        && stream->data_size <= stream->window_target / 2
        && ngx_http_proxy_v2_held(sess) < NGX_HTTP_PROXY_V2_CONN_WINDOW / 2)
    {
        r = stream->connection.data;
        u = r->upstream;

        if (u->pipe->cacheable
            || (u->pipe->out == NULL && u->pipe->busy == NULL
                && !r->connection->write->delayed))
        {
            grow = ngx_min(stream->window_target * 3,
                           NGX_HTTP_PROXY_V2_MAX_STREAM_WINDOW
                           - stream->window_target);
            stream->window_target += grow;
            n += grow;
        }
    }

    if (ngx_http_proxy_v2_send_control_uint32(sess,
                                              NGX_HTTP_V2_WINDOW_UPDATE_FRAME,
                                              stream->id, n)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    stream->recv_window += n;

    ngx_post_event(sess->connection->write, &ngx_posted_events);

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_refill_window(ngx_http_proxy_v2_session_t *sess)
{
    size_t      n, held;
    ngx_uint_t  congested;

    if (sess->shared) {
        /*
         * Stop admitting new streams while slow streams hold most of
         * the connection window, so new requests go to other connections.
         */

        held = ngx_http_proxy_v2_held(sess);
        congested = (held >= NGX_HTTP_PROXY_V2_CONN_WINDOW / 4 * 3);

        if (congested != sess->congested) {
            ngx_log_debug2(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                           "http2 session congested: %ui, held: %uz",
                           congested, held);

            sess->congested = congested;
            ngx_http_proxy_v2_session_update(sess);
        }
    }

    n = sess->unacked;

    if (n == 0 || sess->read_status != NGX_OK) {
        return NGX_OK;
    }

    /* Slow streams may leave less than a full batch available. */
    if (n < sess->recv_window
        && (!sess->shared || n < NGX_HTTP_PROXY_V2_CONN_WINDOW / 16))
    {
        return NGX_OK;
    }

    if (ngx_http_proxy_v2_send_control_uint32(sess,
                                              NGX_HTTP_V2_WINDOW_UPDATE_FRAME,
                                              0, n)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    sess->unacked = 0;
    sess->recv_window += n;

    ngx_post_event(sess->connection->write, &ngx_posted_events);

    return NGX_OK;
}


static ngx_inline void
ngx_http_proxy_v2_notify_frame(ngx_http_proxy_v2_stream_t *stream)
{
    if (stream->session->nattached > 1) {
        ngx_http_proxy_v2_notify_read(stream);
    }
}


static ngx_int_t
ngx_http_proxy_v2_session_process_frame(ngx_http_proxy_v2_session_t *sess,
    ngx_buf_t *b)
{
    ngx_int_t                    rc;
    ngx_uint_t                   new_frame;
    ngx_http_proxy_v2_stream_t  *stream;

    new_frame = !sess->in_frame;

    if (new_frame) {
        rc = ngx_http_proxy_v2_parse_frame(sess, b);
        if (rc != NGX_OK) {
            return rc;
        }

        if (ngx_http_proxy_v2_validate_frame(sess) != NGX_OK) {
            return NGX_ERROR;
        }

        /* Count padding and discarded DATA exactly once. */

        if (sess->type == NGX_HTTP_V2_DATA_FRAME) {
            if (sess->rest > sess->recv_window) {
                ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                              "upstream violated connection flow control, "
                              "received %uz data frame with window %uz",
                              sess->rest, sess->recv_window);
                return NGX_ERROR;
            }

            sess->recv_window -= sess->rest;

            if (ngx_http_proxy_v2_refill_window(sess) != NGX_OK) {
                return NGX_ERROR;
            }
        }
    }

    rc = ngx_http_proxy_v2_process_connection_frame(sess, b);
    if (rc != NGX_DECLINED) {
        return rc;
    }

    switch (sess->type) {

    case NGX_HTTP_V2_HEADERS_FRAME:
    case NGX_HTTP_V2_CONTINUATION_FRAME:
    case NGX_HTTP_V2_DATA_FRAME:
    case NGX_HTTP_V2_RST_STREAM_FRAME:
    case NGX_HTTP_V2_WINDOW_UPDATE_FRAME:

        stream = ngx_http_proxy_v2_find_stream(sess, sess->stream_id);

        if (stream == NULL || stream->rst_sent) {
            return ngx_http_proxy_v2_skip_closed_frame(sess, b, new_frame);
        }

        if (new_frame && sess->shared) {
            stream->received += NGX_HTTP_V2_FRAME_HEADER_SIZE + sess->rest;
        }

        rc = ngx_http_proxy_v2_stream_process_frame(stream, b, new_frame);

        if (rc != NGX_ERROR && rc != NGX_HTTP_PROXY_V2_STREAM_ERROR) {
            /* partial DATA can be readable even on NGX_AGAIN */

            ngx_http_proxy_v2_notify_frame(stream);
            return rc;
        }

        if (sess->type == NGX_HTTP_V2_HEADERS_FRAME
            || sess->type == NGX_HTTP_V2_CONTINUATION_FRAME)
        {
            ngx_log_error(NGX_LOG_ERR, stream->connection.log, 0,
                          "upstream sent invalid %s",
                          stream->headers_parsed ? "trailer" : "header");
        }

        if (rc == NGX_HTTP_PROXY_V2_STREAM_ERROR) {
            return ngx_http_proxy_v2_reset_stream(sess, stream, b, new_frame);
        }

        /* the error is reported to the stream even if it is complete */

        ngx_http_proxy_v2_fail_stream(stream, NGX_HTTP_PROXY_V2_FAILURE_FRAME);

        return NGX_ERROR;

    default:
        /* PRIORITY and unknown frames do not require an attached stream */

        return ngx_http_proxy_v2_skip_frame(sess, b);
    }
}


static ngx_int_t
ngx_http_proxy_v2_process_connection_frame(ngx_http_proxy_v2_session_t *sess,
    ngx_buf_t *b)
{
    u_char                       *p;
    size_t                        window;
    ngx_buf_t                    *out;
    ngx_int_t                     rc;
    ngx_uint_t                    last_id, error;
    ngx_http_proxy_v2_stream_t   *stream;
    ngx_http_proxy_v2_failure_e   failure;

    if (sess->type == NGX_HTTP_V2_GOAWAY_FRAME) {

        p = ngx_http_proxy_v2_control_payload(sess, b);
        if (p == NULL) {
            return NGX_AGAIN;
        }

        last_id = ngx_http_v2_parse_sid(p);
        error = ngx_http_v2_parse_uint32(p + 4);

        ngx_log_debug2(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy goaway: %ui, stream %ui", error, last_id);

        /*
         * Streams above last_stream_id were not processed and can be
         * retried (RFC 9113, Section 6.8), while the others can complete.
         * The session is not reused.  The last stream identifier
         * can only decrease with subsequent GOAWAY frames.
         */

        if (!sess->goaway || last_id < sess->goaway_last_stream_id) {
            sess->goaway_last_stream_id = last_id;
        }

        sess->goaway = 1;

        failure = (error == NGX_HTTP_PROXY_V2_NO_ERROR)
                  ? NGX_HTTP_PROXY_V2_FAILURE_REFUSED
                  : NGX_HTTP_PROXY_V2_FAILURE_UNPROCESSED;

        for (stream = ngx_http_proxy_v2_first_stream(sess);
             stream;
             stream = ngx_http_proxy_v2_next_stream(stream))
        {
            if (stream->id == 0) {
                /* the stream will not be opened */
                ngx_http_proxy_v2_fail_stream(stream, failure);
                ngx_http_proxy_v2_notify_frame(stream);
                continue;
            }

            if (sess->goaway_last_stream_id >= stream->id) {
                continue;
            }

            ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                          "upstream sent goaway with error %ui, "
                          "stream %ui not processed", error, stream->id);

            if (stream->headers_parsed || stream->headers) {
                /* a response was sent on the stream */
                return NGX_ERROR;
            }

            ngx_http_proxy_v2_fail_stream(stream, failure);
            ngx_http_proxy_v2_notify_frame(stream);
        }

        return NGX_OK;
    }

    if (sess->type == NGX_HTTP_V2_WINDOW_UPDATE_FRAME && sess->stream_id == 0) {

        rc = ngx_http_proxy_v2_parse_window_update(sess, b, &window);
        if (rc != NGX_OK) {
            return rc;
        }

        if (window == 0) {
            ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                          "upstream sent zero window update");
            return NGX_ERROR;
        }

        if (window > NGX_HTTP_V2_MAX_WINDOW - sess->send_window) {
            ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                          "upstream sent too large window update");
            return NGX_ERROR;
        }

        sess->send_window += window;

        for (stream = ngx_http_proxy_v2_first_stream(sess);
             stream;
             stream = ngx_http_proxy_v2_next_stream(stream))
        {
            if (stream->in) {
                ngx_post_event(sess->connection->write, &ngx_posted_events);
                break;
            }
        }

        return NGX_OK;
    }

    if (sess->type == NGX_HTTP_V2_SETTINGS_FRAME) {
        return ngx_http_proxy_v2_process_settings(sess, b);
    }

    if (sess->type == NGX_HTTP_V2_PING_FRAME) {
        p = ngx_http_proxy_v2_control_payload(sess, b);
        if (p == NULL) {
            return NGX_AGAIN;
        }

        ngx_log_debug0(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy ping");

        out = ngx_http_proxy_v2_queue_control_frame(sess, 8,
                                                    NGX_HTTP_V2_PING_FRAME,
                                                    NGX_HTTP_V2_ACK_FLAG, 0);
        if (out == NULL) {
            return NGX_ERROR;
        }

        out->last = ngx_cpymem(out->last, p, 8);

        ngx_post_event(sess->connection->write, &ngx_posted_events);

        return NGX_OK;
    }

    if (sess->type == NGX_HTTP_V2_PUSH_PROMISE_FRAME) {
        ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                      "upstream sent unexpected push promise frame");
        return NGX_ERROR;
    }

    return NGX_DECLINED;
}


static ngx_int_t
ngx_http_proxy_v2_process_settings(ngx_http_proxy_v2_session_t *sess,
    ngx_buf_t *b)
{
    u_char                      *p;
    ssize_t                      delta;
    ngx_uint_t                   id, value;
    ngx_http_proxy_v2_stream_t  *stream;

    p = ngx_http_proxy_v2_control_payload(sess, b);
    if (p == NULL) {
        return NGX_AGAIN;
    }

    if (sess->flags & NGX_HTTP_V2_ACK_FLAG) {
        ngx_log_debug0(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy settings ack");

        for (stream = ngx_http_proxy_v2_first_stream(sess);
             stream;
             stream = ngx_http_proxy_v2_next_stream(stream))
        {
            if (stream->in) {
                ngx_post_event(sess->connection->write, &ngx_posted_events);
                break;
            }
        }

        return NGX_OK;
    }

    for ( /* void */ ; p < b->pos; p += 6) {
        id = ngx_http_v2_parse_uint16(p);
        value = ngx_http_v2_parse_uint32(p + 2);

        ngx_log_debug2(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy setting: %ui %ui", id, value);

        switch (id) {

        case 0x02:
            /* SETTINGS_ENABLE_PUSH (RFC 9113, Section 6.5.2) */

            if (value != 0) {
                ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                              "upstream sent settings frame with "
                              "non-zero enable push: %ui", value);
                return NGX_ERROR;
            }

            break;

        case 0x03:
            /* SETTINGS_MAX_CONCURRENT_STREAMS */

            sess->peer_max_streams = value;
            sess->refused = 0;
            break;

        case 0x04:
            /* SETTINGS_INITIAL_WINDOW_SIZE */

            if (value > NGX_HTTP_V2_MAX_WINDOW) {
                ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                              "upstream sent settings frame "
                              "with too large initial window size: %ui",
                              value);
                return NGX_ERROR;
            }

            delta = (ssize_t) value - (ssize_t) sess->init_window;

            /* validate the adjustment before changing any stream */

            if (delta > 0) {
                for (stream = ngx_http_proxy_v2_first_stream(sess);
                     stream;
                     stream = ngx_http_proxy_v2_next_stream(stream))
                {
                    if (stream->send_window
                        > (ssize_t) NGX_HTTP_V2_MAX_WINDOW - delta)
                    {
                        ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                                      "upstream sent settings frame "
                                      "with too large initial window "
                                      "size: %ui", value);
                        return NGX_ERROR;
                    }
                }
            }

            for (stream = ngx_http_proxy_v2_first_stream(sess);
                 stream;
                 stream = ngx_http_proxy_v2_next_stream(stream))
            {
                stream->send_window += delta;
            }

            sess->init_window = value;
            break;

        case 0x05:
            /* SETTINGS_MAX_FRAME_SIZE (RFC 9113, Section 6.5.2) */

            if (value < NGX_HTTP_V2_DEFAULT_FRAME_SIZE
                || value > NGX_HTTP_V2_MAX_FRAME_SIZE)
            {
                ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                              "upstream sent settings frame with invalid "
                              "max frame size: %ui", value);
                return NGX_ERROR;
            }

            break;
        }
    }

    ngx_http_proxy_v2_limit_streams(sess);

    if (ngx_http_proxy_v2_queue_control_frame(sess, 0,
                                              NGX_HTTP_V2_SETTINGS_FRAME,
                                              NGX_HTTP_V2_ACK_FLAG, 0)
        == NULL)
    {
        return NGX_ERROR;
    }

    ngx_post_event(sess->connection->write, &ngx_posted_events);

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_stream_process_frame(ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *b, ngx_uint_t new_frame)
{
    u_char                       *p;
    ngx_connection_t             *c;
    ngx_http_proxy_v2_session_t  *sess;

    c = &stream->connection;
    sess = stream->session;

    if (new_frame) {
        if ((stream->rst_received
             || (stream->done && sess->type != NGX_HTTP_V2_RST_STREAM_FRAME))
            && sess->type != NGX_HTTP_V2_WINDOW_UPDATE_FRAME)
        {
            ngx_log_error(NGX_LOG_ERR, c->log, 0,
                          "upstream sent frame for closed stream %ui",
                          sess->stream_id);
            return ngx_http_proxy_v2_stream_error(stream,
                                               NGX_HTTP_PROXY_V2_STREAM_CLOSED);
        }

        if (sess->type == NGX_HTTP_V2_DATA_FRAME) {
            if (!stream->headers_parsed) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent unexpected http2 frame: %d",
                              sess->type);
                return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
            }

            if (sess->rest > stream->recv_window) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream violated stream flow control, "
                              "received %uz data frame with window %uz",
                              sess->rest, stream->recv_window);
                return ngx_http_proxy_v2_stream_error(stream,
                                             NGX_HTTP_PROXY_V2_FLOW_CTRL_ERROR);
            }

            stream->recv_window -= sess->rest;

            if (sess->flags & NGX_HTTP_V2_END_STREAM_FLAG) {
                stream->end_stream = 1;
            }
        }
    }

    switch (sess->type) {

    case NGX_HTTP_V2_HEADERS_FRAME:
    case NGX_HTTP_V2_CONTINUATION_FRAME:

        return ngx_http_proxy_v2_parse_headers(stream, b, new_frame);

    case NGX_HTTP_V2_WINDOW_UPDATE_FRAME:

        return ngx_http_proxy_v2_stream_process_window_update(sess, stream, b);

    case NGX_HTTP_V2_RST_STREAM_FRAME:

        p = ngx_http_proxy_v2_control_payload(sess, b);
        if (p == NULL) {
            return NGX_AGAIN;
        }

        stream->rst_received_error = ngx_http_v2_parse_uint32(p);

        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy error: %ui", stream->rst_received_error);

        /* close the stream before publishing the reset to the request */

        stream->rst_received = 1;

        if (stream->rst_received_error == NGX_HTTP_PROXY_V2_REFUSED_STREAM
            && !stream->headers_parsed && stream->headers == NULL)
        {
            /* the request was not processed (RFC 9113, Section 8.7) */

            ngx_log_error(NGX_LOG_ERR, c->log, 0,
                          "upstream refused stream %ui", stream->id);

            sess->refused = 1;
            ngx_http_proxy_v2_session_update(sess);

            ngx_http_proxy_v2_fail_stream(stream,
                                          NGX_HTTP_PROXY_V2_FAILURE_REFUSED);
            return NGX_OK;
        }

        /* a reset with NO_ERROR after a complete response is not a failure */

        if (stream->rst_received_error || !stream->done) {
            ngx_http_proxy_v2_fail_stream(stream,
                                          NGX_HTTP_PROXY_V2_FAILURE_RESET);

        } else {
            stream->in = NULL;
            stream->output_discarded = 1;
        }

        return NGX_OK;

    case NGX_HTTP_V2_DATA_FRAME:

        return ngx_http_proxy_v2_parse_data(stream, b);
    }

    return NGX_ERROR;
}


static ngx_int_t
ngx_http_proxy_v2_stream_process_window_update(
    ngx_http_proxy_v2_session_t *sess, ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *b)
{
    size_t     window;
    ngx_int_t  rc;

    rc = ngx_http_proxy_v2_parse_window_update(sess, b, &window);
    if (rc != NGX_OK) {
        return rc;
    }

    if (window == 0) {
        ngx_log_error(NGX_LOG_ERR, stream->connection.log, 0,
                      "upstream sent zero window update");
        return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
    }

    if (stream->send_window > (ssize_t) NGX_HTTP_V2_MAX_WINDOW
                              - (ssize_t) window)
    {
        ngx_log_error(NGX_LOG_ERR, stream->connection.log, 0,
                      "upstream sent too large window update");
        return ngx_http_proxy_v2_stream_error(stream,
                                             NGX_HTTP_PROXY_V2_FLOW_CTRL_ERROR);
    }

    stream->send_window += (ssize_t) window;

    if (stream->in) {
        ngx_post_event(sess->connection->write, &ngx_posted_events);
    }

    return NGX_OK;
}


static void
ngx_http_proxy_v2_fail_stream(ngx_http_proxy_v2_stream_t *stream,
    ngx_http_proxy_v2_failure_e failure)
{
    /* the first failure is the outcome, later ones are its consequences */

    if (stream->failure == NGX_HTTP_PROXY_V2_FAILURE_NONE) {
        stream->failure = failure;
    }
}


static ngx_inline ngx_uint_t
ngx_http_proxy_v2_stream_closed(ngx_http_proxy_v2_stream_t *stream)
{
    return stream->rst_received || stream->rst_sent;
}


static void
ngx_http_proxy_v2_limit_streams(ngx_http_proxy_v2_session_t *sess)
{
    ngx_uint_t                   n;
    ngx_http_proxy_v2_stream_t  *stream;

    n = 0;

    for (stream = ngx_http_proxy_v2_first_stream(sess);
         stream;
         stream = ngx_http_proxy_v2_next_stream(stream))
    {
        if (stream->id && !stream->rst_received
            && !(stream->done && stream->output_closed && stream->queued == 0))
        {
            n++;
        }
    }

    /*
     * Existing streams can finish after the peer lowers its limit.
     * Requests admitted but not opened must still obey the new value;
     * excess requests are unprocessed and can be retried by upstream.
     */

    for (stream = ngx_http_proxy_v2_first_stream(sess);
         stream;
         stream = ngx_http_proxy_v2_next_stream(stream))
    {
        if (stream->id || stream->failure != NGX_HTTP_PROXY_V2_FAILURE_NONE) {
            continue;
        }

        if (n < sess->peer_max_streams) {
            n++;
            continue;
        }

        ngx_http_proxy_v2_fail_stream(stream,
                                      NGX_HTTP_PROXY_V2_FAILURE_REFUSED);
        ngx_http_proxy_v2_notify_frame(stream);
    }

    ngx_http_proxy_v2_session_update(sess);
}


static ngx_inline ngx_uint_t
ngx_http_proxy_v2_session_error(ngx_http_proxy_v2_session_t *sess)
{
    /* pending output can still be written after EOF */

    return sess->read_status != NGX_OK && sess->read_status != NGX_DONE;
}


static void
ngx_http_proxy_v2_fail_session(ngx_http_proxy_v2_session_t *sess,
    ngx_int_t status)
{
    ngx_http_proxy_v2_stream_t   *stream;
    ngx_http_proxy_v2_failure_e   failure;

    /*
     * The session stops reading: NGX_DONE is EOF, which can be followed
     * by an error, NGX_HTTP_UPSTREAM_INVALID_HEADER is a protocol error,
     * NGX_ERROR is an error of the transport, which is not used anymore.
     * Each stream not complete yet fails at once.
     */

    if (status == NGX_ERROR) {
        sess->connection->error = 1;
    }

    if (ngx_http_proxy_v2_session_error(sess) || sess->read_status == status) {
        return;
    }

    sess->read_status = status;

    for (stream = ngx_http_proxy_v2_first_stream(sess);
         stream;
         stream = ngx_http_proxy_v2_next_stream(stream))
    {
        if (stream->failure != NGX_HTTP_PROXY_V2_FAILURE_NONE
            || stream->done)
        {
            continue;
        }

        if (stream->id == 0) {
            failure = NGX_HTTP_PROXY_V2_FAILURE_UNPROCESSED;

        } else if (status == NGX_DONE) {
            failure = NGX_HTTP_PROXY_V2_FAILURE_EOF;

        } else if (status == NGX_HTTP_UPSTREAM_INVALID_HEADER) {
            failure = NGX_HTTP_PROXY_V2_FAILURE_PROTOCOL;

        } else {
            failure = NGX_HTTP_PROXY_V2_FAILURE_TRANSPORT;
        }

        stream->failure = failure;

        if (sess->shared && status != NGX_DONE) {
            ngx_log_error(NGX_LOG_ERR, stream->connection.log, 0,
                          "upstream http2 connection failed");
        }
    }

    ngx_http_proxy_v2_session_notify_read(sess);
}


static ngx_int_t
ngx_http_proxy_v2_stream_error(ngx_http_proxy_v2_stream_t *stream,
    ngx_uint_t code)
{
    stream->rst_sent_error = code;

    return NGX_HTTP_PROXY_V2_STREAM_ERROR;
}


static ngx_int_t
ngx_http_proxy_v2_reset_stream(ngx_http_proxy_v2_session_t *sess,
    ngx_http_proxy_v2_stream_t *stream, ngx_buf_t *b, ngx_uint_t new_frame)
{
    /*
     * A stream error resets the stream alone: the session goes on, and
     * the rest of the frame, as well as frames received for the stream
     * after the reset is sent, are ignored as for a closed stream.  Header
     * blocks need not be decoded, as the header table size is zero.
     */

    ngx_http_proxy_v2_fail_stream(stream, NGX_HTTP_PROXY_V2_FAILURE_STREAM);
    stream->in = NULL;

    if (sess->type == NGX_HTTP_V2_RST_STREAM_FRAME) {
        /* a reset is not answered with a reset (RFC 9113, Section 5.4.2) */

        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy stream %ui reset not answered",
                       stream->id);

    } else {
        ngx_log_debug2(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy reset stream %ui with error %ui",
                       stream->id, stream->rst_sent_error);

        if (ngx_http_proxy_v2_send_control_uint32(sess,
                                                  NGX_HTTP_V2_RST_STREAM_FRAME,
                                                  stream->id,
                                                  stream->rst_sent_error)
            != NGX_OK)
        {
            return NGX_ERROR;
        }

        stream->rst_sent = 1;

        ngx_post_event(sess->connection->write, &ngx_posted_events);
    }

    ngx_http_proxy_v2_notify_read(stream);

    if ((sess->type == NGX_HTTP_V2_HEADERS_FRAME
         || sess->type == NGX_HTTP_V2_CONTINUATION_FRAME)
        && (sess->flags & NGX_HTTP_V2_END_HEADERS_FLAG))
    {
        sess->continuation_sid = 0;
    }

    if (!sess->in_frame) {
        /* the frame was processed in full */
        return NGX_OK;
    }

    return ngx_http_proxy_v2_skip_closed_frame(sess, b, new_frame);
}


static ngx_int_t
ngx_http_proxy_v2_skip_closed_frame(ngx_http_proxy_v2_session_t *sess,
    ngx_buf_t *b, ngx_uint_t new_frame)
{
    if (sess->stream_id % 2 == 0 || sess->stream_id > sess->last_stream_id) {
        ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                      "upstream sent frame for unknown stream %ui",
                      sess->stream_id);
        return NGX_ERROR;
    }

    /*
     * Frames for a stream already closed on our side, such as a cancelled
     * one, are ignored (RFC 9113, Section 5.1).  Header blocks need not be
     * decoded, as the header table size is zero, while DATA payload still
     * counts against the connection window.
     */

    if (new_frame) {
        ngx_log_debug2(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy frame %d for closed stream %ui",
                       sess->type, sess->stream_id);
    }

    /*
     * The skipped header block ends with the frame, which can be partially
     * received already, e.g., for a stream released while receiving it.
     */

    if ((sess->type == NGX_HTTP_V2_HEADERS_FRAME
         || sess->type == NGX_HTTP_V2_CONTINUATION_FRAME)
        && (sess->flags & NGX_HTTP_V2_END_HEADERS_FLAG))
    {
        sess->continuation_sid = 0;
    }

    /* Ignored DATA can be drained without decoding the pad length. */
    sess->flags &= ~NGX_HTTP_V2_PADDED_FLAG;

    return ngx_http_proxy_v2_skip_frame(sess, b);
}


static ngx_int_t
ngx_http_proxy_v2_skip_frame(ngx_http_proxy_v2_session_t *sess, ngx_buf_t *b)
{
    size_t  n;

    n = ngx_min((size_t) (b->last - b->pos), sess->rest);

    if (sess->type == NGX_HTTP_V2_DATA_FRAME && n) {
        sess->unacked += n;

        if (ngx_http_proxy_v2_refill_window(sess) != NGX_OK) {
            return NGX_ERROR;
        }
    }

    if (n < sess->rest) {
        sess->rest -= n;
        b->pos = b->last;
        return NGX_AGAIN;
    }

    b->pos += n;
    sess->rest = 0;
    sess->in_frame = 0;

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_parse_frame(ngx_http_proxy_v2_session_t *sess, ngx_buf_t *b)
{
    uint32_t  head;

    if (b->last - b->pos < NGX_HTTP_V2_FRAME_HEADER_SIZE) {
        return NGX_AGAIN;
    }

    head = ngx_http_v2_parse_uint32(b->pos);

    sess->rest = ngx_http_v2_parse_length(head);
    sess->type = ngx_http_v2_parse_type(head);
    sess->flags = b->pos[4];
    sess->stream_id = ngx_http_v2_parse_sid(b->pos + 5);

    ngx_log_debug4(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                   "http proxy frame: %d, len: %uz, f:%d, i:%ui",
                   sess->type, sess->rest, sess->flags, sess->stream_id);

    b->pos += NGX_HTTP_V2_FRAME_HEADER_SIZE;
    sess->in_frame = 1;
    sess->padding = 0;

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_validate_frame(ngx_http_proxy_v2_session_t *sess)
{
    size_t  min;

    /* validate the complete frame header before consuming its payload */

    if (sess->rest > NGX_HTTP_V2_DEFAULT_FRAME_SIZE) {
        ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                      "upstream sent too large http2 frame: %uz", sess->rest);
        return NGX_ERROR;
    }

    /* a header block cannot be interleaved with any other frames */

    if (sess->continuation_sid) {
        if (sess->type != NGX_HTTP_V2_CONTINUATION_FRAME
            || sess->stream_id != sess->continuation_sid)
        {
            ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                          "upstream sent unexpected http2 frame: %d "
                          "for stream %ui while expecting continuation "
                          "for stream %ui", sess->type, sess->stream_id,
                          sess->continuation_sid);
            return NGX_ERROR;
        }

    } else if (sess->type == NGX_HTTP_V2_CONTINUATION_FRAME) {
        ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                      "upstream sent unexpected http2 frame: %d", sess->type);
        return NGX_ERROR;
    }

    switch (sess->type) {

    case NGX_HTTP_V2_DATA_FRAME:
    case NGX_HTTP_V2_HEADERS_FRAME:
    case NGX_HTTP_V2_PRIORITY_FRAME:
    case NGX_HTTP_V2_RST_STREAM_FRAME:
    case NGX_HTTP_V2_PUSH_PROMISE_FRAME:
    case NGX_HTTP_V2_CONTINUATION_FRAME:

        if (sess->stream_id == 0) {
            ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                          "upstream sent http2 frame: %d with zero stream id",
                          sess->type);
            return NGX_ERROR;
        }

        break;

    case NGX_HTTP_V2_SETTINGS_FRAME:
    case NGX_HTTP_V2_PING_FRAME:
    case NGX_HTTP_V2_GOAWAY_FRAME:

        if (sess->stream_id) {
            ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                          "upstream sent http2 frame: %d "
                          "with non-zero stream id: %ui",
                          sess->type, sess->stream_id);
            return NGX_ERROR;
        }

        break;
    }

    switch (sess->type) {

    case NGX_HTTP_V2_DATA_FRAME:

        if ((sess->flags & NGX_HTTP_V2_PADDED_FLAG) && sess->rest == 0) {
            goto invalid_length;
        }

        break;

    case NGX_HTTP_V2_HEADERS_FRAME:

        min = (sess->flags & NGX_HTTP_V2_PADDED_FLAG ? 1 : 0)
              + (sess->flags & NGX_HTTP_V2_PRIORITY_FLAG ? 5 : 0);

        if (sess->rest < min) {
            goto invalid_length;
        }

        sess->header_prefix = (u_char) min;
        break;

    case NGX_HTTP_V2_PRIORITY_FRAME:

        if (sess->rest != 5) {
            goto invalid_length;
        }

        break;

    case NGX_HTTP_V2_RST_STREAM_FRAME:
    case NGX_HTTP_V2_WINDOW_UPDATE_FRAME:

        if (sess->rest != 4) {
            goto invalid_length;
        }

        break;

    case NGX_HTTP_V2_SETTINGS_FRAME:

        if (sess->rest % 6 != 0
            || ((sess->flags & NGX_HTTP_V2_ACK_FLAG) && sess->rest != 0))
        {
            goto invalid_length;
        }

        break;

    case NGX_HTTP_V2_PING_FRAME:

        if (sess->rest != 8) {
            goto invalid_length;
        }

        if (sess->flags & NGX_HTTP_V2_ACK_FLAG) {
            ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                          "upstream sent ping frame with ack flag");
            return NGX_ERROR;
        }

        break;

    case NGX_HTTP_V2_GOAWAY_FRAME:

        if (sess->rest < 8) {
            goto invalid_length;
        }

        break;
    }

    if (sess->type == NGX_HTTP_V2_HEADERS_FRAME) {
        sess->continuation_sid = sess->stream_id;
    }

    return NGX_OK;

invalid_length:

    ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                  "upstream sent http2 frame: %d with invalid length: %uz",
                  sess->type, sess->rest);

    return NGX_ERROR;
}


static ngx_int_t
ngx_http_proxy_v2_parse_header(ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *b)
{
    size_t                        n;
    ngx_int_t                     rc;
    ngx_http_proxy_v2_session_t  *sess;

    sess = stream->session;

    if (sess->type == NGX_HTTP_V2_HEADERS_FRAME && sess->header_prefix) {
        if (sess->flags & NGX_HTTP_V2_PADDED_FLAG) {
            if (b->pos == b->last) {
                return NGX_AGAIN;
            }

            sess->flags &= ~NGX_HTTP_V2_PADDED_FLAG;
            sess->padding = *b->pos++;
            sess->rest--;
            sess->header_prefix--;
        }

        /* Skip the optional priority fields, possibly across reads. */

        n = ngx_min((size_t) (b->last - b->pos), sess->header_prefix);
        b->pos += n;
        sess->rest -= n;
        sess->header_prefix -= n;

        if (sess->header_prefix) {
            return NGX_AGAIN;
        }

        if (sess->padding > sess->rest) {
            ngx_log_error(NGX_LOG_ERR, stream->connection.log, 0,
                          "upstream sent http2 frame with too long "
                          "padding: %d in frame %uz",
                          sess->padding, sess->rest);
            return NGX_ERROR;
        }
    }

    if (sess->rest > sess->padding) {
        rc = ngx_http_proxy_v2_parse_fragment(stream, b);
        if (rc != NGX_DONE) {
            return rc;
        }
    }

    rc = ngx_http_proxy_v2_skip_frame(sess, b);
    if (rc != NGX_OK) {
        return rc;
    }

    if (!(sess->flags & NGX_HTTP_V2_END_HEADERS_FLAG)) {
        return NGX_AGAIN;
    }

    if (stream->fragment_state) {
        ngx_log_error(NGX_LOG_ERR, stream->connection.log, 0,
                      "upstream sent truncated http2 header");
        return NGX_ERROR;
    }

    sess->continuation_sid = 0;

    return NGX_HTTP_PARSE_HEADER_DONE;
}


static ngx_int_t
ngx_http_proxy_v2_parse_fragment(ngx_http_proxy_v2_stream_t *stream,
    ngx_buf_t *b)
{
    u_char                        ch, *p, *last;
    size_t                        len, size;
    ngx_uint_t                    index, size_update;
    ngx_connection_t             *c;
    ngx_http_proxy_v2_session_t  *sess;
    enum {
        sw_start = 0,
        sw_index,
        sw_name_length,
        sw_name_length_2,
        sw_name_length_3,
        sw_name_length_4,
        sw_name,
        sw_name_bytes,
        sw_value_length,
        sw_value_length_2,
        sw_value_length_3,
        sw_value_length_4,
        sw_value,
        sw_value_bytes
    } state;

    c = &stream->connection;
    sess = stream->session;

    /* header block fragment */

    if (b->last - b->pos < (ssize_t) sess->rest - sess->padding) {
        last = b->last;

    } else {
        last = b->pos + sess->rest - sess->padding;
    }

    state = stream->fragment_state;

    for (p = b->pos; p < last; p++) {
        ch = *p;

        switch (state) {

        case sw_start:
            stream->index = 0;

            if ((ch & 0xe0) != 0x20) {
                stream->field_seen = 1;
            }

            if ((ch & 0x80) == 0x80) {
                /*
                 * indexed header:
                 *
                 *   0   1   2   3   4   5   6   7
                 * +---+---+---+---+---+---+---+---+
                 * | 1 |        Index (7+)         |
                 * +---+---------------------------+
                 */

                index = ch & ~0x80;

                if (index == 0 || index > 61) {
                    ngx_log_error(NGX_LOG_ERR, c->log, 0,
                                  "upstream sent invalid http2 "
                                  "table index: %ui", index);
                    return NGX_ERROR;
                }

                ngx_log_debug1(NGX_LOG_DEBUG_HTTP, c->log, 0,
                               "http proxy indexed header: %ui", index);

                stream->index = index;
                stream->literal = 0;

                goto done;

            } else if ((ch & 0xc0) == 0x40) {
                /*
                 * literal header with incremental indexing:
                 *
                 *   0   1   2   3   4   5   6   7
                 * +---+---+---+---+---+---+---+---+
                 * | 0 | 1 |      Index (6+)       |
                 * +---+---+-----------------------+
                 * | H |     Value Length (7+)     |
                 * +---+---------------------------+
                 * | Value String (Length octets)  |
                 * +-------------------------------+
                 *
                 *   0   1   2   3   4   5   6   7
                 * +---+---+---+---+---+---+---+---+
                 * | 0 | 1 |           0           |
                 * +---+---+-----------------------+
                 * | H |     Name Length (7+)      |
                 * +---+---------------------------+
                 * |  Name String (Length octets)  |
                 * +---+---------------------------+
                 * | H |     Value Length (7+)     |
                 * +---+---------------------------+
                 * | Value String (Length octets)  |
                 * +-------------------------------+
                 */

                index = ch & ~0xc0;

                if (index > 61) {
                    ngx_log_error(NGX_LOG_ERR, c->log, 0,
                                  "upstream sent invalid http2 "
                                  "table index: %ui", index);
                    return NGX_ERROR;
                }

                ngx_log_debug1(NGX_LOG_DEBUG_HTTP, c->log, 0,
                               "http proxy literal header: %ui", index);

                if (index == 0) {
                    state = sw_name_length;
                    break;
                }

                stream->index = index;
                stream->literal = 1;

                state = sw_value_length;
                break;

            } else if ((ch & 0xe0) == 0x20) {
                /*
                 * dynamic table size update:
                 *
                 *   0   1   2   3   4   5   6   7
                 * +---+---+---+---+---+---+---+---+
                 * | 0 | 0 | 1 |   Max size (5+)   |
                 * +---+---------------------------+
                 */

                size_update = ch & ~0xe0;

                if (size_update > 0
                    || stream->field_seen
                    || ++stream->size_updates > 2)
                {
                    ngx_log_error(NGX_LOG_ERR, c->log, 0,
                                  "upstream sent invalid http2 "
                                  "dynamic table size update: %ui",
                                  size_update);
                    return NGX_ERROR;
                }

                ngx_log_debug1(NGX_LOG_DEBUG_HTTP, c->log, 0,
                               "http proxy table size update: %ui",
                               size_update);

                break;

            } else if ((ch & 0xf0) == 0x10) {
                /*
                 *  literal header field never indexed:
                 *
                 *   0   1   2   3   4   5   6   7
                 * +---+---+---+---+---+---+---+---+
                 * | 0 | 0 | 0 | 1 |  Index (4+)   |
                 * +---+---+-----------------------+
                 * | H |     Value Length (7+)     |
                 * +---+---------------------------+
                 * | Value String (Length octets)  |
                 * +-------------------------------+
                 *
                 *   0   1   2   3   4   5   6   7
                 * +---+---+---+---+---+---+---+---+
                 * | 0 | 0 | 0 | 1 |       0       |
                 * +---+---+-----------------------+
                 * | H |     Name Length (7+)      |
                 * +---+---------------------------+
                 * |  Name String (Length octets)  |
                 * +---+---------------------------+
                 * | H |     Value Length (7+)     |
                 * +---+---------------------------+
                 * | Value String (Length octets)  |
                 * +-------------------------------+
                 */

                index = ch & ~0xf0;

                if (index == 0x0f) {
                    stream->index = index;
                    stream->literal = 1;
                    state = sw_index;
                    break;
                }

                if (index == 0) {
                    state = sw_name_length;
                    break;
                }

                ngx_log_debug1(NGX_LOG_DEBUG_HTTP, c->log, 0,
                               "http proxy literal header never indexed: %ui",
                               index);

                stream->index = index;
                stream->literal = 1;

                state = sw_value_length;
                break;

            } else if ((ch & 0xf0) == 0x00) {
                /*
                 * literal header field without indexing:
                 *
                 *   0   1   2   3   4   5   6   7
                 * +---+---+---+---+---+---+---+---+
                 * | 0 | 0 | 0 | 0 |  Index (4+)   |
                 * +---+---+-----------------------+
                 * | H |     Value Length (7+)     |
                 * +---+---------------------------+
                 * | Value String (Length octets)  |
                 * +-------------------------------+
                 *
                 *   0   1   2   3   4   5   6   7
                 * +---+---+---+---+---+---+---+---+
                 * | 0 | 0 | 0 | 0 |       0       |
                 * +---+---+-----------------------+
                 * | H |     Name Length (7+)      |
                 * +---+---------------------------+
                 * |  Name String (Length octets)  |
                 * +---+---------------------------+
                 * | H |     Value Length (7+)     |
                 * +---+---------------------------+
                 * | Value String (Length octets)  |
                 * +-------------------------------+
                 */

                index = ch & ~0xf0;

                if (index == 0x0f) {
                    stream->index = index;
                    stream->literal = 1;
                    state = sw_index;
                    break;
                }

                if (index == 0) {
                    state = sw_name_length;
                    break;
                }

                ngx_log_debug1(NGX_LOG_DEBUG_HTTP, c->log, 0,
                             "http proxy literal header without indexing: %ui",
                               index);

                stream->index = index;
                stream->literal = 1;

                state = sw_value_length;
                break;
            }

            /* not reached */

            return NGX_ERROR;

        case sw_index:
            stream->index = stream->index + (ch & ~0x80);

            if (ch & 0x80) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent http2 table index "
                              "with continuation flag");
                return NGX_ERROR;
            }

            if (stream->index > 61) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent invalid http2 "
                              "table index: %ui", stream->index);
                return NGX_ERROR;
            }

            ngx_log_debug1(NGX_LOG_DEBUG_HTTP, c->log, 0,
                           "http proxy header index: %ui", stream->index);

            state = sw_value_length;
            break;

        case sw_name_length:
            stream->field_huffman = ch & 0x80 ? 1 : 0;
            stream->field_length = ch & ~0x80;

            if (stream->field_length == 0x7f) {
                state = sw_name_length_2;
                break;
            }

            if (stream->field_length == 0) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent zero http2 "
                              "header name length");
                return NGX_ERROR;
            }

            state = sw_name;
            break;

        case sw_name_length_2:
            stream->field_length += ch & ~0x80;

            if (ch & 0x80) {
                state = sw_name_length_3;
                break;
            }

            state = sw_name;
            break;

        case sw_name_length_3:
            stream->field_length += (ch & ~0x80) << 7;

            if (ch & 0x80) {
                state = sw_name_length_4;
                break;
            }

            state = sw_name;
            break;

        case sw_name_length_4:
            stream->field_length += (ch & ~0x80) << 14;

            if (ch & 0x80) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent too large http2 "
                              "header name length");
                return NGX_ERROR;
            }

            state = sw_name;
            break;

        case sw_name:
            stream->name.len = stream->field_huffman
                               ? stream->field_length * 8 / 5
                               : stream->field_length;

            if (stream->name.len > stream->header_limit) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent too large http2 "
                              "header name length: %uz",
                              stream->name.len);
                return ngx_http_proxy_v2_stream_error(stream,
                                                      NGX_HTTP_PROXY_V2_CANCEL);
            }

            stream->name.data = ngx_pnalloc(c->pool, stream->name.len + 1);
            if (stream->name.data == NULL) {
                return NGX_ERROR;
            }

            stream->field_end = stream->name.data;
            stream->field_rest = stream->field_length;
            stream->field_state = 0;

            state = sw_name_bytes;

            /* fall through */

        case sw_name_bytes:

            ngx_log_debug4(NGX_LOG_DEBUG_HTTP, c->log, 0,
                           "http proxy name: len:%uz h:%d last:%uz, rest:%uz",
                           stream->field_length,
                           stream->field_huffman,
                           last - p,
                           sess->rest - (p - b->pos));

            size = ngx_min(last - p, (ssize_t) stream->field_rest);
            stream->field_rest -= size;

            if (stream->field_huffman) {
                if (ngx_http_huff_decode(&stream->field_state, p, size,
                                         &stream->field_end,
                                         stream->field_rest == 0,
                                         c->log)
                    != NGX_OK)
                {
                    ngx_log_error(NGX_LOG_ERR, c->log, 0,
                                  "upstream sent invalid encoded header");
                    return NGX_ERROR;
                }

                stream->name.len = stream->field_end - stream->name.data;
                stream->name.data[stream->name.len] = '\0';

            } else {
                stream->field_end = ngx_cpymem(stream->field_end, p, size);
                stream->name.data[stream->name.len] = '\0';
            }

            p += size - 1;

            if (stream->field_rest == 0) {
                state = sw_value_length;
            }

            break;

        case sw_value_length:
            stream->field_huffman = ch & 0x80 ? 1 : 0;
            stream->field_length = ch & ~0x80;

            if (stream->field_length == 0x7f) {
                state = sw_value_length_2;
                break;
            }

            if (stream->field_length == 0) {
                ngx_str_set(&stream->value, "");
                goto done;
            }

            state = sw_value;
            break;

        case sw_value_length_2:
            stream->field_length += ch & ~0x80;

            if (ch & 0x80) {
                state = sw_value_length_3;
                break;
            }

            state = sw_value;
            break;

        case sw_value_length_3:
            stream->field_length += (ch & ~0x80) << 7;

            if (ch & 0x80) {
                state = sw_value_length_4;
                break;
            }

            state = sw_value;
            break;

        case sw_value_length_4:
            stream->field_length += (ch & ~0x80) << 14;

            if (ch & 0x80) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent too large http2 "
                              "header value length");
                return NGX_ERROR;
            }

            state = sw_value;
            break;

        case sw_value:
            stream->value.len = stream->field_huffman
                                ? stream->field_length * 8 / 5
                                : stream->field_length;

            if (stream->value.len > stream->header_limit) {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent too large http2 "
                              "header value length: %uz",
                              stream->value.len);
                return ngx_http_proxy_v2_stream_error(stream,
                                                      NGX_HTTP_PROXY_V2_CANCEL);
            }

            stream->value.data = ngx_pnalloc(c->pool, stream->value.len + 1);
            if (stream->value.data == NULL) {
                return NGX_ERROR;
            }

            stream->field_end = stream->value.data;
            stream->field_rest = stream->field_length;
            stream->field_state = 0;

            state = sw_value_bytes;

            /* fall through */

        case sw_value_bytes:

            ngx_log_debug4(NGX_LOG_DEBUG_HTTP, c->log, 0,
                           "http proxy value: len:%uz h:%d last:%uz, rest:%uz",
                           stream->field_length,
                           stream->field_huffman,
                           last - p,
                           sess->rest - (p - b->pos));

            size = ngx_min(last - p, (ssize_t) stream->field_rest);
            stream->field_rest -= size;

            if (stream->field_huffman) {
                if (ngx_http_huff_decode(&stream->field_state, p, size,
                                         &stream->field_end,
                                         stream->field_rest == 0,
                                         c->log)
                    != NGX_OK)
                {
                    ngx_log_error(NGX_LOG_ERR, c->log, 0,
                                  "upstream sent invalid encoded header");
                    return NGX_ERROR;
                }

                stream->value.len = stream->field_end - stream->value.data;
                stream->value.data[stream->value.len] = '\0';

            } else {
                stream->field_end = ngx_cpymem(stream->field_end, p, size);
                stream->value.data[stream->value.len] = '\0';
            }

            p += size - 1;

            if (stream->field_rest == 0) {
                goto done;
            }

            break;
        }

        continue;

    done:

        p++;
        sess->rest -= p - b->pos;
        stream->fragment_state = sw_start;
        b->pos = p;

        if (stream->index) {
            stream->name = *ngx_http_v2_get_static_name(stream->index);
        }

        if (stream->index && !stream->literal) {
            stream->value = *ngx_http_v2_get_static_value(stream->index);
        }

        if (!stream->index) {
            if (ngx_http_proxy_v2_validate_header_name(&stream->name)
                != NGX_OK)
            {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent invalid header: \"%V: %V\"",
                              &stream->name, &stream->value);
                return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
            }
        }

        if (!stream->index || stream->literal) {
            if (ngx_http_proxy_v2_validate_header_value(&stream->value)
                != NGX_OK)
            {
                ngx_log_error(NGX_LOG_ERR, c->log, 0,
                              "upstream sent invalid header: \"%V: %V\"",
                              &stream->name, &stream->value);
                return ngx_http_proxy_v2_stream_error(stream,
                                              NGX_HTTP_PROXY_V2_PROTOCOL_ERROR);
            }
        }

        len = stream->name.len + stream->value.len;

        if (len > stream->header_limit) {
            ngx_log_error(NGX_LOG_ERR, c->log, 0,
                          "upstream sent too large http2 header");
            return ngx_http_proxy_v2_stream_error(stream,
                                                  NGX_HTTP_PROXY_V2_CANCEL);
        }

        stream->header_limit -= len;

        return NGX_OK;
    }

    sess->rest -= p - b->pos;
    stream->fragment_state = state;
    b->pos = p;

    if (sess->rest > sess->padding) {
        return NGX_AGAIN;
    }

    return NGX_DONE;
}


static ngx_int_t
ngx_http_proxy_v2_validate_header_name(ngx_str_t *s)
{
    u_char      ch;
    ngx_uint_t  i;

    for (i = 0; i < s->len; i++) {
        ch = s->data[i];

        if (ch == ':' && i > 0) {
            return NGX_ERROR;
        }

        if (ch >= 'A' && ch <= 'Z') {
            return NGX_ERROR;
        }

        if (ch <= 0x20 || ch == 0x7f) {
            return NGX_ERROR;
        }
    }

    return NGX_OK;
}


static ngx_int_t
ngx_http_proxy_v2_validate_header_value(ngx_str_t *s)
{
    u_char      ch;
    ngx_uint_t  i;

    for (i = 0; i < s->len; i++) {
        ch = s->data[i];

        if (ch == '\0' || ch == CR || ch == LF) {
            return NGX_ERROR;
        }
    }

    return NGX_OK;
}


static ngx_inline u_char *
ngx_http_proxy_v2_control_payload(ngx_http_proxy_v2_session_t *sess,
    ngx_buf_t *b)
{
    u_char  *p;

    if ((size_t) (b->last - b->pos) < sess->rest) {
        return NULL;
    }

    p = b->pos;
    b->pos += sess->rest;
    sess->rest = 0;
    sess->in_frame = 0;

    return p;
}


static ngx_int_t
ngx_http_proxy_v2_parse_window_update(ngx_http_proxy_v2_session_t *sess,
    ngx_buf_t *b, size_t *window)
{
    u_char  *p;

    p = ngx_http_proxy_v2_control_payload(sess, b);
    if (p == NULL) {
        return NGX_AGAIN;
    }

    *window = ngx_http_v2_parse_window(p);

    ngx_log_debug1(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                   "http proxy window update: %uz", *window);

    return NGX_OK;
}


static ngx_inline u_char *
ngx_http_proxy_v2_write_header(u_char *p, size_t len, u_char type,
    u_char flags, ngx_uint_t id)
{
    p = ngx_http_v2_write_uint32(p, (len << 8) | type);
    *p++ = flags;
    return ngx_http_v2_write_sid(p, id);
}


static ngx_buf_t *
ngx_http_proxy_v2_queue_control_frame(ngx_http_proxy_v2_session_t *sess,
    size_t len, u_char type, u_char flags, ngx_uint_t id)
{
    ngx_chain_t  *cl;

    cl = ngx_http_proxy_v2_get_control_buf(sess);
    if (cl == NULL) {
        return NULL;
    }

    cl->buf->last = ngx_http_proxy_v2_write_header(cl->buf->last, len, type,
                                                   flags, id);

    *sess->last_out = cl;
    sess->last_out = &cl->next;

    return cl->buf;
}


static ngx_int_t
ngx_http_proxy_v2_send_control_uint32(ngx_http_proxy_v2_session_t *sess,
    u_char type, ngx_uint_t id, ngx_uint_t value)
{
    ngx_buf_t  *b;

    ngx_log_debug3(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                   "http proxy send control frame: %d, stream %ui, %ui",
                   type, id, value);

    b = ngx_http_proxy_v2_queue_control_frame(sess, 4, type,
                                              NGX_HTTP_V2_NO_FLAG, id);
    if (b == NULL) {
        return NGX_ERROR;
    }

    b->last = ngx_http_v2_write_uint32(b->last, value);

    return NGX_OK;
}


static ngx_chain_t *
ngx_http_proxy_v2_get_buf(ngx_http_proxy_v2_stream_t *stream)
{
    u_char       *start;
    ngx_buf_t    *b;
    ngx_chain_t  *cl;

    cl = ngx_chain_get_free_buf(stream->connection.pool, &stream->free);
    if (cl == NULL) {
        return NULL;
    }

    b = cl->buf;
    start = b->start;

    if (start == NULL) {
        start = ngx_palloc(stream->connection.pool,
                           NGX_HTTP_V2_FRAME_HEADER_SIZE);
        if (start == NULL) {
            return NULL;
        }
    }

    ngx_memzero(b, sizeof(ngx_buf_t));

    b->start = start;
    b->pos = start;
    b->last = start;
    b->end = start + NGX_HTTP_V2_FRAME_HEADER_SIZE;

    b->tag = (ngx_buf_tag_t) &ngx_http_proxy_v2_body_output_filter;
    b->temporary = 1;
    b->flush = 1;

    return cl;
}


static ngx_chain_t *
ngx_http_proxy_v2_get_control_buf(ngx_http_proxy_v2_session_t *sess)
{
    u_char       *start;
    ngx_buf_t    *b;
    ngx_chain_t  *cl;

    if (sess->free == NULL
        && sess->allocated >= NGX_HTTP_PROXY_V2_MAX_CONTROL_BUFS)
    {
        ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                      "upstream sent too many queued http2 control frames");
        return NULL;
    }

    cl = ngx_chain_get_free_buf(sess->connection->pool, &sess->free);
    if (cl == NULL) {
        return NULL;
    }

    b = cl->buf;
    start = b->start;

    if (start == NULL) {

        /* the largest control payload is the eight-byte PING data */

        start = ngx_palloc(sess->connection->pool,
                           NGX_HTTP_V2_FRAME_HEADER_SIZE + 8);
        if (start == NULL) {
            return NULL;
        }

        sess->allocated++;
    }

    ngx_memzero(b, sizeof(ngx_buf_t));

    b->start = start;
    b->pos = start;
    b->last = start;
    b->end = start + NGX_HTTP_V2_FRAME_HEADER_SIZE + 8;

    b->tag = (ngx_buf_tag_t) &ngx_http_proxy_v2_module;
    b->temporary = 1;
    b->flush = 1;

    return cl;
}


static ngx_inline ngx_http_proxy_v2_stream_t *
ngx_http_proxy_v2_get_stream(ngx_connection_t *c)
{
    return (ngx_http_proxy_v2_stream_t *)
           ((u_char *) c - offsetof(ngx_http_proxy_v2_stream_t, connection));
}


static ngx_http_proxy_v2_ctx_t *
ngx_http_proxy_v2_get_ctx(ngx_http_request_t *r)
{
    ngx_http_proxy_v2_ctx_t  *ctx;

    ctx = ngx_http_get_module_ctx(r, ngx_http_proxy_v2_module);

    if (ctx == NULL || ctx->stream == NULL || ctx->stream->session == NULL) {
        return NULL;
    }

    return ctx;
}


static ngx_int_t
ngx_http_proxy_v2_init_connection(ngx_http_request_t *r, ngx_http_upstream_t *u)
{
    size_t                        size;
    ngx_http_proxy_v2_ctx_t      *ctx;
    ngx_http_core_loc_conf_t     *clcf;
    ngx_http_proxy_v2_stream_t   *stream;
    ngx_http_proxy_v2_session_t  *sess;

    ctx = ngx_http_get_module_ctx(r, ngx_http_proxy_v2_module);

    if (ctx == NULL) {
        return NGX_ERROR;
    }

    sess = ngx_http_proxy_v2_get_session(r, u);
    if (sess == NULL) {
        return NGX_ERROR;
    }

    stream = ngx_pcalloc(r->pool, sizeof(ngx_http_proxy_v2_stream_t));
    if (stream == NULL) {
        return NGX_ERROR;
    }

    stream->ctx = ctx;
    stream->last_headers = &stream->headers;

    if (ngx_http_proxy_v2_attach_stream(sess, stream) != NGX_OK) {
        return NGX_ERROR;
    }

    ctx->stream = stream;

    ngx_http_proxy_v2_init_stream(stream, r);

    if (!sess->shared) {
        size = u->conf->bufs.size;
        if (size < NGX_HTTP_PROXY_V2_READ_BUDGET) {
            size *= ngx_min((size_t) u->conf->bufs.num,
                            NGX_HTTP_PROXY_V2_READ_BUDGET / size);
        }

        sess->data_limit = size;
        sess->read_gated = 0;
    }

    ctx->length = -1;
    u->pipe->input_filter = ngx_http_proxy_v2_body_filter;
    u->pipe->input_ctx = r;

    if (!u->peer.shared && u->peer.connection->write->timer_set) {
        ngx_del_timer(u->peer.connection->write);
    }

    u->peer.connection = &stream->connection;
    u->writer.connection = &stream->connection;

    ngx_http_proxy_v2_update_read_event(stream);
    ngx_http_proxy_v2_update_write_event(stream);

    clcf = ngx_http_get_module_loc_conf(r, ngx_http_core_module);

    if (clcf->tcp_nodelay && ngx_tcp_nodelay(sess->connection) != NGX_OK) {
        return NGX_ERROR;
    }

    if (ngx_http_proxy_v2_init_session(sess, clcf->sendfile_max_chunk,
                                       u->conf->send_lowat,
                                       u->conf->send_timeout)
        != NGX_OK)
    {
        return NGX_ERROR;
    }

    ngx_http_proxy_v2_session_update(sess);

    ngx_log_debug3(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                   "http proxy stream connection %p, peer %p, shared:%d",
                   &stream->connection, sess->connection, sess->shared);

    return NGX_OK;
}


static void
ngx_http_proxy_v2_free_connection(ngx_http_request_t *r, ngx_http_upstream_t *u,
    ngx_int_t rc)
{
    ngx_connection_t             *c, *sc;
    ngx_http_proxy_v2_stream_t   *stream;
    ngx_http_proxy_v2_session_t  *sess;

    sc = u->peer.connection;

    /*
     * Setup can fail before the request gets a stream connection, and
     * a stream released before a cached response is sent, e.g., on
     * a revalidation, has set back the peer connection already.
     */

    if (sc->recv_chain != ngx_http_proxy_v2_recv_chain) {

        sess = ngx_http_proxy_v2_find_session(sc);

        if (sess != NULL && sess->shared && sess->nattached) {

            /*
             * A shared connection is still used by other requests: keep it
             * and return the reserved slot.
             */

            u->peer.connection = NULL;

            ngx_http_proxy_v2_session_bind(sess);
            ngx_http_proxy_v2_session_update(sess);
        }

        return;
    }

    /* response filters can reset module contexts before finalization */

    stream = ngx_http_proxy_v2_get_stream(sc);

    /* physical reads include framing; the pipe counts DATA payload only */

    if (u->state != NULL) {
        u->state->bytes_received = stream->received;
    }

    sess = stream->session;

    if (sess == NULL) {
        ngx_log_error(NGX_LOG_ALERT, r->connection->log, 0,
                      "http2 stream connection without session");
        u->peer.connection = NULL;
        return;
    }

    if (stream->failure & NGX_HTTP_PROXY_V2_FAILURE_RETRYABLE) {
        u->unprocessed = 1;

        /* a refused stream or a graceful shutdown is not a peer failure */

        u->skip_peer_failure |=
                        (stream->failure == NGX_HTTP_PROXY_V2_FAILURE_REFUSED);
    }

    c = sess->connection;

    if (!sess->shared) {
        /* leave the final peer failure and keepalive checks to upstream */

        u->peer.connection = c;
        u->keepalive = 0;

        c->error |= sc->error;
        c->write->error |= sc->write->error;
        c->read->timedout |= sc->read->timedout;
        c->write->timedout |= sc->write->timedout;

        if (stream->failure != NGX_HTTP_PROXY_V2_FAILURE_STREAM
            && stream->failure != NGX_HTTP_PROXY_V2_FAILURE_REFUSED
            && !c->error && !c->write->error
            && !c->read->timedout && !c->write->timedout
            && sess->read_status == NGX_OK
            && !sess->goaway
            && !ngx_http_proxy_v2_input_pending(sess)
            && ngx_http_proxy_v2_cancel_stream(stream) == NGX_OK)
        {
            ngx_http_proxy_v2_detach_stream(stream);

            if (ngx_http_proxy_v2_output_pending(sess)
                && ngx_http_proxy_v2_session_write(sess) == NGX_ERROR)
            {
                c->error = 1;
            }

            u->keepalive = ngx_http_proxy_v2_session_reusable(sess);

            if (u->keepalive) {
                /* a reset closes the stream even with an unsent request body */
                u->request_body_sent = 1;
            }

        } else {
            ngx_http_proxy_v2_detach_stream(stream);
        }

        ngx_http_proxy_v2_release_session(sess, r);
        return;
    }

    u->peer.connection = NULL;
    u->keepalive = 0;

    if (stream->read.timedout && !sess->suspect_read) {
        ngx_log_error(NGX_LOG_INFO, sess->connection->log, 0,
                      "new requests are not sent after a read timeout");

        sess->suspect_read = 1;
    }

    if (stream->write.timedout && !sess->suspect_write) {
        ngx_log_error(NGX_LOG_INFO, sess->connection->log, 0,
                      "new requests are not sent after a send timeout");

        sess->suspect_write = 1;
    }

    /*
     * A failure of the session is reported to the balancer once, for the
     * first stream which failed because of it and is being released
     * with NGX_PEER_FAILED.  Finalization does not consume this report.
     */

    if (!u->skip_peer_failure
        && (stream->failure & NGX_HTTP_PROXY_V2_FAILURE_SESSION))
    {
        u->skip_peer_failure = sess->failure_reported;
        sess->failure_reported = 1;
    }

    (void) ngx_http_proxy_v2_cancel_stream(stream);
    ngx_http_proxy_v2_detach_stream(stream);

    if (sess->nattached) {
        if (ngx_http_proxy_v2_refill_window(sess) != NGX_OK) {
            ngx_http_proxy_v2_session_close(sess);
        }

        ngx_http_proxy_v2_session_update(sess);
        return;
    }

    sess->congested = 0;

    ngx_http_proxy_v2_session_unlist(sess);

    if (sess->read_status == NGX_OK
        && ngx_http_proxy_v2_session_write(sess) != NGX_ERROR
        && ngx_http_proxy_v2_output_pending(sess))
    {
        ngx_log_debug1(NGX_LOG_DEBUG_HTTP, c->log, 0,
                       "http2 session quiescing: %d", c->fd);

        ngx_add_timer(&sess->deadline, sess->deadline_timeout);

        if (c->read->ready) {
            ngx_post_event(c->read, &ngx_posted_events);
        }

        if (ngx_http_proxy_v2_session_handle_events(sess) == NGX_OK) {
            return;
        }
    }

    ngx_http_proxy_v2_session_finish(sess);
}


static ngx_int_t
ngx_http_proxy_v2_cancel_stream(ngx_http_proxy_v2_stream_t *stream)
{
    ngx_int_t                     rc;
    ngx_uint_t                    code;
    ngx_http_proxy_v2_session_t  *sess;

    sess = stream->session;

    rc = ngx_http_proxy_v2_wire_detach(sess, stream);

    if (rc == NGX_BUSY && sess->shared) {

        /*
         * Framing cannot continue without the rest of the frame: it is
         * copied to the session, and the stream is reset after it.
         */

        if (ngx_http_proxy_v2_wire_tail(sess, stream) == NGX_OK) {
            rc = ngx_http_proxy_v2_wire_detach(sess, stream);
        }
    }

    if (rc == NGX_BUSY) {
        if (sess->shared) {
            ngx_log_error(NGX_LOG_INFO, sess->connection->log, 0,
                          "closing with a frame of a released request "
                          "partially written");

            ngx_http_proxy_v2_session_close(sess);
        }

        return NGX_BUSY;
    }

    if (stream->header_sent
        && rc != NGX_DONE
        && !ngx_http_proxy_v2_stream_closed(stream)
        && !(stream->done && stream->output_closed && rc == NGX_OK)
        && sess->read_status == NGX_OK)
    {
        code = stream->rst_sent_error ? stream->rst_sent_error
                                      : NGX_HTTP_PROXY_V2_CANCEL;

        ngx_log_debug2(NGX_LOG_DEBUG_HTTP, sess->connection->log, 0,
                       "http proxy reset stream %ui with error %ui",
                       stream->id, code);

        if (ngx_http_proxy_v2_send_control_uint32(sess,
                                                  NGX_HTTP_V2_RST_STREAM_FRAME,
                                                  stream->id, code)
            != NGX_OK)
        {
            if (sess->shared) {
                ngx_http_proxy_v2_session_close(sess);
            }

            return NGX_ERROR;
        }

        ngx_post_event(sess->connection->write, &ngx_posted_events);
    }

    return NGX_OK;
}


static void
ngx_http_proxy_v2_session_deadline(ngx_event_t *ev)
{
    ngx_http_proxy_v2_session_t  *sess = ev->data;

    ngx_log_error(NGX_LOG_INFO, sess->connection->log, 0,
                  "timed out writing output of released requests");

    ngx_http_proxy_v2_session_finish(sess);
}


static void
ngx_http_proxy_v2_session_finish(ngx_http_proxy_v2_session_t *sess)
{
#if (NGX_HTTP_UPSTREAM_KEEPALIVE)
    ngx_uint_t         cache;
#endif
    ngx_connection_t  *c;

    c = sess->connection;

    if (sess->deadline.timer_set) {
        ngx_del_timer(&sess->deadline);
    }

#if (NGX_HTTP_UPSTREAM_KEEPALIVE)
    /* check for pending SSL retries before clearing handlers */

    cache = !sess->deadline.timedout
            && ngx_http_proxy_v2_session_reusable(sess);
#endif

    ngx_http_proxy_v2_release_session(sess, NULL);

#if (NGX_HTTP_UPSTREAM_KEEPALIVE)
    if (cache
        && ngx_http_upstream_keepalive_shared_idle(&sess->keepalive) == NGX_OK)
    {
        return;
    }
#endif

    ngx_log_debug1(NGX_LOG_DEBUG_HTTP, c->log, 0,
                   "close http2 session: %d", c->fd);

    ngx_http_proxy_v2_close_transport(c);
}


static void
ngx_http_proxy_v2_session_close(ngx_http_proxy_v2_session_t *sess)
{
    /*
     * The transport is not used anymore, though it is only closed when
     * the last stream is released: requests still refer to it.
     */

    ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);

    ngx_http_proxy_v2_session_unlist(sess);

    ngx_http_proxy_v2_wire_drop(sess);

    (void) ngx_http_proxy_v2_session_handle_events(sess);

    ngx_http_proxy_v2_session_notify_read(sess);
}


static void
ngx_http_proxy_v2_close_transport(ngx_connection_t *c)
{
    ngx_pool_t  *pool;

#if (NGX_HTTP_SSL)

    if (c->ssl) {
        c->ssl->no_wait_shutdown = 1;
        c->ssl->no_send_shutdown = 1;

        if (ngx_ssl_shutdown(c) == NGX_AGAIN) {
            c->ssl->handler = ngx_http_proxy_v2_close_transport;
            return;
        }
    }

#endif

    pool = c->pool;

    ngx_close_connection(c);

    ngx_destroy_pool(pool);
}


static ngx_int_t
ngx_http_proxy_v2_init_session(ngx_http_proxy_v2_session_t *sess,
    off_t limit, size_t lowat, ngx_msec_t timeout)
{
    ngx_connection_t  *c;

    if (sess->nattached == 1) {
        sess->send_limit = limit;
        sess->send_lowat = lowat;
        sess->deadline_timeout = timeout;
    }

    c = sess->connection;

    ngx_http_proxy_v2_session_bind(sess);

#if (NGX_HTTP_SSL)
    if (c->ssl != NULL && sess->nattached == 1) {
        if (c->ssl->save_session != NULL) {
            sess->original_save_session = c->ssl->save_session;
        }

        if (sess->original_save_session != NULL) {
            c->ssl->save_session = ngx_http_proxy_v2_ssl_save_session;
        }
    }
#endif

    if (!sess->preface_queued) {
        if (ngx_http_proxy_v2_wire_add(sess, NULL, &sess->preface, NULL)
            == NULL)
        {
            return NGX_ERROR;
        }

        sess->preface_queued = 1;
    }

    if (ngx_http_proxy_v2_session_handle_events(sess) != NGX_OK) {
        ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);
        return NGX_ERROR;
    }

    if (c->read->ready) {
        ngx_post_event(c->read, &ngx_posted_events);
    }

    return NGX_OK;
}


static void
ngx_http_proxy_v2_session_bind(ngx_http_proxy_v2_session_t *sess)
{
    ngx_connection_t  *c;

    c = sess->connection;
    c->data = sess;
    c->read->handler = ngx_http_proxy_v2_session_handler;
    c->write->handler = ngx_http_proxy_v2_session_handler;

    if (sess->shared) {
        c->log = &sess->log;
        c->read->log = &sess->log;
        c->write->log = &sess->log;
        c->pool->log = &sess->log;
    }
}


#if (NGX_HTTP_UPSTREAM_KEEPALIVE)

static u_char *
ngx_http_proxy_v2_log_error(ngx_log_t *log, u_char *buf, size_t len)
{
    u_char                       *p;
    ngx_http_proxy_v2_session_t  *sess;

    p = buf;

    if (log->action) {
        p = ngx_snprintf(buf, len, " while %s", log->action);
        len -= p - buf;
        buf = p;
    }

    sess = log->data;

    return ngx_snprintf(buf, len, ", upstream: \"%V\"", &sess->name);
}

#endif


static ngx_uint_t
ngx_http_proxy_v2_session_spare(ngx_http_proxy_v2_session_t *sess)
{
    ngx_uint_t                   n, max, pending;
    ngx_http_proxy_v2_stream_t  *stream;

    if (sess->connection->error
        || sess->read_status != NGX_OK
        || sess->goaway
        || sess->refused
        || sess->suspect_read
        || sess->suspect_write || sess->congested)
    {
        return 0;
    }

    max = ngx_min(sess->max_streams, sess->peer_max_streams);

    if (sess->nattached >= max) {
        return 0;
    }

    n = max - sess->nattached;

    max = (NGX_HTTP_PROXY_V2_MAX_STREAM_ID - sess->last_stream_id) / 2;

    if (max > n + sess->nattached) {
        return n;
    }

    /* identifiers of streams not opened yet */

    pending = 0;

    for (stream = ngx_http_proxy_v2_first_stream(sess);
         stream;
         stream = ngx_http_proxy_v2_next_stream(stream))
    {
        if (stream->id == 0) {
            pending++;
        }
    }

    if (max <= pending) {
        return 0;
    }

    return ngx_min(n, max - pending);
}


static ngx_uint_t
ngx_http_proxy_v2_session_reusable(ngx_http_proxy_v2_session_t *sess)
{
    ngx_connection_t  *c;

    c = sess->connection;

    if (c->write->error || c->read->timedout || c->write->timedout) {
        return 0;
    }

#if (NGX_HTTP_SSL)
    if (c->ssl != NULL
        && (c->ssl->saved_read_handler != NULL
            || c->ssl->saved_write_handler != NULL))
    {
        return 0;
    }
#endif

    return !ngx_http_proxy_v2_input_pending(sess)
           && !ngx_http_proxy_v2_output_pending(sess)
           && ngx_http_proxy_v2_session_spare(sess) != 0;
}


static void
ngx_http_proxy_v2_session_update(ngx_http_proxy_v2_session_t *sess)
{
#if (NGX_HTTP_UPSTREAM_KEEPALIVE)
    ngx_uint_t  spare;

    /* SETTINGS may arrive while the last frame is being drained */

    if (sess->shared && sess->nattached) {
        spare = ngx_http_proxy_v2_session_spare(sess);
        ngx_http_upstream_keepalive_shared_update(&sess->keepalive, spare);
    }
#endif
}


static void
ngx_http_proxy_v2_session_unlist(ngx_http_proxy_v2_session_t *sess)
{
#if (NGX_HTTP_UPSTREAM_KEEPALIVE)
    ngx_http_upstream_keepalive_shared_remove(&sess->keepalive);
#endif
}


static void
ngx_http_proxy_v2_release_session(ngx_http_proxy_v2_session_t *sess,
    ngx_http_request_t *r)
{
    ngx_connection_t  *c;

    c = sess->connection;

    ngx_http_proxy_v2_clear_event(c->read);
    ngx_http_proxy_v2_clear_event(c->write);

    /* upstream SSL callbacks expect the request during shutdown */

    c->data = r;

#if (NGX_HTTP_SSL)
    if (c->ssl != NULL) {
        c->ssl->save_session = r != NULL ? sess->original_save_session : NULL;
        c->ssl->saved_read_handler = NULL;
        c->ssl->saved_write_handler = NULL;
    }
#endif

    ngx_http_proxy_v2_wire_drop(sess);
}


static void
ngx_http_proxy_v2_init_stream(ngx_http_proxy_v2_stream_t *stream,
    ngx_http_request_t *r)
{
    ngx_event_t       *rev, *wev;
    ngx_connection_t  *c, *sc;

    c = stream->session->connection;
    sc = &stream->connection;
    rev = &stream->read;
    wev = &stream->write;

    sc->fd = c->fd;
#if (NGX_SSL || NGX_COMPAT)
    sc->ssl = c->ssl;
#endif
    sc->data = r;
    sc->read = rev;
    sc->write = wev;
    sc->recv = ngx_http_proxy_v2_recv;
    sc->recv_chain = ngx_http_proxy_v2_recv_chain;
    sc->send = ngx_http_proxy_v2_send;
    sc->send_chain = ngx_http_proxy_v2_send_chain;
    sc->pool = r->pool;
    sc->log = r->connection->log;
    sc->type = c->type;
    sc->number = c->number;
    sc->start_time = c->start_time;
    sc->sendfile = c->sendfile & r->connection->sendfile;
    sc->tcp_nodelay = NGX_TCP_NODELAY_DISABLED;
    sc->tcp_nopush = NGX_TCP_NOPUSH_DISABLED;
    sc->shared = 1;
    sc->sndlowat = 1;

    stream->header_buffer_size = r->upstream->conf->buffer_size;

    rev->data = sc;
    rev->log = r->connection->log;
    rev->handler = ngx_http_empty_handler;
    rev->available = -1;
    rev->index = NGX_INVALID_INDEX;
    rev->active = 1;

    *wev = *rev;
    wev->write = 1;
}


static ssize_t
ngx_http_proxy_v2_send(ngx_connection_t *c, u_char *buf, size_t size)
{
    ngx_log_error(NGX_LOG_ALERT, c->log, 0,
                  "http2 stream connection written directly");

    return NGX_ERROR;
}


static ngx_chain_t *
ngx_http_proxy_v2_send_chain(ngx_connection_t *c, ngx_chain_t *in,
    off_t limit)
{
    ngx_log_error(NGX_LOG_ALERT, c->log, 0,
                  "http2 stream connection written directly");

    return NGX_CHAIN_ERROR;
}


static void
ngx_http_proxy_v2_session_handler(ngx_event_t *ev)
{
    ngx_connection_t             *c;
    ngx_http_proxy_v2_stream_t   *stream;
    ngx_http_proxy_v2_session_t  *sess;

    c = ev->data;
    sess = c->data;
    stream = ngx_http_proxy_v2_first_stream(sess);

    if (stream == NULL && !sess->deadline.timer_set) {
        return;
    }

    if (stream != NULL && !sess->shared) {
        ngx_http_set_log_request(c->log, stream->connection.data);

        if (!ev->write) {
            c->log->action = "reading upstream";
        }
    }

    if (!ev->write) {
        ngx_http_proxy_v2_session_read(sess);

    } else if (!ngx_http_proxy_v2_session_error(sess)
               && ngx_http_proxy_v2_session_write(sess) == NGX_ERROR)
    {
        ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);
    }

    if (ngx_http_proxy_v2_session_handle_events(sess) != NGX_OK) {
        ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);
    }

    if (stream == NULL) {
        if (c->error || sess->read_status != NGX_OK
            || !ngx_http_proxy_v2_output_pending(sess))
        {
            ngx_http_proxy_v2_session_finish(sess);
        }

        return;
    }

    if (!ev->write) {
        if (sess->nattached == 1) {
            ngx_http_proxy_v2_notify_read(stream);
        }

    } else if (ngx_http_proxy_v2_session_error(sess)) {
        ngx_http_proxy_v2_session_notify_read(sess);

    } else if (!sess->shared && stream->done
               && !ngx_http_proxy_v2_waiting_for_output(stream))
    {
        ngx_http_proxy_v2_notify_read(stream);
    }

    ngx_http_proxy_v2_session_update(sess);
}


static void
ngx_http_proxy_v2_session_read(ngx_http_proxy_v2_session_t *sess)
{
    off_t                        start;
    size_t                       rest;
    ssize_t                      n;
    ngx_int_t                    rc;
    ngx_buf_t                   *b;
    ngx_uint_t                   steps;
    ngx_event_t                 *ev;
    ngx_connection_t            *c;
    ngx_http_proxy_v2_stream_t  *stream;

    c = sess->connection;
    ev = c->read;

    if (sess->read_status != NGX_OK) {
        return;
    }

    if (c->error || ev->error) {
        ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);
        return;
    }

    if (sess->read_gated) {
        return;
    }

    b = &sess->buffer;
    start = sess->received;
    steps = NGX_HTTP_PROXY_V2_READ_STEPS;

    for ( ;; ) {
        /* empty input can still finish a zero-length payload or padding */

        rc = ngx_http_proxy_v2_session_process_frame(sess, b);

        if (rc == NGX_OK) {
            if (--steps == 0
                || sess->received - start >= NGX_HTTP_PROXY_V2_READ_BUDGET)
            {
                if (b->pos != b->last
                    || (ev->ready && ngx_http_proxy_v2_need_read(sess)))
                {
                    ngx_post_event(ev, &ngx_posted_next_events);
                }

                break;
            }

            continue;
        }

        if (rc == NGX_DONE) {
            break;
        }

        if (rc != NGX_AGAIN) {
            ngx_http_proxy_v2_fail_session(sess,
                                           NGX_HTTP_UPSTREAM_INVALID_HEADER);
            break;
        }

        /* drain supplied frames, but do not read past a complete response */

        if (!ngx_http_proxy_v2_need_read(sess)) {
#if (NGX_HTTP_SSL)
            /* finish an SSL_read() already waiting for write readiness */

            if (c->ssl == NULL || c->ssl->saved_write_handler == NULL)
#endif
            {
                break;
            }
        }

#if (NGX_HTTP_SSL)
        if (c->ssl && c->ssl->saved_read_handler) {
            /* SSL_write() owns transport reads until WANT_READ resolves */

            break;
        }
#endif

        /* An incomplete control frame or frame header fits in sess->buffer. */

        rest = b->last - b->pos;
        if (rest) {
            ngx_memmove(b->start, b->pos, rest);
        }

        b->pos = b->start;
        b->last = b->start + rest;

        if (sess->in_frame && sess->type == NGX_HTTP_V2_DATA_FRAME
            && (sess->flags & NGX_HTTP_V2_PADDED_FLAG))
        {
            n = c->recv(c, b->last, 1);

        } else {
            n = c->recv(c, b->last, NGX_HTTP_V2_FRAME_HEADER_SIZE
                                    + (sess->in_frame ? sess->rest : 0) - rest);
        }

        if (ngx_http_proxy_v2_read_result(sess, n) != NGX_OK) {
            break;
        }

        b->last += n;
    }

    if (!sess->shared) {
        stream = ngx_http_proxy_v2_first_stream(sess);
        stream->received += sess->received - start;
    }
}


static void
ngx_http_proxy_v2_session_notify_read(ngx_http_proxy_v2_session_t *sess)
{
    ngx_http_proxy_v2_stream_t  *stream;

    /* request callbacks run later and may remove streams from the index */

    for (stream = ngx_http_proxy_v2_first_stream(sess);
         stream;
         stream = ngx_http_proxy_v2_next_stream(stream))
    {
        ngx_http_proxy_v2_notify_read(stream);
    }
}


static ngx_int_t
ngx_http_proxy_v2_session_handle_events(ngx_http_proxy_v2_session_t *sess)
{
    ngx_uint_t         flags, read;
    ngx_connection_t  *c;

    c = sess->connection;
    flags = (c->read->eof || c->read->error) ? NGX_CLOSE_EVENT : 0;

    /*
     * With edge-triggered events, the read event stays registered while
     * the connection is readable: the read handler returns early when
     * gated or idle, avoiding EPOLL_CTL_DEL/ADD churn across batches.
     */

    read = sess->read_status == NGX_OK
           && ((ngx_event_flags & NGX_USE_CLEAR_EVENT)
               || (!sess->read_gated && ngx_http_proxy_v2_need_read(sess)));

#if (NGX_HTTP_SSL)
    if (!ngx_http_proxy_v2_session_error(sess)
        && c->ssl && c->ssl->saved_read_handler)
    {
        read = 1;
    }
#endif

    if (!read) {
        if (c->read->active
            && ngx_del_event(c->read, NGX_READ_EVENT, 0) != NGX_OK)
        {
            return NGX_ERROR;
        }

        if (c->read->posted) {
            ngx_delete_posted_event(c->read);
        }

    } else if (ngx_handle_read_event(c->read, flags) != NGX_OK) {
        return NGX_ERROR;
    }

    if (ngx_http_proxy_v2_session_error(sess)) {
        if (c->write->active) {
            return ngx_del_event(c->write, NGX_WRITE_EVENT, 0);
        }

        return NGX_OK;
    }

    return ngx_handle_write_event(c->write, sess->send_lowat);
}


static void
ngx_http_proxy_v2_update_read_event(ngx_http_proxy_v2_stream_t *stream)
{
    ngx_event_t                  *ev;
    ngx_http_request_t           *r;
    ngx_http_upstream_t          *u;
    ngx_http_proxy_v2_session_t  *sess;

    sess = stream->session;
    ev = &stream->read;
    r = stream->connection.data;
    u = r->upstream;

    if (u->state != NULL) {
        u->state->bytes_received = stream->received;
    }

    if (stream->received) {
        u->response_received = 1;
    }

    ev->ready = stream->headers != NULL || stream->trailers != NULL
                || stream->data != NULL
                || (stream->done
                    && !ngx_http_proxy_v2_waiting_for_output(stream))
                || sess->read_status != NGX_OK
                || stream->failure != NGX_HTTP_PROXY_V2_FAILURE_NONE;

    /*
     * Queued headers reach process_header() first; failures reported
     * there, and EOF, are not read errors.
     */

    ev->error = ((stream->failure & NGX_HTTP_PROXY_V2_FAILURE_RETRYABLE)
                 || stream->failure == NGX_HTTP_PROXY_V2_FAILURE_TRANSPORT)
                && stream->headers == NULL
                && stream->data == NULL;

    ev->eof = sess->read_status == NGX_DONE
              && stream->headers == NULL
              && stream->trailers == NULL
              && stream->data == NULL;
}


static void
ngx_http_proxy_v2_notify_read(ngx_http_proxy_v2_stream_t *stream)
{
    ngx_http_proxy_v2_update_read_event(stream);

    if (stream->read.ready) {
        ngx_post_event(&stream->read, &ngx_posted_events);
    }
}


static void
ngx_http_proxy_v2_update_write_event(ngx_http_proxy_v2_stream_t *stream)
{
    ngx_connection_t  *c;

    c = stream->session->connection;

    stream->write.ready = !stream->output_blocked;
    stream->write.error = c->write->error;
    stream->connection.error |= c->error;
}


static ssize_t
ngx_http_proxy_v2_recv(ngx_connection_t *c, u_char *buf, size_t size)
{
    ngx_log_error(NGX_LOG_ALERT, c->log, 0,
                  "http2 stream connection read directly");

    return NGX_ERROR;
}


static ssize_t
ngx_http_proxy_v2_recv_chain(ngx_connection_t *c, ngx_chain_t *in, off_t limit)
{
    size_t                        n;
    ngx_int_t                     rc;
    ngx_buf_t                    *raw;
    ngx_chain_t                  *cl;
    ngx_http_request_t           *r;
    ngx_http_proxy_v2_stream_t   *stream;
    ngx_http_proxy_v2_session_t  *sess;

    stream = ngx_http_proxy_v2_get_stream(c);
    r = c->data;

    if (stream->data) {
        sess = stream->session;
        n = 0;

        do {
            raw = in->buf;

            if (raw->pos != raw->start || raw->last != raw->start
                || raw->shadow)
            {
                ngx_log_error(NGX_LOG_ALERT, c->log, 0,
                              "unexpected http2 pipe buffer");
                return NGX_ERROR;
            }

            /* Both buffers belong to this request.  The pipe advances last. */

            cl = stream->data;
            stream->data = cl->next;
            in->buf = cl->buf;
            n += in->buf->last - in->buf->start;
            in->buf->last = in->buf->start;

            cl->buf = raw;

            if (stream->nspare >= ngx_http_proxy_v2_spare_limit(stream)) {
                ngx_http_proxy_v2_release_data_buf(c->pool, raw);
            }

            if (raw->start != NULL) {
                cl->next = stream->spare;
                stream->spare = cl;
                stream->nspare++;

            } else {
                cl->next = stream->free_data;
                stream->free_data = cl;
            }

            in = in->next;
        } while (in && stream->data);

        if (stream->data == NULL) {
            stream->tail = NULL;
        }

        stream->data_size -= n;
        stream->unacked += n;
        sess->unacked += n;

        if (ngx_http_proxy_v2_replenish_window(stream) != NGX_OK) {
            ngx_http_proxy_v2_fail_session(sess, NGX_ERROR);
            return NGX_ERROR;
        }

        if (sess->read_gated
            && stream->data_size <= sess->data_limit / 4 * 3)
        {
            sess->read_gated = 0;

            if (sess->read_status == NGX_OK) {
                ngx_post_event(sess->connection->read, &ngx_posted_events);
            }
        }

        return n;
    }

    rc = ngx_http_proxy_v2_finish_body(r, stream->ctx);

    c->read->ready = 0;

    if (rc == NGX_ERROR) {
        c->read->error = 1;
        return NGX_ERROR;
    }

    if (rc == NGX_DONE) {
        c->read->eof = 1;
        return 0;
    }

    return NGX_AGAIN;
}


static void
ngx_http_proxy_v2_clear_event(ngx_event_t *ev)
{
    if (ev->timer_set) {
        ngx_del_timer(ev);
    }

    if (ev->posted) {
        ngx_delete_posted_event(ev);
    }

    ev->handler = ngx_http_empty_handler;
}


#if (NGX_HTTP_SSL)

static void
ngx_http_proxy_v2_ssl_save_session(ngx_connection_t *c)
{
    ngx_http_request_t           *r;
    ngx_http_upstream_t          *u;
    ngx_http_proxy_v2_stream_t   *stream;
    ngx_http_proxy_v2_session_t  *sess;

    sess = c->data;

    if (sess == NULL) {
        return;
    }

    stream = ngx_http_proxy_v2_first_stream(sess);

    if (stream == NULL) {
        return;
    }

    r = stream->connection.data;
    u = r->upstream;

    if (u->conf->ssl_session_reuse && u->peer.save_session) {
        ngx_http_set_log_request(r->connection->log, r);
        u->peer.save_session(&u->peer, u->peer.data);
    }
}

#endif


static ngx_http_proxy_v2_session_t *
ngx_http_proxy_v2_get_session(ngx_http_request_t *r, ngx_http_upstream_t *u)
{
    size_t                        size;
    ngx_buf_t                    *b;
    ngx_connection_t             *c;
    ngx_pool_cleanup_t           *cln;
    ngx_peer_connection_t        *pc;
#if (NGX_HTTP_UPSTREAM_KEEPALIVE)
    ngx_http_core_loc_conf_t     *clcf;
    ngx_http_proxy_loc_conf_t    *plcf;
#endif
    ngx_http_proxy_v2_session_t  *sess;

    pc = &u->peer;
    c = pc->connection;

    if (pc->cached) {

        sess = ngx_http_proxy_v2_find_session(c);
        if (sess == NULL) {
            ngx_log_error(NGX_LOG_ERR, c->log, 0,
                          "no session found for "
                          "keepalive http2 connection");
            return NULL;
        }

        return sess;
    }

    cln = ngx_pool_cleanup_add(c->pool, sizeof(ngx_http_proxy_v2_session_t));
    if (cln == NULL) {
        return NULL;
    }

    cln->handler = ngx_http_proxy_v2_cleanup;
    sess = cln->data;
    ngx_memzero(sess, sizeof(ngx_http_proxy_v2_session_t));
    sess->connection = c;

    ngx_queue_init(&sess->attached);
    ngx_rbtree_init(&sess->streams, &sess->sentinel,
                    ngx_rbtree_insert_value);

    size = NGX_HTTP_V2_DEFAULT_FRAME_SIZE + NGX_HTTP_V2_FRAME_HEADER_SIZE;

    b = &sess->buffer;
    b->start = ngx_palloc(c->pool, size);
    if (b->start == NULL) {
        return NULL;
    }

    b->pos = b->start;
    b->last = b->start;
    b->end = b->start + size;
    b->temporary = 1;

    sess->last_out = &sess->out;
    sess->wire_last = &sess->wire;

#if (NGX_HTTP_UPSTREAM_KEEPALIVE)
    if (u->multiplex
        && ngx_http_upstream_keepalive_shared_add(pc, &sess->keepalive, 0)
           == NGX_OK)
    {
        plcf = ngx_http_get_module_loc_conf(r, ngx_http_proxy_module);

        sess->shared = 1;
        sess->max_streams = plcf->http2_max_streams;

        sess->name.data = ngx_pstrdup(c->pool, pc->name);
        if (sess->name.data == NULL) {
            return NULL;
        }

        sess->name.len = pc->name->len;

        clcf = ngx_http_get_module_loc_conf(r, ngx_http_core_module);

        sess->log = *clcf->error_log;
        sess->log.connection = c->number;
        sess->log.handler = ngx_http_proxy_v2_log_error;
        sess->log.data = sess;
        sess->log.action = "processing upstream http2 connection";

        sess->recv_window = NGX_HTTP_PROXY_V2_CONN_WINDOW;

    } else
#endif
    {
        sess->max_streams = 1;
        sess->recv_window = NGX_HTTP_V2_MAX_WINDOW;
    }

    b = &sess->preface;
    b->start = (u_char *) (sess->shared ? ngx_http_proxy_v2_shared_preface
                                        : ngx_http_proxy_v2_preface);
    b->pos = b->start;
    b->last = b->start + sizeof(ngx_http_proxy_v2_preface) - 1;
    b->end = b->last;
    b->memory = 1;
    b->flush = 1;

    sess->peer_max_streams = NGX_MAX_UINT32_VALUE;

    sess->deadline.handler = ngx_http_proxy_v2_session_deadline;
    sess->deadline.data = sess;
    sess->deadline.log = ngx_cycle->log;

    sess->init_window = NGX_HTTP_V2_DEFAULT_WINDOW;
    sess->send_window = NGX_HTTP_V2_DEFAULT_WINDOW;

    return sess;
}


static ngx_http_proxy_v2_session_t *
ngx_http_proxy_v2_find_session(ngx_connection_t *c)
{
    ngx_pool_cleanup_t  *cln;

    if (c->pool) {
        for (cln = c->pool->cleanup; cln; cln = cln->next) {
            if (cln->handler == ngx_http_proxy_v2_cleanup) {
                return cln->data;
            }
        }
    }

    return NULL;
}


static ngx_http_proxy_v2_stream_t *
ngx_http_proxy_v2_find_stream(ngx_http_proxy_v2_session_t *sess, ngx_uint_t id)
{
    ngx_rbtree_node_t  *node, *sentinel;

    node = sess->streams.root;
    sentinel = sess->streams.sentinel;

    while (node != sentinel) {
        if (id < node->key) {
            node = node->left;
            continue;
        }

        if (id > node->key) {
            node = node->right;
            continue;
        }

        return ngx_rbtree_data(node, ngx_http_proxy_v2_stream_t, node);
    }

    return NULL;
}


static ngx_inline ngx_http_proxy_v2_stream_t *
ngx_http_proxy_v2_first_stream(ngx_http_proxy_v2_session_t *sess)
{
    if (ngx_queue_empty(&sess->attached)) {
        return NULL;
    }

    return ngx_queue_data(ngx_queue_head(&sess->attached),
                          ngx_http_proxy_v2_stream_t, queue);
}


static ngx_inline ngx_http_proxy_v2_stream_t *
ngx_http_proxy_v2_next_stream(ngx_http_proxy_v2_stream_t *stream)
{
    ngx_queue_t  *q;

    q = ngx_queue_next(&stream->queue);

    if (q == ngx_queue_sentinel(&stream->session->attached)) {
        return NULL;
    }

    return ngx_queue_data(q, ngx_http_proxy_v2_stream_t, queue);
}


static ngx_int_t
ngx_http_proxy_v2_attach_stream(ngx_http_proxy_v2_session_t *sess,
    ngx_http_proxy_v2_stream_t *stream)
{
    if (ngx_http_proxy_v2_session_spare(sess) == 0
        || (!sess->shared
            && (ngx_http_proxy_v2_input_pending(sess)
                || ngx_http_proxy_v2_output_pending(sess))))
    {
        ngx_log_error(NGX_LOG_ERR, sess->connection->log, 0,
                      "http2 session cannot take more streams");
        return NGX_ERROR;
    }

    /* the identifier is allocated when the stream is opened */

    stream->seq = ++sess->seq;

    stream->send_window = sess->init_window;
    stream->recv_window = sess->shared ? NGX_HTTP_PROXY_V2_INIT_WINDOW
                                       : NGX_HTTP_PROXY_V2_MAX_STREAM_WINDOW;
    stream->window_target = stream->recv_window;

    ngx_queue_insert_tail(&sess->attached, &stream->queue);
    sess->nattached++;

    stream->session = sess;

    return NGX_OK;
}


static void
ngx_http_proxy_v2_detach_stream(ngx_http_proxy_v2_stream_t *stream)
{
    ngx_http_proxy_v2_session_t  *sess;

    sess = stream->session;

    /* remove request-pool storage from the session before releasing it */

    if (stream->id) {
        ngx_rbtree_delete(&sess->streams, &stream->node);
    }

    ngx_queue_remove(&stream->queue);
    sess->nattached--;
    sess->unacked += stream->data_size;

    if (!sess->shared) {
        sess->data_limit = 0;
        sess->read_gated = 0;
    }

    ngx_http_proxy_v2_free_data_chain(stream->connection.pool, stream->data);
    ngx_http_proxy_v2_free_data_chain(stream->connection.pool, stream->spare);
    stream->data = NULL;
    stream->tail = NULL;
    stream->spare = NULL;
    stream->nspare = 0;
    stream->data_size = 0;

    ngx_http_proxy_v2_clear_event(&stream->read);
    ngx_http_proxy_v2_clear_event(&stream->write);
    stream->read.closed = 1;
    stream->write.closed = 1;
    stream->connection.data = NULL;

    stream->header_block = NULL;
    stream->headers = NULL;
    stream->last_headers = &stream->headers;
    stream->trailers = NULL;
    stream->session = NULL;
}


static void
ngx_http_proxy_v2_cleanup(void *data)
{
    ngx_http_proxy_v2_session_t  *sess = data;

    ngx_http_proxy_v2_stream_t  *stream;

    ngx_http_proxy_v2_session_unlist(sess);

    if (sess->deadline.timer_set) {
        ngx_del_timer(&sess->deadline);
    }

    if (!ngx_queue_empty(&sess->attached)) {
        ngx_http_proxy_v2_release_session(sess, NULL);

        while ((stream = ngx_http_proxy_v2_first_stream(sess)) != NULL) {
            ngx_http_proxy_v2_detach_stream(stream);
        }
    }
}


static void
ngx_http_proxy_v2_abort_request(ngx_http_request_t *r)
{
    ngx_log_debug0(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                   "abort proxy http2 request");
    return;
}


static void
ngx_http_proxy_v2_finalize_request(ngx_http_request_t *r, ngx_int_t rc)
{
    ngx_log_debug0(NGX_LOG_DEBUG_HTTP, r->connection->log, 0,
                   "finalize proxy http2 request");
    return;
}
